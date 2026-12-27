// C8a: H1 observation producers. See producers.hpp.
#include "host_dx12/native_present/fullscreen_gate.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/background/efficiency.hpp"
#include "core/dxbc_centroid.hpp"
#include "core/screen_depth_reader.hpp"
#include "core/replay_budget.hpp"
#include "core/replay_copies.hpp"
#include "core/replay_movers.hpp"
#include "core/anisotropic_auto.hpp"
#include "core/temporal_jitter.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/observe/producers.hpp"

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

#include "host_dx12/hooking/variant_registry.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/host_observe_internal.hpp"
#include "host_dx12/host_observe_samples.h"
#include "host_dx12/observe/d3d12_slots.hpp"
#include "core/replay_depth.hpp"
#include "core/replay_viewport.hpp"

namespace na::observe {
namespace {

namespace sl = na::observe::slots;

// {6E2B39A4-1C0D-4C55-9A3F-2F6B8E1D7A10}: our retirement sentinel's private-data key.
constexpr GUID kSentinelGuid = {0x6e2b39a4, 0x1c0d, 0x4c55, {0x9a, 0x3f, 0x2f, 0x6b, 0x8e, 0x1d, 0x7a, 0x10}};

// Pipelines, root and command signatures have no na_object_kind in ABI 0.1; their
// retirement reports this value (documented in the C8 proposal).
constexpr uint32_t NA_OBJ_PIPELINE_HOST = 10;

// ---------------------------------------------------------------- registry
// Zero outside a capture. A fresh generation excludes lists recorded before the bypass.
std::atomic<uint64_t> g_comparison_recording{0}, g_comparison_next{0};
struct QueueState {
    std::atomic<uint32_t> comparison_work{0};
    std::atomic<uint64_t> comparison_epoch{0};
    QueueOccurrences occurrences;
    // C9B-R3: while a sample is armed, each observed submission on this queue
    // holds this from ExecuteBegin to the end of the host copy that may follow.
    std::mutex submit_m;
};

struct DescHeap;
// Recordings with a pinned viewport sample may still need it after the global
// request goes away. Only an entirely idle jitter path can skip the list locks.
std::atomic<uint64_t> g_vpj_recordings{0};
std::atomic<bool> g_vpj_ever{false};
// Coarse shading of the scene (core/fold_shading.hpp): the D3D12_SHADING_RATE the selected scene's
// depth-tested draws are given, 0 = the game's own. g_coarse_ever: it was asked for at least once in
// this run, so recordings may still carry a rate that has to be handed back.
std::atomic<uint32_t> g_coarse{0};
std::atomic<bool> g_coarse_ever{false};
std::atomic<uint64_t> g_coarse_draws{0}, g_coarse_sets{0}, g_coarse_restores{0}, g_coarse_unavailable{0};
// What the most recent recording pinned for its scene draws: the sample, the depth it drew into and
// whether its one full-size viewport was widened (that is part of where the picture landed).
struct VpjPinned { uint64_t depth = 0; SceneViewportSample viewport; };
std::atomic<float> g_vpj_border{.5f}; // the widening the frame's sample needs (SetSceneViewportJitter)
std::mutex g_vpj_pinned_m;
VpjPinned g_vpj_pinned;
ResolvedRaster g_vpj_submitted; // protected by the observation registry lock
std::atomic<uint32_t> g_vpj_submitted_rev{0}; // advanced with it
// Depth direction evidence (SetDepthWriteEvidence). The facts belong to the RECORDING they were
// recorded in (ListState::de, cleared when the list is Reset) and say nothing until that recording
// is submitted: a list recorded ahead, discarded or reset proves nothing about the picture on
// screen (the R5, 2026-11-16). The host adds up the recordings it actually submits, in
// execution order (ListDepthWriteEvidence). This switch only says whether recordings keep them.
std::atomic<bool> g_de_on{false};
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
float vpj_axis(uint64_t v, unsigned shift) { return static_cast<float>(static_cast<int16_t>(static_cast<uint16_t>(v >> shift))) / kVpjUnits; }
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
    uint64_t root_serial[2]{},host_restore_serial=0;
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
        uint64_t serial = 0;
        std::vector<uint32_t> consts;
    };
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heaps[2] = {nullptr, nullptr};
    DescHeap* heap_metadata[2]{}; // borrowed only under g_m, invalidated by heap_registry_revision
    uint64_t heap_metadata_revision=0;
    uint32_t nheaps = 0;
    struct KeyCache {
        OperationKey prefix;
        uint64_t state_revision=0,registry_revision=0,dimension_cbvs=0;
        std::vector<uint64_t> members;
        bool valid=false,rebase=false;
    } operation_key[2];
    uint64_t key_revision[2]{},read_revision[2]{};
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
    uint64_t scene_corner_of = 0;    // the recording it was noted in
    uint32_t active_queries=0;
    uint32_t active_pixel_counts=0;      // of those, occlusion queries: they count the pixels drawn while open
    std::vector<std::shared_ptr<const DescriptorDetails>> native_colors;
    uint64_t target_serial=0,viewport_serial=0,scissor_serial=0;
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

struct VaRange {
    uint64_t begin = 0, end = 0; // [begin, end)
    na_object_id resource = 0;
    const void* key = nullptr;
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
RegistryLock g_m;
// Never destroyed: at process exit an entry's twins must not be Released (a twin's last
// Release can retire an object through its sentinel, which takes g_m and walks this map).
std::unordered_map<const void*, Obj>& g_objs = *new std::unordered_map<const void*, Obj>();
std::atomic<bool> g_raster_tracking{false};
std::atomic<bool> g_operation_snapshots{false};
void ReleaseTwinsLater(std::shared_ptr<Obj::Twins>&& t); // live mip bias: see the definition
void ReleaseParkedTwins();
std::atomic<uint64_t> g_mip_shared_skips{0}; // twin levels dropped: D3D12 returned one of the game's own root signatures
// Twins whose owner retired. The retirement sentinel runs INSIDE the D3D12 runtime's
// destruction of the owner (private data is released as the object dies, under the
// runtime's own locks: root signatures live in a per-device dedup cache, pipelines in
// the device's object list). Releasing another root signature or pipeline from there
// re-enters that destruction path and can wait on the lock the runtime already holds:
// the host J2 tests exited "ok" and then never returned (028a182..783fb26). So the
// sentinel only parks the twins here; they are released at the next safe point (a
// creation hook or ExecuteCommandLists, which run in the game's call, not inside the
// runtime's teardown of an object). Twins still parked at process exit are leaked.
std::mutex g_twin_grave_m;
std::vector<std::shared_ptr<void>>& g_twin_grave = *new std::vector<std::shared_ptr<void>>();
void ReleaseTwinsLater(std::shared_ptr<Obj::Twins>&& t)
{
    if (!t) return;
    std::lock_guard<std::mutex> lk(g_twin_grave_m);
    g_twin_grave.push_back(std::move(t));
}
// An entry's twins, variant sets and creation copy (which holds a device reference).
struct ObjParcel { std::shared_ptr<Obj::Twins> twins, sets[4]; std::shared_ptr<const VariantRecipe> recipe; };
ObjParcel take_parcel(Obj& o)
{
    ObjParcel p;
    p.twins = std::move(o.twins);
    for (int a = 0; a < 4; ++a) p.sets[a] = std::move(o.af_sets[a]);
    p.recipe = std::move(o.recipe);
    return p;
}
void ReleaseLater(ObjParcel&& p)
{
    std::lock_guard<std::mutex> lk(g_twin_grave_m);
    if (p.twins) g_twin_grave.push_back(std::move(p.twins));
    for (auto& t : p.sets) if (t) g_twin_grave.push_back(std::move(t));
    if (p.recipe) g_twin_grave.push_back(std::const_pointer_cast<VariantRecipe>(std::move(p.recipe)));
}
void ReleaseParkedTwins()
{
    std::vector<std::shared_ptr<void>> dead;
    {
        std::lock_guard<std::mutex> lk(g_twin_grave_m);
        if (g_twin_grave.empty()) return;
        dead.swap(g_twin_grave);
    }
    dead.clear(); // plain Release calls from the game's own call stack
}
std::vector<std::unique_ptr<DescHeap>> g_heaps;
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
na_object_id g_hot_ids[kHotMax] = {}; // read under the shared g_m, written under the exclusive g_m
uint32_t g_hot_n = 0;
na_object_id g_hot_color = 0;         // the selected colour the bits were built for
std::atomic<bool> g_hot_ready{false};
std::mutex g_hot_pending_m;           // the known set mirrored here, plus additions not yet applied
na_object_id g_hot_known[kHotMax] = {};
uint32_t g_hot_known_n = 0;
na_object_id g_hot_pending[kHotMax] = {};
uint32_t g_hot_pending_n = 0;
bool g_hot_overflow = false;          // more than kHotMax ids: the filter stays off (original walk)
std::atomic<uint64_t> g_hot_rebuilds{0}, g_hot_skipped{0}, g_hot_walked{0};
inline bool hot_id_locked(na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64) return false;
    for (uint32_t i = 0; i < g_hot_n; ++i) if (g_hot_ids[i] == id) return true;
    return false;
}
inline void set_hot_bit(DescHeap* h, uint64_t slot, bool on)
{
    if (!h->hot || (slot >> kStripeShift) >= h->nstripes) return;
    const uint64_t bit = 1ull << (slot & 63);
    auto& w = h->hot[static_cast<size_t>(slot >> kStripeShift)];
    if (on) w.fetch_or(bit, std::memory_order_relaxed);
    else if (w.load(std::memory_order_relaxed) & bit) w.fetch_and(~bit, std::memory_order_relaxed);
}
// Any hot slot in [first, first + n) (clipped to the heap); the shared g_m is held.
inline bool any_hot(const DescHeap* h, uint64_t first, uint64_t n)
{
    if (!h->hot) return true; // no bitmap: let the walk decide
    if (first >= h->count) return false;
    const uint64_t end = std::min<uint64_t>(first + n, h->count);
    for (uint64_t a = first; a < end;) {
        const uint64_t w = a >> kStripeShift, lo = a & 63, hi = std::min<uint64_t>(64, lo + (end - a));
        const uint64_t mask = (hi == 64 ? ~0ull : ((1ull << hi) - 1)) & ~((1ull << lo) - 1);
        if (h->hot[static_cast<size_t>(w)].load(std::memory_order_relaxed) & mask) return true;
        a += hi - lo;
    }
    return false;
}
void mark_hot_candidate(na_object_id id) // a copy of the scene colour (any thread, any lock)
{
    if (!id || id == NA_UNKNOWN_U64) return;
    std::lock_guard<std::mutex> lk(g_hot_pending_m);
    for (uint32_t i = 0; i < g_hot_known_n; ++i) if (g_hot_known[i] == id) return;
    for (uint32_t i = 0; i < g_hot_pending_n; ++i) if (g_hot_pending[i] == id) return;
    g_hot_ready.store(false, std::memory_order_release);
    if (g_hot_pending_n < kHotMax) g_hot_pending[g_hot_pending_n++] = id; else g_hot_overflow = true;
}
// CPU-handle index of g_heaps, sorted by cpu_start (rebuilt under the exclusive g_m whenever
// g_heaps changes): every descriptor write/copy and many binds looked their heap up by
// walking all heaps under the lock.
std::vector<std::pair<uint64_t, DescHeap*>> g_heap_cpu_index;
// The same for GPU handles (shader-visible heaps only), sorted by gpu_start: a table bind that is
// not in one of the list's two bound heaps walked every heap as well.
std::vector<std::pair<uint64_t, DescHeap*>> g_heap_gpu_index;
void heap_index_rebuild()
{
    g_heap_cpu_index.clear();
    g_heap_cpu_index.reserve(g_heaps.size());
    g_heap_gpu_index.clear();
    for (auto& h : g_heaps) {
        g_heap_cpu_index.emplace_back(h->cpu_start, h.get());
        if (h->gpu_start) g_heap_gpu_index.emplace_back(h->gpu_start, h.get());
    }
    // Stable: for an equal start the later (newer) heap stays last and is found first.
    const auto by_start = [](const auto& a, const auto& b) { return a.first < b.first; };
    std::stable_sort(g_heap_cpu_index.begin(), g_heap_cpu_index.end(), by_start);
    std::stable_sort(g_heap_gpu_index.begin(), g_heap_gpu_index.end(), by_start);
}
std::vector<VaRange> g_va; // sorted by begin
// g_va_maxend[i] = the largest end among g_va[0..i]: a backwards walk stops as soon as no
// earlier range can reach va. Exact (overlapping placed buffers are still all found), where
// the old 64 GB window crossed nearly every buffer on each root CBV/SRV bind.
std::vector<uint64_t> g_va_maxend;
void va_reindex(size_t from)
{
    g_va_maxend.resize(g_va.size());
    for (size_t i = from; i < g_va.size(); ++i)
        g_va_maxend[i] = i ? (std::max)(g_va_maxend[i - 1], g_va[i].end) : g_va[i].end;
}
void va_insert(const VaRange& r)
{
    const auto it = std::upper_bound(g_va.begin(), g_va.end(), r, [](const VaRange& a, const VaRange& b) { return a.begin < b.begin; });
    const size_t at = static_cast<size_t>(it - g_va.begin());
    g_va.insert(it, r);
    va_reindex(at);
}
// Protected by the existing g_m. No additional hot-path setter lock. Identity
// reuse, descriptor writes/copies and heap retirement invalidate borrowed data.
std::atomic<uint64_t> g_operation_revision{1}; // atomic: descriptor copies advance it under the shared g_m
uint64_t g_heap_registry_revision=1;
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
// UPLOAD, or a CUSTOM heap the CPU can address (WRITE_COMBINE / WRITE_BACK).
bool cpu_visible_heap(const D3D12_HEAP_PROPERTIES& p)
{
    return p.Type == D3D12_HEAP_TYPE_UPLOAD ||
           (p.Type == D3D12_HEAP_TYPE_CUSTOM && (p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
                                                 p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK));
}
std::unordered_map<na_object_id, BufferInfo> g_buffers; // under g_m
std::unordered_map<na_object_id, const void*> g_res_keys; // resource id -> canonical object (C9b), under g_m
// 2D textures by (width, height), kept beside g_res_keys under g_m so FindTextures is a
// bucket lookup. Before this (p49040, WWII 11on12) the lookup walked every resource and ran
// three to four times per DLAA evaluation on the translator thread: ~18 ms of each frame.
std::unordered_map<uint64_t, std::vector<na_object_id>> g_tex2d_by_dims;
std::unordered_map<na_object_id, uint64_t> g_tex2d_dims; // id -> its key, for retirement
inline uint64_t tex2d_key(uint64_t w, uint32_t h) { return (w << 32) | h; }
void tex2d_index_add_locked(na_object_id id, const D3D12_RESOURCE_DESC& d)
{
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
    const uint64_t key = tex2d_key(d.Width, d.Height);
    const auto prev = g_tex2d_dims.find(id);
    if (prev != g_tex2d_dims.end()) {
        if (prev->second == key) return; // re-registered with the same description
        auto& v = g_tex2d_by_dims[prev->second];
        v.erase(std::remove(v.begin(), v.end(), id), v.end());
        if (v.empty()) g_tex2d_by_dims.erase(prev->second);
    }
    g_tex2d_dims[id] = key;
    g_tex2d_by_dims[key].push_back(id);
}
void tex2d_index_erase_locked(na_object_id id)
{
    const auto it = g_tex2d_dims.find(id);
    if (it == g_tex2d_dims.end()) return;
    const auto b = g_tex2d_by_dims.find(it->second);
    if (b != g_tex2d_by_dims.end()) {
        auto& v = b->second;
        v.erase(std::remove(v.begin(), v.end(), id), v.end());
        if (v.empty()) g_tex2d_by_dims.erase(b);
    }
    g_tex2d_dims.erase(it);
}
std::atomic<uint64_t> g_next_id{1};

struct Counters {
    std::atomic<uint64_t> nested_unlocked{0}, serialized{0};
    std::atomic<uint64_t> snap_reread{0}, preexisting_resources{0}, preexisting_heaps{0}, sample_known_state{0}, known_clears{0};
    std::atomic<uint64_t> sample_missing_recording{0}, sample_partial_coverage{0}, sample_partial_states{0}, sample_no_transition{0};
    std::atomic<uint64_t> live{0}, created{0}, retired{0}, writes{0}, copies{0}, unresolved{0}, sentinel_fail{0},
        executes{0}, ambiguous{0};
    std::atomic<uint32_t> hooks{0}, missing{0};
} g_c;

std::atomic<uint64_t> g_unhooked_devices{0}, g_unhooked_queues{0};
std::atomic<bool> g_known_disabled{false}; // a submission could not be observed: carried states are never trusted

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
const char* const kResetNames[] = {"none", "store_clear", "overlapped_submissions", "unordered_submission", "other_queue", "too_many_subresources", "split_or_aliasing_barrier",
                                   "ambiguous_queue_order", "unknown_submission_in_flight", "store_cleared_meanwhile", "copy_queue_decay"};
constexpr size_t kMaxKnown = 65536, kMaxKnownSubs = 64;
std::mutex g_known_m;
std::unordered_map<na_object_id, ResKnown> g_known; // under g_known_m (never taken before g_m or g_samples_m)
uint64_t g_known_epoch = 0;     // under g_known_m: incremented by every store reset
uint32_t g_unknown_inflight = 0; // under g_known_m: incomplete submissions between Begin and End

void known_created(na_object_id id, uint32_t state)
{
    std::lock_guard<std::mutex> lock(g_known_m);
    if (g_known.size() >= kMaxKnown && !g_known.count(id)) return; // not eligible
    ResKnown k;
    k.has_all = true;
    k.all = state;
    g_known[id] = std::move(k);
}
void known_forget(na_object_id id)
{
    std::lock_guard<std::mutex> lock(g_known_m);
    g_known.erase(id);
}
void known_reset_locked(ResKnown& k, KnownReset why)
{
    k.reset_why = why;
    k.queue = 0;
    k.has_all = false;
    k.all = kStatePending;
    k.subs.clear();
}
// Entries stay (eligibility and in-flight marks are kept); states become unknown.
void known_clear_locked()
{
    for (auto& kv : g_known) known_reset_locked(kv.second, kResetStoreClear);
    ++g_known_epoch;
    g_c.known_clears.fetch_add(1);
}
// self_marks: marks the asking submission itself holds on this resource.
bool known_state(na_object_id res, uint32_t sub, na_object_id qid, uint32_t self_marks, uint32_t* state)
{
    // An unhooked queue's submissions are unobserved. (An unhooked device only
    // leaves resources unregistered, and unregistered resources are never eligible.)
    if (g_known_disabled.load() || g_unhooked_queues.load()) return false;
    std::lock_guard<std::mutex> lock(g_known_m);
    if (g_unknown_inflight) return false;
    auto it = g_known.find(res);
    if (it == g_known.end() || it->second.in_flight > self_marks || (it->second.queue && it->second.queue != qid)) return false;
    auto s = it->second.subs.find(sub);
    const uint32_t v = s != it->second.subs.end() ? s->second : (it->second.has_all ? it->second.all : kStatePending);
    if (v == kStatePending || v == D3D12_RESOURCE_STATE_COMMON) return false;
    *state = v;
    return true;
}

thread_local uint64_t t_seq = 0;
// C9b: set while the host records/submits its OWN sample copies, so none of
// that self-generated work is reported as the game's.
thread_local bool t_host_work = false;
// The submission this thread is forwarding (ExecuteBegin..ExecuteEnd), for
// host work done inside that forward (J2) that asks for carried state.
struct SubmissionCapture;
thread_local const SubmissionCapture* t_cur_cap = nullptr;
thread_local na_object_id t_cur_qid = 0;
// P3-R8: number of submission locks this thread holds, i.e. whether it is
// inside a forwarded game submission. Any observed queue operation nested in
// one (driver/runtime re-entry, on ANY queue) takes no lock, so two threads
// re-entering each other's queues can never deadlock.
thread_local int t_submit_depth = 0;
// Copy ordering window (P3-R8 follow-up, per queue): from the start of
// the evidence submission until the host copy is submitted, no other operation
// may start on that queue. Unlocked operations (nested re-entry from another
// thread's forwarded submission, or a submitter that began before any sample
// was armed) are detected because every observed operation begins an
// occurrence and takes a ticket. Once the copy is submitted, the queue's FIFO
// order puts every later operation (including application fence signals)
// after it, so later operations cannot invalidate it.
thread_local QueueState* t_service_qs = nullptr;
thread_local uint64_t t_service_ticket = 0;
bool ordering_window_intact()
{
    return t_service_qs && t_service_qs->occurrences.LastTicket() == t_service_ticket;
}

std::atomic<bool> g_lists_hooked{false};
void** g_device_table = nullptr; // the device table whose entries are ours
void** g_queue_table = nullptr;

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

// Like init_header, but for a kind the session's consumer does not read
// (na_observe_skip_kinds): the event is zeroed and NOT numbered, so skipping it leaves
// no thread_seq gap (a gap would read as lost events). Returns whether to emit it.
template <typename E>
bool init_header_wanted(E& e, uint32_t kind, uint32_t flags)
{
    if (!na::observe_internal::KindSkipped(kind)) {
        init_header(e, kind, flags);
        return true;
    }
    std::memset(&e, 0, sizeof(e));
    return false;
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
std::atomic<bool> g_cost_enabled{false};
std::atomic<uint64_t> g_cost_ticks[kCostSlots]{}, g_cost_calls[kCostSlots]{}, g_cost_timed[kCostSlots]{};
thread_local uint64_t t_cost_ticks[kCostSlots]{}, t_cost_calls[kCostSlots]{}, t_cost_timed[kCostSlots]{};
thread_local uint32_t t_cost_n = 0, t_cost_seq[kCostSlots]{};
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
void cost_flush()
{
    for (uint32_t i = 0; i < kCostSlots; ++i)
        if (t_cost_calls[i]) {
            g_cost_ticks[i].fetch_add(t_cost_ticks[i], std::memory_order_relaxed);
            g_cost_calls[i].fetch_add(t_cost_calls[i], std::memory_order_relaxed);
            g_cost_timed[i].fetch_add(t_cost_timed[i], std::memory_order_relaxed);
            t_cost_ticks[i] = t_cost_calls[i] = t_cost_timed[i] = 0;
        }
    t_cost_n = 0;
}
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


// Canonical COM identity (review: interface pointers of one object may differ
// under wrapping layers): the registry is keyed by the object's IUnknown.
// A small per-thread cache keeps the hot recording path cheap; any retirement invalidates
// every cache (an address may be reused afterwards). 2026-11-05: one entry thrashed, since a
// draw canonicalises its list AND its pipeline (note_draw, viewport jitter), so every call fell
// through to QueryInterface + Release: two COM calls, and interlocked refcount traffic on the
// game's shared PSOs from every recording thread. Eight entries, round-robin replacement.
std::atomic<uint64_t> g_retire_gen{1};
const void* canon(const void* p)
{
    if (!p) return nullptr;
    constexpr unsigned kWays = 8;
    thread_local const void* c_in[kWays] = {};
    thread_local const void* c_out[kWays] = {};
    thread_local uint64_t c_gen = 0;
    thread_local unsigned c_next = 0;
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire);
    if (gen != c_gen) { for (unsigned i = 0; i < kWays; ++i) c_in[i] = nullptr; c_gen = gen; }
    for (unsigned i = 0; i < kWays; ++i) if (c_in[i] == p) return c_out[i];
    const CostScope miss(kCostCanonMiss);
    IUnknown* u = nullptr;
    auto* obj = static_cast<IUnknown*>(const_cast<void*>(p));
    const void* out = p;
    if (SUCCEEDED(obj->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&u))) && u) {
        out = u;
        u->Release(); // the caller still holds the object
    }
    const unsigned w = c_next++ % kWays;
    c_in[w] = p;
    c_out[w] = out;
    return out;
}

// Sentinel attached as private data: its last Release is the object's destruction.
class RetireSentinel final : public IUnknown {
public:
    RetireSentinel(const void* key, na_object_id id, uint32_t kind) : key_(key), id_(id), kind_(kind) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = --ref_;
        if (r == 0) {
            retire(key_, id_, kind_);
            delete this;
        }
        return r;
    }
    static void retire(const void* key, na_object_id id, uint32_t kind);

private:
    std::atomic<ULONG> ref_{1};
    const void* key_;
    na_object_id id_;
    uint32_t kind_;
};

std::atomic<bool> g_process_exiting{false};
void RetireSentinel::retire(const void* key, na_object_id id, uint32_t kind)
{
    // SE5 exit crashes (c0000005 at retire, symbolicated 2026-11-02): exit-time destructors of
    // other statics released D3D12 objects after the CRT had destroyed g_m / g_heaps / g_va.
    if (g_process_exiting.load(std::memory_order_acquire)) return;
    g_retire_gen.fetch_add(1, std::memory_order_acq_rel);
    ObjParcel drop; // parked, never released here (we are inside the owner's destruction)
    {
        std::unique_lock<RegistryLock> lock(g_m);
        ++g_operation_revision;++g_heap_registry_revision;
        auto it = g_objs.find(key);
        if (it != g_objs.end() && it->second.id == id) { drop = take_parcel(it->second); g_objs.erase(it); }
        // Again under the exclusive lock: an entry cached between the bump above and this erase
        // (root_table's per-recording root signature entry) must not survive it.
        g_retire_gen.fetch_add(1, std::memory_order_acq_rel);
        g_heaps.erase(std::remove_if(g_heaps.begin(), g_heaps.end(), [&](const std::unique_ptr<DescHeap>& h) { return h->id == id; }),
                      g_heaps.end());
        heap_index_rebuild();
        {
            const auto first = std::find_if(g_va.begin(), g_va.end(), [&](const VaRange& r) { return r.resource == id; });
            if (first != g_va.end()) {
                const size_t at = static_cast<size_t>(first - g_va.begin());
                g_va.erase(std::remove_if(first, g_va.end(), [&](const VaRange& r) { return r.resource == id; }), g_va.end());
                va_reindex(at);
            }
        }
        g_buffers.erase(id);
        g_res_keys.erase(id);
        tex2d_index_erase_locked(id);
    }
    ReleaseLater(std::move(drop));
    if (kind == NA_OBJ_RESOURCE) known_forget(id);
    g_c.live.fetch_sub(1);
    g_c.retired.fetch_add(1);
    na_ev_object_retired e;
    init_header(e, NA_EV_OBJECT_RETIRED, NA_EVF_FOUNDATIONAL);
    e.object = id;
    e.object_kind = kind;
    emit(e, kind == NA_OBJ_RESOURCE ? NA_GROUP_RESOURCE : NA_GROUP_SESSION);
}

// Attaches the retirement sentinel; records when that is impossible.
void attach_sentinel(IUnknown* object, const void* key, na_object_id id, uint32_t kind)
{
    ID3D12Object* d3d = nullptr;
    bool attached = false;
    if (SUCCEEDED(object->QueryInterface(__uuidof(ID3D12Object), reinterpret_cast<void**>(&d3d))) && d3d) {
        auto* s = new RetireSentinel(key, id, kind);
        attached = SUCCEEDED(d3d->SetPrivateDataInterface(kSentinelGuid, s));
        s->Release(); // the object now holds the only reference (or it is gone)
        d3d->Release();
    }
    if (!attached) {
        IDXGIObject* dxgi = nullptr;
        if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&dxgi))) && dxgi) {
            auto* s = new RetireSentinel(key, id, kind);
            attached = SUCCEEDED(dxgi->SetPrivateDataInterface(kSentinelGuid, s));
            s->Release();
            dxgi->Release();
        }
    }
    if (attached) return;
    // Review: no retirement will ever be observed for this identity. Its
    // creation event carries METHOD_UNOBSERVED (see remember_creation).
    g_c.sentinel_fail.fetch_add(1);
    std::unique_lock<RegistryLock> lock(g_m);
    auto it = g_objs.find(key);
    if (it != g_objs.end() && it->second.id == id) it->second.retirement_unobservable = true;
}

Obj fresh_obj(na_object_id id, uint32_t kind)
{
    Obj o;
    o.id = id;
    o.kind = kind;
    if (kind == NA_OBJ_QUEUE) o.queue = std::make_shared<QueueState>();
    if (kind == NA_OBJ_LIST) o.list = std::make_unique<ListState>();
    return o;
}

// Registers a NEWLY CREATED object (a reused address replaces the stale entry).
na_object_id register_object(IUnknown* object, uint32_t kind)
{
    if (!object) return 0;
    const void* key = canon(object);
    const na_object_id id = g_next_id.fetch_add(1);
    ObjParcel drop; // stale entry's twins, released after g_m
    {
        std::unique_lock<RegistryLock> lock(g_m);
        Obj& o = g_objs[key];
        ++g_operation_revision;
        if (o.id) {
            g_c.live.fetch_sub(1); // address reused without a retirement we saw
            g_retire_gen.fetch_add(1, std::memory_order_acq_rel); // cached entries (lists, pipelines, signatures) of the old object
        }
        drop = take_parcel(o);
        o = fresh_obj(id, kind);
    }
    ReleaseLater(std::move(drop));
    g_c.live.fetch_add(1);
    g_c.created.fetch_add(1);
    attach_sentinel(object, key, id, kind);
    return id;
}

// An object first met in use (it predates installation). Check-and-insert is
// one critical section, so two threads meeting it at once get ONE identity;
// *created tells the single winner to emit its PREEXISTING event.
na_object_id ensure_registered(IUnknown* object, uint32_t kind, bool* created)
{
    *created = false;
    if (!object) return 0;
    const void* key = canon(object);
    na_object_id id = 0;
    ObjParcel drop; // stale entry's twins, released after g_m
    {
        std::unique_lock<RegistryLock> lock(g_m);
        auto it = g_objs.find(key);
        if (it != g_objs.end() && it->second.kind == kind) return it->second.id;
        id = g_next_id.fetch_add(1);
        ++g_operation_revision;
        if (it != g_objs.end()) { g_c.live.fetch_sub(1); drop = take_parcel(it->second); g_retire_gen.fetch_add(1, std::memory_order_acq_rel); }
        g_objs[key] = fresh_obj(id, kind);
    }
    ReleaseLater(std::move(drop));
    *created = true;
    g_c.live.fetch_add(1);
    g_c.created.fetch_add(1);
    attach_sentinel(object, key, id, kind);
    return id;
}

template <typename E>
void remember_creation(const void* object, E& e)
{
    const void* key = canon(object);
    std::unique_lock<RegistryLock> lock(g_m);
    auto it = g_objs.find(key);
    if (it == g_objs.end()) return;
    if (it->second.retirement_unobservable) e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED;
    const auto* b = reinterpret_cast<const uint8_t*>(&e);
    it->second.created.assign(b, b + sizeof(E));
    if constexpr(std::is_same_v<E,na_ev_list_created>)if(it->second.list)it->second.list->list_type=e.list_type;
}

na_object_id id_locked(const void* object)
{
    auto it = g_objs.find(canon(object));
    return it == g_objs.end() ? 0 : it->second.id;
}

na_object_id lookup(const void* key)
{
    if (!key) return 0;
    std::shared_lock<RegistryLock> lock(g_m);
    return id_locked(key);
}

// Device: seen first through a hook if it predates installation.
na_object_id device_id(ID3D12Device* dev)
{
    if (const na_object_id id = lookup(dev)) return id;
    bool created = false;
    const na_object_id id = ensure_registered(dev, NA_OBJ_DEVICE, &created);
    if (!created) return id;
    if (g_device_table && *reinterpret_cast<void***>(dev) != g_device_table) g_unhooked_devices.fetch_add(1);
    na_ev_device_created e;
    init_header(e, NA_EV_DEVICE_CREATED, NA_EVF_FOUNDATIONAL | NA_EVF_PREEXISTING);
    e.device = id;
    const LUID luid = dev->GetAdapterLuid();
    e.adapter_luid = (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32) | luid.LowPart;
    e.hooked_interface_version = 8;
    remember_creation(dev, e);
    emit(e, NA_GROUP_SESSION);
    return id;
}

IUnknown* out_object(HRESULT hr, void** out)
{
    if (t_host_work) return nullptr; // host-owned sample objects are not the game's
    return (SUCCEEDED(hr) && out && *out) ? static_cast<IUnknown*>(*out) : nullptr;
}

// ---------------------------------------------------------- resources / VA
void note_resource(ID3D12Device* dev, IUnknown* obj, uint32_t creation_kind, ID3D12Heap* heap, uint64_t heap_offset,
                   const D3D12_HEAP_PROPERTIES* props, D3D12_RESOURCE_STATES initial)
{
    if (!obj) return;
    ID3D12Resource* res = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&res))) || !res) return;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    // Fullscreen gate test: the size of every screen-sized picture the game makes to draw into.
    if (!t_host_work && d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && d.Width <= 0xffffffffull)
        na::native_present::gate::NoteTarget(static_cast<uint32_t>(d.Width), d.Height);
    const uint64_t va = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? res->GetGPUVirtualAddress() : 0;
    uint32_t heap_type = NA_UNKNOWN_U32;
    bool cpu_visible = false;
    if (props) {
        heap_type = props->Type;
        cpu_visible = cpu_visible_heap(*props);
    } else if (heap) {
        const D3D12_HEAP_PROPERTIES hp = heap->GetDesc().Properties;
        heap_type = hp.Type;
        cpu_visible = cpu_visible_heap(hp);
    }
    res->Release();

    const na_object_id dev_id = device_id(dev);
    const na_object_id id = register_object(obj, NA_OBJ_RESOURCE);
    na_ev_resource_created e;
    init_header(e, NA_EV_RESOURCE_CREATED, NA_EVF_FOUNDATIONAL);
    e.resource = id;
    e.device = dev_id;
    e.heap = heap ? lookup(heap) : 0;
    e.heap_offset = heap ? heap_offset : NA_UNKNOWN_U64;
    e.dimension = d.Dimension;
    e.format = d.Format;
    e.width = d.Width;
    e.height = d.Height;
    e.depth_or_array = d.DepthOrArraySize;
    e.mip_levels = d.MipLevels;
    e.sample_count = d.SampleDesc.Count;
    e.creation_kind = creation_kind;
    e.resource_flags = d.Flags;
    e.initial_state = initial;
    e.heap_type = heap_type;
    remember_creation(obj, e);
    {
        std::unique_lock<RegistryLock> lock(g_m);
        g_res_keys[id] = canon(obj);
        tex2d_index_add_locked(id, d);
    }
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        std::unique_lock<RegistryLock> lock(g_m);
        BufferInfo& bi = g_buffers[id];
        bi.heap_type = heap_type;
        bi.width = d.Width;
        bi.cpu_visible = cpu_visible;
    }
    // Placed textures also have persistent states. Named aliasing barriers
    // invalidate their entries; wildcard barriers invalidate the whole store.
    // Reserved/tiled and simultaneous-access resources remain outside this store.
    if ((creation_kind == NA_CREATE_COMMITTED ||
         (creation_kind == NA_CREATE_PLACED && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) && d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS))
        known_created(id, static_cast<uint32_t>(initial));
    if (va) {
        std::unique_lock<RegistryLock> lock(g_m);
        va_insert(VaRange{va, va + d.Width, id, obj});
        ++g_operation_revision;
    }
    emit(e, NA_GROUP_RESOURCE);
}

// G3-03: a resource created before the producers were installed, first met in
// a recorded barrier or copy. The object is live (the application just passed
// it), so it is registered PREEXISTING with what the runtime still reports;
// creation-time facts (initial state, creation kind, placement) stay UNKNOWN.
na_object_id ensure_resource_registered(ID3D12Resource* res)
{
    if (!res) return 0;
    if (const na_object_id known = lookup(res)) return known;
    if (t_host_work) return 0; // host-owned objects are never the game's
    bool created = false;
    const na_object_id id = ensure_registered(res, NA_OBJ_RESOURCE, &created);
    if (!created) return id;
    g_c.preexisting_resources.fetch_add(1);
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    const bool has_heap = SUCCEEDED(res->GetHeapProperties(&hp, &hf)); // fails for reserved resources
    na_object_id dev_id = 0;
    ID3D12Device* dev = nullptr;
    if (SUCCEEDED(res->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
        dev_id = device_id(dev);
        dev->Release();
    }
    const uint64_t va = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? res->GetGPUVirtualAddress() : 0;
    na_ev_resource_created e;
    init_header(e, NA_EV_RESOURCE_CREATED, NA_EVF_FOUNDATIONAL | NA_EVF_PREEXISTING | NA_EVF_METHOD_UNOBSERVED);
    e.resource = id;
    e.device = dev_id;
    e.heap = 0;
    e.heap_offset = NA_UNKNOWN_U64;
    e.dimension = d.Dimension;
    e.format = d.Format;
    e.width = d.Width;
    e.height = d.Height;
    e.depth_or_array = d.DepthOrArraySize;
    e.mip_levels = d.MipLevels;
    e.sample_count = d.SampleDesc.Count;
    e.creation_kind = NA_UNKNOWN_U32;
    e.resource_flags = d.Flags;
    e.initial_state = NA_UNKNOWN_U32;
    e.heap_type = has_heap ? static_cast<uint32_t>(hp.Type) : NA_UNKNOWN_U32;
    remember_creation(res, e);
    {
        std::unique_lock<RegistryLock> lock(g_m);
        g_res_keys[id] = canon(res);
        tex2d_index_add_locked(id, d);
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            BufferInfo& bi = g_buffers[id];
            bi.heap_type = e.heap_type;
            bi.width = d.Width;
            bi.cpu_visible = has_heap && cpu_visible_heap(hp);
            bi.ever_mapped = bi.cpu_visible; // it may have been mapped before we could see it
        }
        if (va) {
            va_insert(VaRange{va, va + d.Width, id, res});
            ++g_operation_revision;
        }
    }
    emit(e, NA_GROUP_RESOURCE);
    return id;
}
// Resource id for a recorded op: registered lazily on first sight.
na_object_id resource_id(ID3D12Resource* r)
{
    if (!r) return 0;
    const na_object_id id = ensure_resource_registered(r);
    return id ? id : NA_UNKNOWN_U64;
}

bool resolve_va_locked(uint64_t va, na_object_id* resource, uint64_t* offset)
{
    if (!va) return false;
    // Every range containing va: exactly one -> resolved, more -> ambiguous (aliasing).
    na_object_id found = 0;
    uint64_t base = 0;
    int hits = 0;
    auto it = std::upper_bound(g_va.begin(), g_va.end(), va, [](uint64_t v, const VaRange& r) { return v < r.begin; });
    while (it != g_va.begin()) {
        --it;
        if (va < it->end) {
            if (++hits > 1) return false;
            found = it->resource;
            base = it->begin;
        }
        // No range at or before the previous one ends above va: none can contain it.
        const size_t i = static_cast<size_t>(it - g_va.begin());
        if (i == 0 || g_va_maxend[i - 1] <= va) break;
    }
    if (hits != 1) return false;
    *resource = found;
    *offset = va - base;
    return true;
}

// ------------------------------------------------------------ descriptors
DescHeap* heap_for_cpu_locked(uint64_t ptr, uint32_t* slot)
{
    // Fast path: the heap with the greatest start at or below ptr.
    auto it = std::upper_bound(g_heap_cpu_index.begin(), g_heap_cpu_index.end(), ptr,
                               [](uint64_t v, const std::pair<uint64_t, DescHeap*>& e) { return v < e.first; });
    if (it != g_heap_cpu_index.begin()) {
        DescHeap* h = std::prev(it)->second;
        if (h->increment && ptr >= h->cpu_start) {
            const uint64_t off = ptr - h->cpu_start;
            if (off % h->increment == 0 && off / h->increment < h->count) {
                *slot = static_cast<uint32_t>(off / h->increment);
                return h;
            }
        }
    }
    // Overlapping or unindexed heaps (not expected): the original full walk.
    for (auto& h : g_heaps) {
        if (!h->increment || ptr < h->cpu_start) continue;
        const uint64_t off = ptr - h->cpu_start;
        if (off % h->increment) continue;
        const uint64_t s = off / h->increment;
        if (s < h->count) {
            *slot = static_cast<uint32_t>(s);
            return h.get();
        }
    }
    return nullptr;
}

// Publish a view's creation arguments into a slot (caller holds the slot's stripe exclusively).
// WWII p31660: ~1 M view writes per second on the bridge's single translator thread, each one a
// make_shared of a ~250-byte DescriptorDetails plus the free of the slot's previous one. The slot's
// previous details object is reused in place when the slot is its only owner: every other owner
// (a descriptor copy's destination slot, a reader's snapshot) can only obtain it by copying from a
// holder, and the only holder is this slot, whose stripe we hold exclusively. Otherwise (shared)
// a new object is made, as before. Readers never see a published object change: a shared one is
// never touched.
// Only eligible game sampler slots carry this payload. Descriptor-copy shadowing
// already preserves the slot recipe and drops it when the owning heap is retired.
struct SamplerRecipe final : DescriptorDetails {
    D3D12_SAMPLER_DESC desc{};
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
    D3D12_SAMPLER_DESC2 desc2{};
    bool modern = false;
#endif
    float native_bias = 0.0f, stored_bias = 0.0f;
    // Anisotropic filtering of a world sampler follows the action in force at each upload too
    // (automatic AF may decide after the game created its heap samplers): the game's own filter
    // and anisotropy, and what the stored descriptor holds.
    bool world = false;
    uint32_t native_filter = 0, native_aniso = 0, stored_filter = 0, stored_aniso = 0;
    // The game's own sampler as the AF rule sees it (addressing and LOD range are never changed).
    na::af::Facts native_af() const
    {
        na::af::Facts f;
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
        if (modern) { f.address_u = uint32_t(desc2.AddressU); f.address_v = uint32_t(desc2.AddressV); f.max_lod = desc2.MaxLOD; }
        else
#endif
        { f.address_u = uint32_t(desc.AddressU); f.address_v = uint32_t(desc.AddressV); f.max_lod = desc.MaxLOD; }
        f.filter = native_filter;
        f.max_anisotropy = native_aniso;
        f.mip_lod_bias = native_bias;
        return f;
    }
};

void publish_details(DescHeap::SlotInfo& info, std::shared_ptr<const DescriptorDetails> old, const DescriptorDetails* view,
                     uint32_t kind, na_object_id resource)
{
    if (!view) return;
    if (kind == NA_DESC_SAMPLER) {
        auto sampler = std::make_shared<SamplerRecipe>(*static_cast<const SamplerRecipe*>(view));
        sampler->kind = kind;
        info.details = std::move(sampler);
        return;
    }
    if (old && old.use_count() == 1) {
        auto* d = const_cast<DescriptorDetails*>(old.get()); // made non-const by make_shared below
        *d = *view;
        d->kind = kind; d->resource = resource;
        info.details = std::move(old);
        return;
    }
    auto d = std::make_shared<DescriptorDetails>(*view);
    d->kind = kind; d->resource = resource;
    info.details = std::move(d);
}

// ---- Deferred view writes (WWII p49040: ~1.1 M CreateXView per second on the D3D11On12 translator
// thread, ~0.14 us each = ~12 ms of every frame; the bridge writes ~10 staging descriptors per draw
// and copies them into its online heap). When nothing needs the write at once (its event is not
// wanted, no operation snapshot, not host work) and the resource's registry id is already known to
// this thread, the write is queued on the thread's queue and applied in one batch: one registry
// lock, one stripe lock per run of neighbouring slots, one revision bump. Every queue is drained by
// ANY thread before it takes the registry lock for anything else (RegistryLock above), so no reader
// of a slot (the draw's walk, a copy of the slot, a render-target bind, ExecuteCommandLists, the
// read-filter scan) can see a slot older than its last write, whichever thread wrote it: a view the
// game thread created is applied at the latest when the translator thread next touches the registry.
// Per-thread resource id cache: pointer -> registry id, valid until any object retires
// (g_retire_gen, as canon()'s cache), so a cached id never names a reused pointer.
constexpr uint32_t kIdCache = 256;
struct ThreadIdCache { uint64_t gen = 0; const void* ptr[kIdCache]{}; na_object_id id[kIdCache]{}; };
thread_local ThreadIdCache t_idc;
inline uint32_t idc_slot(const void* p) { return static_cast<uint32_t>((reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B1u) >> 24; }
inline void idc_refresh()
{
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire);
    if (gen == t_idc.gen) return;
    for (auto& q : t_idc.ptr) q = nullptr;
    t_idc.gen = gen;
}
inline bool idc_get(const void* p, na_object_id* id)
{
    idc_refresh();
    const uint32_t i = idc_slot(p);
    if (t_idc.ptr[i] != p) return false;
    *id = t_idc.id[i];
    return true;
}
inline void idc_put(const void* p, na_object_id id)
{
    idc_refresh();
    const uint32_t i = idc_slot(p);
    t_idc.ptr[i] = p;
    t_idc.id[i] = id;
}
constexpr uint32_t kDeferredWrites = 64, kDeferredQueues = 256;
// CBV entries carry the buffer address and size instead of a resource id: the address is resolved
// when the batch is applied (under the shared g_m, which no retirement can hold at the same time,
// and every retirement drains the queues first, so it resolves exactly as it would have at the write).
struct DeferredWrite { uint64_t ptr; na_object_id resource; uint32_t kind, format, first_sub; uint32_t cbv_size; uint64_t cbv_va; };
struct DeferredQueue {
    std::atomic<bool> busy{false}; // spin lock: the owner appends, any thread drains
    std::atomic<uint32_t> n{0};
    DeferredWrite w[kDeferredWrites];
};
std::atomic<DeferredQueue*> g_dw_queues[kDeferredQueues]{};
std::atomic<uint32_t> g_dw_queue_n{0};
std::atomic<uint32_t> g_dw_pending{0}; // queues holding at least one write (the drain's fast "nothing to do")
std::atomic<uint64_t> g_deferred_writes{0}, g_deferred_flushes{0}, g_deferred_cbvs{0};
std::atomic<void (*)()> g_deferred_apply_probe{nullptr};
std::mutex& deferred_drain_mutex()
{
    static auto* m = new std::mutex(); // registry also remains usable during process exit
    return *m;
}
thread_local DeferredQueue* t_dwq = nullptr;
inline void dwq_lock(DeferredQueue& q) { while (q.busy.exchange(true, std::memory_order_acquire)) YieldProcessor(); }
inline void dwq_unlock(DeferredQueue& q) { q.busy.store(false, std::memory_order_release); }
DeferredQueue* my_deferred_queue()
{
    if (t_dwq) return t_dwq;
    const uint32_t i = g_dw_queue_n.fetch_add(1, std::memory_order_acq_rel);
    if (i >= kDeferredQueues) return nullptr; // the 257th writing thread keeps the immediate path
    auto* q = new DeferredQueue(); // kept for the process: the thread's writes may be drained after it is gone
    g_dw_queues[i].store(q, std::memory_order_release);
    t_dwq = q;
    return q;
}
void apply_deferred_writes(const DeferredWrite* w, uint32_t n)
{
    const CostScope cost(kCostDescWrite);
    std::shared_lock<na::observe::ReaderSlotsLock> lock(static_cast<na::observe::ReaderSlotsLock&>(g_m), std::defer_lock);
    { const CostScope wait(kCostDescWriteWait); lock.lock(); }
    DescHeap* cur_h = nullptr;
    uint32_t cur_stripe = ~0u, unresolved = 0, cbvs = 0;
    std::shared_mutex* held = nullptr;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t slot = 0;
        DescHeap* h = heap_for_cpu_locked(w[i].ptr, &slot);
        if (!h) { ++unresolved; continue; }
        const uint32_t st = slot >> kStripeShift;
        if (h != cur_h || st != cur_stripe) {
            if (held) held->unlock();
            held = h->stripes && st < h->nstripes ? &h->stripes[st] : nullptr;
            if (held) held->lock(); // one stripe at a time, as the immediate path
            cur_h = h; cur_stripe = st;
        }
        ++h->versions[slot];
        std::shared_ptr<const DescriptorDetails> prev = std::move(h->info[slot].details); // no snapshot: dropped, as the immediate path
        if (w[i].kind == NA_DESC_CBV) {
            na_object_id res = 0;
            uint64_t off = 0;
            const bool known = w[i].cbv_va && resolve_va_locked(w[i].cbv_va, &res, &off);
            h->info[slot] = DescHeap::SlotInfo{NA_DESC_CBV, w[i].cbv_va ? (known ? res : NA_UNKNOWN_U64) : 0, NA_UNKNOWN_U32, 0,
                                               known ? off : 0, w[i].cbv_size};
            set_hot_bit(h, slot, false);
            ++cbvs;
        } else {
            h->info[slot] = DescHeap::SlotInfo{w[i].kind, w[i].resource, w[i].format, w[i].first_sub, 0, 0};
            set_hot_bit(h, slot, w[i].kind == NA_DESC_SRV && hot_id_locked(w[i].resource));
        }
    }
    if (held) held->unlock();
    // After the writes: a reader that took the revision before this and walked a slot before its
    // write caches the old revision and is invalidated; one that takes it now sees every write.
    ++g_operation_revision;
    g_c.writes.fetch_add(n);
    if (unresolved) g_c.unresolved.fetch_add(unresolved);
    g_deferred_writes.fetch_add(n, std::memory_order_relaxed);
    if (cbvs) g_deferred_cbvs.fetch_add(cbvs, std::memory_order_relaxed);
    g_deferred_flushes.fetch_add(1, std::memory_order_relaxed);
}
// Drains every thread's queue. Called before any registry lock (RegistryLock); takes the base lock itself.
void flush_deferred_writes()
{
    if (!g_dw_pending.load(std::memory_order_acquire)) return;
    // Keep detached batches visible to every reader, and preserve application order
    // when another thread drains a newer batch from the same queue.
    std::lock_guard<std::mutex> drain(deferred_drain_mutex());
    const uint32_t nq = std::min<uint32_t>(g_dw_queue_n.load(std::memory_order_acquire), kDeferredQueues);
    for (uint32_t qi = 0; qi < nq; ++qi) {
        DeferredQueue* q = g_dw_queues[qi].load(std::memory_order_acquire);
        if (!q || !q->n.load(std::memory_order_relaxed)) continue;
        DeferredWrite w[kDeferredWrites];
        dwq_lock(*q);
        const uint32_t n = q->n.load(std::memory_order_relaxed);
        std::copy_n(q->w, n, w);
        q->n.store(0, std::memory_order_relaxed);
        dwq_unlock(*q);
        if (!n) continue;
        if (auto probe = g_deferred_apply_probe.load(std::memory_order_acquire)) probe();
        apply_deferred_writes(w, n);
        g_dw_pending.fetch_sub(1, std::memory_order_acq_rel);
    }
}
bool defer_descriptor_write(uint64_t ptr, na_object_id resource, uint32_t kind, uint32_t format, uint32_t first_sub,
                            uint64_t cbv_va = 0, uint32_t cbv_size = 0)
{
    DeferredQueue* q = my_deferred_queue();
    if (!q) return false;
    dwq_lock(*q);
    if (q->n.load(std::memory_order_relaxed) == kDeferredWrites) {
        dwq_unlock(*q);
        flush_deferred_writes(); // drains this queue among the others
        dwq_lock(*q);
    }
    const uint32_t n = q->n.load(std::memory_order_relaxed);
    q->w[n] = DeferredWrite{ptr, resource, kind, format, first_sub, cbv_size, cbv_va};
    q->n.store(n + 1, std::memory_order_relaxed);
    if (n == 0) g_dw_pending.fetch_add(1, std::memory_order_release);
    dwq_unlock(*q);
    return true;
}

void note_descriptor_write(D3D12_CPU_DESCRIPTOR_HANDLE dst, uint32_t kind, IUnknown* resource, uint32_t format,
                           uint32_t first_sub, uint32_t sub_count, const DescriptorDetails* view = nullptr)
{
    na_ev_descriptor_write e;
    const bool want = init_header_wanted(e, NA_EV_DESCRIPTOR_WRITE, 0);
    if (!want && !view && !t_host_work) {
        // The common case under the bridge: the resource's id is known to this thread (every view
        // after the first of a resource) or there is none (sampler, null view): queue it.
        na_object_id rid = 0;
        if ((!resource || idc_get(resource, &rid)) && defer_descriptor_write(dst.ptr, rid, kind, format, first_sub)) return;
    }
    // The team 7fec1c4: a resource first met through a view (DXGI swap-chain buffers are
    // created by DXGI, never through our creation hooks) is registered BEFORE the
    // descriptor metadata is published, outside the registry lock. Otherwise the view
    // keeps NA_UNKNOWN_U64 forever and the presenting draw's target is invisible.
    // Host-owned work stays unregistered (ensure_resource_registered checks t_host_work).
    // The id returned here is the resource's registry id; the game holds the resource across this
    // call, so it cannot retire before the publish below (WWII: ~1 M view writes/s on the bridge's
    // single thread; the second canonical lookup under the lock was pure repetition).
    // 2026-11-09: the known-resource case (every view after the first) resolves the id under the same
    // shared registry lock that publishes the slot: one lock acquisition per write instead of two.
    // Only a resource not yet registered leaves the lock, registers (outside it, as before) and retries,
    // so the registration still precedes the publish.
    const bool registrable = resource && kind != NA_DESC_SAMPLER;
    na_object_id pre = 0;
    bool registered = false;
    for (;;) {
        const CostScope cost(kCostDescWrite);
        std::shared_lock<RegistryLock> lock(g_m, std::defer_lock);
        { const CostScope wait(kCostDescWriteWait); lock.lock(); }
        const na_object_id rid = pre ? pre : resource ? id_locked(resource) : 0;
        if (registrable && !rid && !registered && !t_host_work) {
            lock.unlock();
            pre = ensure_resource_registered(static_cast<ID3D12Resource*>(resource));
            registered = true; // at most one retry; a failed registration publishes as unknown, as before
            continue;
        }
        if (rid && registrable && !t_host_work) idc_put(resource, rid); // later views of it on this thread are queued
        uint32_t slot = 0;
        DescHeap* h = heap_for_cpu_locked(dst.ptr, &slot);
        if (!h) {
            g_c.unresolved.fetch_add(1);
            return;
        }
        // The registry lock retains the heap/resource identity; only this slot's
        // stripe is exclusive. Publish compact metadata and replay details together.
        std::unique_lock<std::shared_mutex> stripe(h->stripes[slot >> kStripeShift], std::defer_lock);
        { const CostScope wait(kCostDescWriteWait); stripe.lock(); }
        e.heap = h->id;
        e.slot = slot;
        e.slot_version = ++h->versions[slot];
        ++g_operation_revision;
        e.resource = rid;
        if (resource && !e.resource) {
            e.resource = NA_UNKNOWN_U64; // resource-backed, but created before observation
            e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED;
        }
        std::shared_ptr<const DescriptorDetails> prev = std::move(h->info[slot].details);
        h->info[slot] = DescHeap::SlotInfo{kind, e.resource, format, first_sub, 0, 0};
        set_hot_bit(h, slot, kind == NA_DESC_SRV && hot_id_locked(e.resource));
        publish_details(h->info[slot], std::move(prev), view, kind, e.resource);
        break;
    }
    e.descriptor_kind = kind;
    e.format = format;
    e.first_subresource = first_sub;
    e.subresource_count = sub_count;
    g_c.writes.fetch_add(1);
    if (want) emit(e, NA_GROUP_DESCRIPTOR);
}

// Copies of `count` descriptors from src to dst, split wherever either side
// crosses a heap boundary (each event names one source and one destination heap).
void note_descriptor_copy(uint64_t dst, uint64_t src, uint32_t count, uint32_t increment)
{
    while (count) {
        na_ev_descriptor_copy e;
        const bool emit_it = init_header_wanted(e, NA_EV_DESCRIPTOR_COPY, 0);
        uint32_t run = 0;
        bool resolved = false, striped = false;
        {
            // Shared g_m + the slots' stripes (exact same result as the exclusive section,
            // which remains the path for a copy spanning more than kMaxStripes stripes).
            const CostScope cost(kCostDescCopy);
            std::shared_lock<RegistryLock> lock(g_m, std::defer_lock);
            { const CostScope wait(kCostDescCopyWait); lock.lock(); }
            uint32_t ds = 0, ss = 0;
            DescHeap* dh = heap_for_cpu_locked(dst, &ds);
            DescHeap* sh = heap_for_cpu_locked(src, &ss);
            if (dh && sh) {
                resolved = true;
                run = std::min({count, dh->count - ds, sh->count - ss});
                constexpr uint32_t kMaxStripes = 32;
                struct Want { std::shared_mutex* m; bool ex; };
                Want want[kMaxStripes];
                uint32_t nw = 0;
                const auto add = [&](DescHeap* h, uint32_t first, bool ex) {
                    if (!run || !h->stripes) return false;
                    for (uint32_t st = first >> kStripeShift; st <= (first + run - 1) >> kStripeShift; ++st) {
                        if (st >= h->nstripes) return false;
                        std::shared_mutex* m = &h->stripes[st];
                        bool merged = false;
                        for (uint32_t i = 0; i < nw; ++i) if (want[i].m == m) { want[i].ex |= ex; merged = true; }
                        if (merged) continue;
                        if (nw == kMaxStripes) return false;
                        want[nw++] = {m, ex};
                    }
                    return true;
                };
                if (run && add(dh, ds, true) && add(sh, ss, false)) {
                    std::sort(want, want + nw, [](const Want& a, const Want& b) { return std::less<std::shared_mutex*>()(a.m, b.m); });
                    {
                        const CostScope wait(kCostDescCopyWait);
                        for (uint32_t i = 0; i < nw; ++i) { if (want[i].ex) want[i].m->lock(); else want[i].m->lock_shared(); }
                    }
                    ++g_operation_revision;
                    for (uint32_t i = 0; i < run; ++i) {
                        ++dh->versions[ds + i];
                        dh->info[ds + i] = sh->info[ss + i]; // contents follow the source's record-time view
                        set_hot_bit(dh, ds + i, dh->info[ds + i].kind == NA_DESC_SRV && hot_id_locked(dh->info[ds + i].resource));
                    }
                    for (uint32_t i = nw; i-- > 0;) { if (want[i].ex) want[i].m->unlock(); else want[i].m->unlock_shared(); }
                    striped = true;
                } else if (!run) striped = true; // nothing to copy
                e.src_heap = sh->id;
                e.dst_heap = dh->id;
                e.src_slot = ss;
                e.dst_slot = ds;
                e.slot_count = run;
            }
        }
        if (!resolved) {
            g_c.unresolved.fetch_add(1);
            return;
        }
        if (!striped) {
            // Rare (a copy over more than 32 stripes, 2048+ slots): the exclusive section.
            const CostScope cost(kCostDescCopy);
            std::unique_lock<RegistryLock> lock(g_m, std::defer_lock);
            { const CostScope wait(kCostDescCopyWait); lock.lock(); }
            uint32_t ds = 0, ss = 0;
            DescHeap* dh = heap_for_cpu_locked(dst, &ds);
            DescHeap* sh = heap_for_cpu_locked(src, &ss);
            if (!dh || !sh) {
                g_c.unresolved.fetch_add(1);
                return;
            }
            run = std::min({count, dh->count - ds, sh->count - ss});
            ++g_operation_revision;
            for (uint32_t i = 0; i < run; ++i) {
                ++dh->versions[ds + i];
                dh->info[ds + i] = sh->info[ss + i];
                set_hot_bit(dh, ds + i, dh->info[ds + i].kind == NA_DESC_SRV && hot_id_locked(dh->info[ds + i].resource));
            }
            e.src_heap = sh->id;
            e.dst_heap = dh->id;
            e.src_slot = ss;
            e.dst_slot = ds;
            e.slot_count = run;
        }
        g_c.copies.fetch_add(1);
        if (emit_it) emit(e, NA_GROUP_DESCRIPTOR);
        count -= run;
        dst += static_cast<uint64_t>(run) * increment;
        src += static_cast<uint64_t>(run) * increment;
    }
}

// CopyDescriptors with several ranges, as one unit (2026-11-09, WWII p31660: ~580k copy runs/s on the
// D3D11On12 translator thread, the fps bottleneck). The translation layer gathers a shader table with ONE
// CopyDescriptors call: one destination range, one single-descriptor source range per view. Run by run,
// each of those paid the registry lock, two heap searches, its stripe locks, a revision bump and the
// counters. Here the registry lock, the destination heap search and every stripe lock are taken once
// per call; each run still updates exactly the slots, versions, hot bits and events it did run by run
// (in the same order; D3D12 leaves overlapping source/destination undefined). Anything unusual (an
// unresolved heap, a run crossing a heap end, too many runs or stripes) returns false BEFORE any
// change and the caller uses the per-run path unchanged.
std::atomic<uint64_t> g_copy_simple{0}, g_copy_calls{0}, g_copy_batched{0}, g_copy_batched_runs{0}; // per-API-call shape (status line)
bool note_descriptor_copies_batch(const uint64_t* dst, const uint64_t* src, const uint32_t* cnt, uint32_t n, uint32_t increment)
{
    // A gather of 64 single-descriptor sources can touch 64 source stripes plus the destination's.
    constexpr uint32_t kMaxRuns = 64, kMaxStripes = 96;
    if (n < 2 || n > kMaxRuns || !increment) return false;
    struct Run { DescHeap* dh; DescHeap* sh; uint32_t ds, ss; };
    Run runs[kMaxRuns];
    na_ev_descriptor_copy ev[kMaxRuns];
    bool want_ev[kMaxRuns];
    {
        const CostScope cost(kCostDescCopy);
        std::shared_lock<RegistryLock> lock(g_m, std::defer_lock);
        { const CostScope wait(kCostDescCopyWait); lock.lock(); }
        struct Want { std::shared_mutex* m; bool ex; };
        Want want[kMaxStripes];
        uint32_t nw = 0;
        const auto add = [&](DescHeap* h, uint32_t first, uint32_t count, bool ex) {
            if (!h->stripes) return false;
            for (uint32_t st = first >> kStripeShift; st <= (first + count - 1) >> kStripeShift; ++st) {
                if (st >= h->nstripes) return false;
                std::shared_mutex* m = &h->stripes[st];
                bool merged = false;
                for (uint32_t i = 0; i < nw; ++i) if (want[i].m == m) { want[i].ex |= ex; merged = true; }
                if (merged) continue;
                if (nw == kMaxStripes) return false;
                want[nw++] = {m, ex};
            }
            return true;
        };
        DescHeap* last_d = nullptr; DescHeap* last_s = nullptr;
        const auto find = [&](DescHeap*& last, uint64_t ptr, uint32_t* slot) -> DescHeap* {
            if (last && ptr >= last->cpu_start) { // same heap as the previous run: no search
                const uint64_t off = ptr - last->cpu_start;
                if (off % last->increment == 0 && off / last->increment < last->count) { *slot = static_cast<uint32_t>(off / last->increment); return last; }
            }
            DescHeap* h = heap_for_cpu_locked(ptr, slot);
            if (h) last = h;
            return h;
        };
        // Pass 1: resolve every run and collect its stripes; nothing changes yet.
        for (uint32_t r = 0; r < n; ++r) {
            if (!cnt[r]) return false;
            Run& x = runs[r];
            x.dh = find(last_d, dst[r], &x.ds);
            x.sh = find(last_s, src[r], &x.ss);
            if (!x.dh || !x.sh) return false;
            if (cnt[r] > x.dh->count - x.ds || cnt[r] > x.sh->count - x.ss) return false;
            if (!add(x.dh, x.ds, cnt[r], true) || !add(x.sh, x.ss, cnt[r], false)) return false;
        }
        // Pass 2: same per-slot effect as the per-run path, under every stripe at once (global address order).
        std::sort(want, want + nw, [](const Want& a, const Want& b) { return std::less<std::shared_mutex*>()(a.m, b.m); });
        {
            const CostScope wait(kCostDescCopyWait);
            for (uint32_t i = 0; i < nw; ++i) { if (want[i].ex) want[i].m->lock(); else want[i].m->lock_shared(); }
        }
        // Events: the kind is skipped in ordinary play, so the per-run header work is checked once.
        const bool events = !na::observe_internal::KindSkipped(NA_EV_DESCRIPTOR_COPY);
        const bool any_hot_ids = g_hot_n != 0; // under g_m: no SRV can be hot without an id
        for (uint32_t r = 0; r < n; ++r) {
            const Run& x = runs[r];
            DescHeap::SlotInfo* d = &x.dh->info[x.ds];
            const DescHeap::SlotInfo* sinfo = &x.sh->info[x.ss];
            uint64_t* ver = &x.dh->versions[x.ds];
            for (uint32_t i = 0; i < cnt[r]; ++i) {
                ++ver[i];
                d[i] = sinfo[i];
                set_hot_bit(x.dh, x.ds + i, any_hot_ids && d[i].kind == NA_DESC_SRV && hot_id_locked(d[i].resource));
            }
            want_ev[r] = events && init_header_wanted(ev[r], NA_EV_DESCRIPTOR_COPY, 0);
            if (!want_ev[r]) continue;
            ev[r].src_heap = x.sh->id;
            ev[r].dst_heap = x.dh->id;
            ev[r].src_slot = x.ss;
            ev[r].dst_slot = x.ds;
            ev[r].slot_count = cnt[r];
        }
        // One revision step for the whole call, after its writes and before any stripe is released:
        // a reader that read the revision earlier is invalidated, one that reads it now waits on a
        // stripe and then sees every write (the per-run steps gave readers nothing more).
        ++g_operation_revision;
        for (uint32_t i = nw; i-- > 0;) { if (want[i].ex) want[i].m->unlock(); else want[i].m->unlock_shared(); }
    }
    g_c.copies.fetch_add(n);
    g_copy_batched.fetch_add(1, std::memory_order_relaxed); g_copy_batched_runs.fetch_add(n, std::memory_order_relaxed);
    for (uint32_t r = 0; r < n; ++r) if (want_ev[r]) emit(ev[r], NA_GROUP_DESCRIPTOR);
    return true;
}

std::atomic<uint32_t> g_increment[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES] = {};
uint32_t descriptor_increment_cached(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    return type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES ? g_increment[type].load(std::memory_order_relaxed) : 0;
}
uint32_t descriptor_increment(ID3D12Device* dev, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    auto& cache = g_increment;
    if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES) return 0;
    uint32_t v = cache[type].load(std::memory_order_relaxed);
    if (!v) {
        v = dev->GetDescriptorHandleIncrementSize(type);
        cache[type].store(v, std::memory_order_relaxed);
    }
    return v;
}

// ------------------------------------------------------------ device hooks
#define NA_ORIG(name, ret, ...) using name##_fn = ret(STDMETHODCALLTYPE*)(__VA_ARGS__); name##_fn o_##name = nullptr

NA_ORIG(CreateCommandQueue, HRESULT, ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
NA_ORIG(CreateCommandList, HRESULT, ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
NA_ORIG(CreateCommandList1, HRESULT, ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
NA_ORIG(CreateDescriptorHeap, HRESULT, ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
NA_ORIG(CreateConstantBufferView, void, ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
NA_ORIG(CreateShaderResourceView, void, ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
NA_ORIG(CreateUnorderedAccessView, void, ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
NA_ORIG(CreateRenderTargetView, void, ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
NA_ORIG(CreateDepthStencilView, void, ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
NA_ORIG(CreateSampler, void, ID3D12Device*, const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
NA_ORIG(CreateSampler2, void, ID3D12Device11*, const D3D12_SAMPLER_DESC2*, D3D12_CPU_DESCRIPTOR_HANDLE);
#endif
NA_ORIG(CopyDescriptors, void, ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
NA_ORIG(CopyDescriptorsSimple, void, ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
NA_ORIG(CreateCommittedResource, HRESULT, ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
NA_ORIG(CreateCommittedResource1, HRESULT, ID3D12Device4*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
NA_ORIG(CreateCommittedResource2, HRESULT, ID3D12Device8*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
NA_ORIG(CreateHeap, HRESULT, ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
NA_ORIG(CreateHeap1, HRESULT, ID3D12Device4*, const D3D12_HEAP_DESC*, ID3D12ProtectedResourceSession*, REFIID, void**);
NA_ORIG(CreatePlacedResource, HRESULT, ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
NA_ORIG(CreatePlacedResource1, HRESULT, ID3D12Device8*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
NA_ORIG(CreateReservedResource, HRESULT, ID3D12Device*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
NA_ORIG(CreateReservedResource1, HRESULT, ID3D12Device4*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void**);
NA_ORIG(CreateFence, HRESULT, ID3D12Device*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
NA_ORIG(ExecuteCommandLists, void, ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
NA_ORIG(Signal, HRESULT, ID3D12CommandQueue*, ID3D12Fence*, UINT64);
NA_ORIG(Wait, HRESULT, ID3D12CommandQueue*, ID3D12Fence*, UINT64);

// Recursion guard: a runtime implementing one Create* through another hooked
// one must not produce two creations for one object.
thread_local int t_depth = 0;
bool trace_on()
{
    static const bool on = GetEnvironmentVariableW(L"NEURALALIAS_OBSERVE_TRACE", nullptr, 0) != 0;
    return on;
}
struct Depth {
    const char* name;
    explicit Depth(const char* n) : name(n)
    {
        ++t_depth;
        if (trace_on()) { std::printf("checkpoint trace enter %s depth %d\n", name, t_depth); std::fflush(stdout); }
    }
    ~Depth()
    {
        if (trace_on()) { std::printf("checkpoint trace exit %s\n", name); std::fflush(stdout); }
        --t_depth;
    }
    bool outermost() const { return t_depth == 1; }
};

HRESULT STDMETHODCALLTYPE D_CreateCommandQueue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** out)
{
    Depth depth("CreateCommandQueue");
    const HRESULT hr = o_CreateCommandQueue(dev, desc, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) {
        const na_object_id dev_id = device_id(dev);
        na_ev_queue_created e;
        init_header(e, NA_EV_QUEUE_CREATED, NA_EVF_FOUNDATIONAL);
        e.queue = register_object(obj, NA_OBJ_QUEUE);
        e.device = dev_id;
        e.queue_type = desc ? static_cast<uint32_t>(desc->Type) : NA_UNKNOWN_U32;
        e.queue_flags = desc ? static_cast<uint32_t>(desc->Flags) : NA_UNKNOWN_U32;
        remember_creation(obj, e);
        emit(e, NA_GROUP_QUEUE);
    }
    return hr;
}

void list_created(ID3D12Device* dev, IUnknown* obj, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* alloc, bool open)
{
    const na_object_id dev_id = device_id(dev);
    na_ev_list_created e;
    init_header(e, NA_EV_LIST_CREATED, NA_EVF_FOUNDATIONAL);
    e.list = register_object(obj, NA_OBJ_LIST);
    e.device = dev_id;
    // Allocators have no creation event in ABI 0.1; they get an id when first used.
    na_object_id alloc_id = alloc ? lookup(alloc) : 0;
    if (alloc && !alloc_id) {
        bool created = false;
        alloc_id = ensure_registered(alloc, NA_OBJ_ALLOCATOR, &created);
    }
    e.initial_allocator = alloc_id;
    e.list_type = type;
    e.is_bundle = type == D3D12_COMMAND_LIST_TYPE_BUNDLE ? 1u : 0u;
    e.initially_open = open ? 1u : 0u;
    {
        std::unique_lock<RegistryLock> lock(g_m);
        auto it = g_objs.find(canon(obj));
        if (it != g_objs.end() && it->second.list) {
            it->second.list->generation.store(open ? 1 : 0);
            it->second.list->generation_known.store(true);
            it->second.list->recording_observed.store(open);
            it->second.list->comparison_epoch.store(open ? g_comparison_recording.load() : 0);
        }
    }
    remember_creation(obj, e);
    emit(e, NA_GROUP_LIST);
}

HRESULT STDMETHODCALLTYPE D_CreateCommandList(ID3D12Device* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* alloc,
                                              ID3D12PipelineState* pso, REFIID riid, void** out)
{
    Depth depth("CreateCommandList");
    const HRESULT hr = o_CreateCommandList(dev, mask, type, alloc, pso, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) list_created(dev, obj, type, alloc, true);
    return hr;
}

HRESULT STDMETHODCALLTYPE D_CreateCommandList1(ID3D12Device4* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags,
                                               REFIID riid, void** out)
{
    Depth depth("CreateCommandList1");
    const HRESULT hr = o_CreateCommandList1(dev, mask, type, flags, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) list_created(dev, obj, type, nullptr, false);
    return hr;
}

void register_heap(ID3D12Device* dev, IUnknown* obj, ID3D12DescriptorHeap* h, const D3D12_DESCRIPTOR_HEAP_DESC& d, na_object_id id, uint32_t flags);
HRESULT STDMETHODCALLTYPE D_CreateDescriptorHeap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out)
{
    Depth depth("CreateDescriptorHeap");
    const HRESULT hr = o_CreateDescriptorHeap(dev, desc, riid, out);
    IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr;
    if (!obj || !desc) return hr;
    ID3D12DescriptorHeap* h = nullptr;
    if (FAILED(obj->QueryInterface(__uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&h))) || !h) return hr;
    register_heap(dev, obj, h, *desc, register_object(obj, NA_OBJ_DESCRIPTOR_HEAP), NA_EVF_FOUNDATIONAL);
    h->Release();
    return hr;
}

// Builds the heap record and its creation event. `h` is borrowed.
void register_heap(ID3D12Device* dev, IUnknown* obj, ID3D12DescriptorHeap* h, const D3D12_DESCRIPTOR_HEAP_DESC& d, na_object_id id, uint32_t flags)
{
    const D3D12_DESCRIPTOR_HEAP_DESC* desc = &d;
    auto dh = std::make_unique<DescHeap>();
    dh->key = obj;
    dh->cpu_start = h->GetCPUDescriptorHandleForHeapStart().ptr;
    const bool visible = (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    dh->gpu_start = visible ? h->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    dh->increment = descriptor_increment(dev, desc->Type);
    dh->count = desc->NumDescriptors;
    dh->type = desc->Type;
    dh->versions.assign(desc->NumDescriptors, 0);
    dh->info.assign(desc->NumDescriptors, DescHeap::SlotInfo{});
    dh->nstripes = (desc->NumDescriptors + (1u << kStripeShift) - 1) >> kStripeShift;
    dh->stripes.reset(new std::shared_mutex[dh->nstripes ? dh->nstripes : 1]);
    dh->hot.reset(new std::atomic<uint64_t>[dh->nstripes ? dh->nstripes : 1]);
    for (uint32_t i = 0; i < (dh->nstripes ? dh->nstripes : 1); ++i) dh->hot[i].store(0, std::memory_order_relaxed);
    const na_object_id dev_id = device_id(dev);
    na_ev_descriptor_heap_created e;
    init_header(e, NA_EV_DESCRIPTOR_HEAP_CREATED, flags);
    e.heap = id;
    e.device = dev_id;
    e.heap_kind = desc->Type;
    e.descriptor_count = desc->NumDescriptors;
    e.shader_visible = visible ? 1u : 0u;
    dh->id = e.heap;
    {
        std::unique_lock<RegistryLock> lock(g_m);
        // A heap at the same CPU address replaces a destroyed one we never saw retire.
        g_heaps.erase(std::remove_if(g_heaps.begin(), g_heaps.end(), [&](const std::unique_ptr<DescHeap>& x) { return x->key == obj; }),
                      g_heaps.end());
        g_heaps.push_back(std::move(dh));
        heap_index_rebuild();
        ++g_operation_revision;++g_heap_registry_revision;
    }
    remember_creation(obj, e);
    emit(e, NA_GROUP_DESCRIPTOR);
}

// G3-03: a shader-visible heap created before installation, first met in
// SetDescriptorHeaps. Its range becomes resolvable; descriptors written before
// installation stay UNKNOWN (their contents cannot be read back), later
// writes resolve normally.
void ensure_heap_registered(ID3D12DescriptorHeap* h)
{
    if (!h || t_host_work) return;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        for (auto& dh : g_heaps)
            if (dh->key == h) return;
    }
    bool created = false;
    const na_object_id id = ensure_registered(h, NA_OBJ_DESCRIPTOR_HEAP, &created);
    if (!created) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(h->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    g_c.preexisting_heaps.fetch_add(1);
    register_heap(dev, h, h, h->GetDesc(), id, NA_EVF_FOUNDATIONAL | NA_EVF_PREEXISTING | NA_EVF_METHOD_UNOBSERVED);
    dev->Release();
}

void STDMETHODCALLTYPE D_CreateConstantBufferView(ID3D12Device* dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateConstantBufferView(dev, desc, h);
    DescriptorDetails view_args;
    const DescriptorDetails* view = nullptr;
    if(g_operation_snapshots.load()&&!t_host_work&&desc){view_args.explicit_view=true;view_args.cbv=*desc;view=&view_args;}
    na_object_id res = 0;
    uint64_t off = 0;
    bool known = false;
    // ABI 0.1 DESCRIPTOR_WRITE carries no byte offset; the resource identity is
    // what H1 promises. Unresolved / ambiguous ranges are UNKNOWN, never guessed.
    na_ev_descriptor_write e;
    const bool want = init_header_wanted(e, NA_EV_DESCRIPTOR_WRITE, 0);
    // p22748 (2026-11-09): CBV writes are nearly all of the bridge's view writes (one per constant
    // buffer bind per draw) and none took the deferred path. Queue them like other views: same slot
    // record, the address resolved when the batch is applied.
    if (!want && !view && !t_host_work &&
        defer_descriptor_write(h.ptr, 0, NA_DESC_CBV, NA_UNKNOWN_U32, 0, desc ? desc->BufferLocation : 0, desc ? desc->SizeInBytes : 0))
        return;
    {
        const CostScope cost(kCostDescWrite);
        std::shared_lock<RegistryLock> lock(g_m, std::defer_lock);
        { const CostScope wait(kCostDescWriteWait); lock.lock(); }
        if(desc&&desc->BufferLocation)known=resolve_va_locked(desc->BufferLocation,&res,&off);
        if(!known)e.hdr.flags|=NA_EVF_METHOD_UNOBSERVED;
        uint32_t slot = 0;
        DescHeap* dh = heap_for_cpu_locked(h.ptr, &slot);
        if (!dh) {
            g_c.unresolved.fetch_add(1);
            return;
        }
        std::unique_lock<std::shared_mutex> stripe(dh->stripes[slot >> kStripeShift], std::defer_lock);
        { const CostScope wait(kCostDescWriteWait); stripe.lock(); }
        e.heap = dh->id;
        e.slot = slot;
        e.slot_version = ++dh->versions[slot];
        ++g_operation_revision;
        std::shared_ptr<const DescriptorDetails> prev = std::move(dh->info[slot].details);
        dh->info[slot] = DescHeap::SlotInfo{NA_DESC_CBV, desc && desc->BufferLocation ? (known ? res : NA_UNKNOWN_U64) : 0, NA_UNKNOWN_U32, 0,
                                            known ? off : 0, desc ? desc->SizeInBytes : 0};
        publish_details(dh->info[slot], std::move(prev), view, NA_DESC_CBV, dh->info[slot].resource);
        set_hot_bit(dh, slot, false);
    }
    e.descriptor_kind = NA_DESC_CBV;
    e.resource = desc && desc->BufferLocation ? (known ? res : NA_UNKNOWN_U64) : 0;
    e.format = NA_UNKNOWN_U32;
    e.first_subresource = 0;
    e.subresource_count = 1;
    g_c.writes.fetch_add(1);
    if (want) emit(e, NA_GROUP_DESCRIPTOR);
}

// ---- Depth reads (j2/depth_reads.cpp; core/depth_unjitter.hpp says why). The game's shader
// reads of one depth texture are made on a TWIN the host fills with the raster jitter taken back
// out. The game's depth itself is untouched: depth tests, the host's own readers and the registry
// all keep the game's texture, and the registry keeps recording the game's view as the game made
// it. Only the descriptor the DRIVER gets names the twin, and only for a view of the depth plane
// (a stencil view stays on the game's texture). One pointer comparison on the view-creation path.
// A read that is missed (a view in a heap the registry never saw, a copy of the depth texture
// itself) simply stays on the game's depth, as without this.
std::atomic<ID3D12Resource*> g_dr_depth{nullptr}, g_dr_twin{nullptr};
std::atomic<uint64_t> g_dr_created{0}, g_dr_swept{0}, g_dr_readable{0}, g_dr_other{0};
std::atomic<DepthReadableListener> g_dr_listener{nullptr};
std::atomic<DepthPendingListener> g_dr_pending_listener{nullptr};
std::atomic<DepthPendingListener> g_dr_real_depth_listener{nullptr};
std::atomic<uint64_t> g_dr_unknown_view{0}, g_dr_raced{0};
thread_local ID3D12GraphicsCommandList* t_dr_pending = nullptr; // this thread's recording waiting for its next draw
thread_local int t_barrier_nest = 0; // a runtime or debug layer forwarding ONE game barrier through another list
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

void STDMETHODCALLTYPE D_CreateShaderResourceView(ID3D12Device* dev, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    ID3D12Resource* driver = r;
    if (r && d && r == g_dr_depth.load(std::memory_order_acquire) && !t_host_work &&
        depth_picture_view(*d)) {
        if (ID3D12Resource* twin = g_dr_twin.load(std::memory_order_acquire)) {
            driver = twin;
            g_dr_created.fetch_add(1, std::memory_order_relaxed);
        }
    }
    o_CreateShaderResourceView(dev, driver, d, h);
    uint32_t first = NA_UNKNOWN_U32, count = NA_UNKNOWN_U32;
    if (d && d->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) { first = d->Texture2D.MostDetailedMip; count = d->Texture2D.MipLevels; }
    DescriptorDetails view_args;
    const DescriptorDetails* view = nullptr;
    // A view of a depth plane always keeps its exact description: should the depth get a twin later,
    // the view (and every copy of it) can then be recreated on the twin exactly as the game made it.
    const bool depth_plane = r && d && depth_picture_view(*d) &&
                             (r->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if ((g_operation_snapshots.load() || depth_plane) && !t_host_work) {
        view = &view_args; view_args.explicit_view = d != nullptr; if (d) view_args.srv = *d;
    }
    note_descriptor_write(h, NA_DESC_SRV, r, d ? static_cast<uint32_t>(d->Format) : NA_UNKNOWN_U32, first, count,view);
}

void STDMETHODCALLTYPE D_CreateUnorderedAccessView(ID3D12Device* dev, ID3D12Resource* r, ID3D12Resource* counter,
                                                    const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateUnorderedAccessView(dev, r, counter, d, h);
    uint32_t first = NA_UNKNOWN_U32, count = NA_UNKNOWN_U32;
    if (d && d->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) { first = d->Texture2D.MipSlice; count = 1; }
    DescriptorDetails view_args;
    const DescriptorDetails* view = nullptr;
    if (g_operation_snapshots.load() && !t_host_work) {
        view = &view_args; view_args.explicit_view = d != nullptr; if (d) view_args.uav = *d;
        bool created = false; view_args.counter = counter ? ensure_registered(counter, NA_OBJ_RESOURCE, &created) : 0;
    }
    note_descriptor_write(h, NA_DESC_UAV, r, d ? static_cast<uint32_t>(d->Format) : NA_UNKNOWN_U32, first, count,view);
}

void STDMETHODCALLTYPE D_CreateRenderTargetView(ID3D12Device* dev, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateRenderTargetView(dev, r, d, h);
    uint32_t first = NA_UNKNOWN_U32, count = NA_UNKNOWN_U32;
    if (!d || d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) { first = d ? d->Texture2D.MipSlice : 0; count = 1; }
    else if (r && d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && d->Texture2DArray.ArraySize == 1) {
        // One slice of an array: subresource = mip + slice * mip count (plane 0).
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        first = d->Texture2DArray.MipSlice + d->Texture2DArray.FirstArraySlice * rd.MipLevels;
        count = 1;
    }
    else if (d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS) { first = 0; count = 1; }
    else if (d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY && d->Texture2DMSArray.ArraySize == 1) {
        first = d->Texture2DMSArray.FirstArraySlice; count = 1; // MSAA textures have exactly one mip
    }
    DescriptorDetails view_args;
    const DescriptorDetails* view = nullptr;
    if (g_operation_snapshots.load() && !t_host_work) {
        view = &view_args; view_args.explicit_view = d != nullptr; if (d) view_args.rtv = *d;
    }
    note_descriptor_write(h, NA_DESC_RTV, r, d ? static_cast<uint32_t>(d->Format) : NA_UNKNOWN_U32, first, count,view);
}

// Depth views that cannot write depth: the picture behind one is not in its depth-write state (centred_settle).
std::mutex g_depth_read_only_m;
auto& g_depth_read_only = *new std::unordered_set<SIZE_T>();
void STDMETHODCALLTYPE D_CreateDepthStencilView(ID3D12Device* dev, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateDepthStencilView(dev, r, d, h);
    {
        const std::lock_guard<std::mutex> lock(g_depth_read_only_m);
        if (d && (d->Flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH)) g_depth_read_only.insert(h.ptr);
        else if (!g_depth_read_only.empty()) g_depth_read_only.erase(h.ptr);
    }
    uint32_t first = NA_UNKNOWN_U32, count = NA_UNKNOWN_U32;
    if (!d || d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D) { first = d ? d->Texture2D.MipSlice : 0; count = 1; }
    else if (r && d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY && d->Texture2DArray.ArraySize == 1) {
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        first = d->Texture2DArray.MipSlice + d->Texture2DArray.FirstArraySlice * rd.MipLevels; // plane 0
        count = 1;
    }
    else if (d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS) { first = 0; count = 1; }
    else if (d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY && d->Texture2DMSArray.ArraySize == 1) {
        first = d->Texture2DMSArray.FirstArraySlice; count = 1;
    }
    DescriptorDetails view_args;
    const DescriptorDetails* view = nullptr;
    if (g_operation_snapshots.load() && !t_host_work) {
        view = &view_args; view_args.explicit_view = d != nullptr; if (d) view_args.dsv = *d;
    }
    note_descriptor_write(h, NA_DESC_DSV, r, d ? static_cast<uint32_t>(d->Format) : NA_UNKNOWN_U32, first, count,view);
}

// Texture LOD (mip) bias for temporal reconstruction (J2 DLAA): with jitter and
// accumulation, textures must be sampled one mip sharper than for a single
// frame, or every frame is already low-passed and the accumulated picture loses
// texture detail (wood planks, roof tiles). Applied to samplers that actually
// use mips (linear / anisotropic mip filtering, MaxLOD > 0); never to
// comparison (shadow) samplers or point-mip lookups. 0 = off.
std::atomic<float> g_mip_bias{0.0f};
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
static_assert(kMipCount <= 7, "Obj::Twins holds 7 levels");
// Anisotropic index of a variant = af::Action (core/anisotropic_auto.hpp): 0 the game's own,
// 1 automatic (world samplers below 8x -> 16x), 2 forced 16x; 3 is unused. Levels for readouts.
constexpr uint32_t kAfLevels[4] = {0, 16, 16, 0};
std::atomic<uint32_t> g_mip_level_mask{0x7u}; // levels built at creation (bit i = kMipLevels[i])
// Background warm-up (the tester 2026-11-06: "mip does nothing"; a choice not built at load took
// 25-30 s, so a quick A/B never switched). After the chosen level is live, the worker builds the
// menu's levels (0, -0.5, -1) and the DLSS modes' automatic levels at the in-use filtering, one
// at a time at below-normal priority, so a later switch is immediate. [j2] mip_prewarm=0 = off.
std::atomic<bool> g_mip_prewarm{true};
std::atomic<uint64_t> g_mip_warmed{0}; // levels completed by warm-up (statistics)
std::atomic<uint64_t> g_mip_parallel_passes{0}; // passes whose pipelines were shared with the background pool
std::atomic<int> g_pre_af{0};              // anisotropic index built at creation (the saved one)
std::atomic<int> g_pre_level{0};           // the saved mip level
// 0 = not following (explicit calls only), 1 = load: creation follows the detector, 2 = live.
std::atomic<int> g_af_follow{0};
// Variants packed as level | af << 4; 0 = the game's own objects.
std::atomic<uint32_t> g_var_want{0};       // chosen (menu / saved activation)
std::atomic<uint32_t> g_var_live{0};       // in use: what recordings latch at Reset
std::atomic<uint64_t> g_var_request_tick{0}; // event log: when the current choice was asked for
std::atomic<bool> g_var_missing{false};    // a lookup met an object without the live variant: refill
std::atomic<uint64_t> g_var_done{0}, g_var_total{0};
// Never destroyed (the worker is detached and may still wait at process exit).
std::mutex& g_var_m = *new std::mutex();   // the worker's wake-up and the want/live hand-over
std::condition_variable& g_var_cv = *new std::condition_variable();
bool g_var_started = false;
std::atomic<uint64_t> g_var_static_changed[kMipCount * 4]; // static samplers changed, per variant
std::atomic<uint64_t> g_var_aniso_changed[kMipCount * 4]; // AF changes only, not mip-bias changes
std::atomic<bool> g_mip_switched{false};   // a variant other than the game's has been in use (enables lookups)
std::atomic<bool> g_mip_live_enabled{false}; // twins are built only when J2 enables live switching
std::atomic<uint64_t> g_mip_twin_rs{0}, g_mip_twin_pso{0}, g_mip_untwinned{0}, g_mip_fallbacks{0}, g_mip_twin_fail{0};
// Draw-time proof: binds that really went to the
// driver as twins vs kept the game's object, summed once per recording at its next Reset.
std::atomic<uint64_t> g_mip_bound_pso_twin{0}, g_mip_bound_pso_game{0}, g_mip_bound_rs_twin{0}, g_mip_bound_rs_game{0};
int var_level(uint32_t v) { return static_cast<int>(v & 15u) < kMipCount ? static_cast<int>(v & 15u) : 0; }
int var_af(uint32_t v) { return static_cast<int>(v >> 4 & 3u); }
uint32_t var_pack(int level, int af) { return static_cast<uint32_t>(level) | static_cast<uint32_t>(af) << 4; }
int af_index(uint32_t action) { return action == na::af::kAuto16 ? 1 : action == na::af::kForce16 ? 2 : 0; }
int nearest_mip_level(float b)
{
    int best = 0;
    for (int i = 1; i < kMipCount; ++i)
        if (std::fabs(b - kMipLevels[i]) < std::fabs(b - kMipLevels[best])) best = i;
    return best;
}
std::atomic<bool> g_edited_heap_sampler{false}, g_untracked_sampler_edit{false};
std::mutex g_sampler_changes; // after the shared registry lock; never held across driver calls
void mark_sampler(DescHeap* heap, uint32_t slot, bool changed)
{
    if (!heap || slot >= heap->count || heap->type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        if (changed) g_untracked_sampler_edit.store(true);
        return;
    }
    if (heap->changed_samplers.empty()) {
        if (!changed) return;
        heap->changed_samplers.resize(heap->count);
    }
    if (bool(heap->changed_samplers[slot]) == changed) return;
    heap->changed_samplers[slot] = changed;
    if (changed) ++heap->changed_sampler_count;
    else --heap->changed_sampler_count;
}

void note_sampler_change(uint64_t handle, bool changed)
{
    if (changed) g_edited_heap_sampler.store(true, std::memory_order_relaxed);
    else if (!g_edited_heap_sampler.load(std::memory_order_relaxed)) return;
    std::shared_lock<RegistryLock> registry(g_m);
    uint32_t slot = 0;
    auto* heap = heap_for_cpu_locked(handle, &slot);
    std::lock_guard<std::mutex> changes(g_sampler_changes);
    mark_sampler(heap, slot, changed);
}

void copy_sampler_changes(uint64_t dst, uint64_t src, uint32_t count)
{
    if (!g_edited_heap_sampler.load(std::memory_order_relaxed)) return;
    std::shared_lock<RegistryLock> registry(g_m);
    uint32_t ds = 0, ss = 0;
    auto* dest = heap_for_cpu_locked(dst, &ds);
    const auto* source = heap_for_cpu_locked(src, &ss);
    std::lock_guard<std::mutex> changes(g_sampler_changes);
    if ((!source || source->changed_samplers.empty()) && (!dest || dest->changed_samplers.empty())) return;
    if ((dest && count > dest->count - ds) || (source && count > source->count - ss)) {
        g_untracked_sampler_edit.store(true);
        return;
    }
    for (uint32_t i = 0; i < count; ++i)
        mark_sampler(dest, ds + i, source && !source->changed_samplers.empty() && source->changed_samplers[ss + i]);
}
std::atomic<uint64_t> g_biased_samplers{0}, g_biased_static{0};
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
float clamp_lod(float v) { return v < -16.0f ? -16.0f : (v > 15.99f ? 15.99f : v); }
// Anisotropic filtering on world samplers (af::Apply), where the game samples its textures,
// before DLSS, so DLSS gets the sharper oblique detail. Heap samplers get the action in force
// when the game creates them, and again whenever the game copies them into a shader-visible
// heap (apply_sampler_upload); static samplers through the live twins.
std::atomic<uint32_t> g_aniso_level{0}; // af::Action for sampler descriptors created from now on
std::atomic<uint64_t> g_aniso_samplers{0}, g_aniso_static{0}, g_aniso_already{0};
std::atomic<uint64_t> g_sampler_calls{0}, g_sampler2_calls{0}; // the game's CreateSampler / CreateSampler2 calls
template <typename SD>
bool apply_aniso(SD& d)
{
    const uint32_t action = g_comparison_recording.load(std::memory_order_relaxed) ? 0 : g_aniso_level.load(std::memory_order_relaxed);
    if (action == na::af::kKeep || !sampler_wants_aniso(d)) return false;
    if (!aniso_to(d, action)) {
        g_aniso_already.fetch_add(1, std::memory_order_relaxed); // the game's own filtering already meets it
        return false;
    }
    return true;
}
// The tester's total-bias rule: DLAA automatically targets exactly -1, including the
// native value. Native -1 needs no change; native 0 -> -1, native -0.5 -> -1,
// native -1.5 -> -1. Zero is the temporary comparison with the original sampler.
float biased(float native, float target)
{
    if (target == 0.0f) return native;
    return clamp_lod(target);
}
// The game's static samplers as variant (level, af) wants them; returns how many changed.
uint32_t variant_samplers(std::vector<D3D12_STATIC_SAMPLER_DESC>& ss, int level, int af,uint32_t* aniso_changed=nullptr)
{
    uint32_t changed = 0;
    for (auto& x : ss) {
        const bool bias=sampler_wants_bias(x),aniso=sampler_wants_aniso(x);
        if(!bias&&!aniso)continue;
        bool c = false;
        const float nb = bias?biased(x.MipLODBias, kMipLevels[level]):x.MipLODBias;
        if (nb != x.MipLODBias) { x.MipLODBias = nb; c = true; }
        if (aniso&&aniso_to(x, uint32_t(af))) { c = true;if(aniso_changed)++*aniso_changed; }
        if (c) ++changed;
    }
    return changed;
}
// The game's own biases on surface samplers, observed whether or not we bias.
std::mutex g_native_m;
uint64_t g_native_neg = 0, g_native_zero = 0, g_native_pos = 0;
uint64_t g_native_surface = 0,g_native_af16 = 0;
float g_native_min = 0.0f, g_native_max = 0.0f;
void note_native(float b,uint32_t anisotropy,bool bias_eligible)
{
    std::lock_guard<std::mutex> lock(g_native_m);
    if(bias_eligible){
        const bool first = !(g_native_neg || g_native_zero || g_native_pos);
        if (b < 0.0f) ++g_native_neg; else if (b > 0.0f) ++g_native_pos; else ++g_native_zero;
        if (first || b < g_native_min) g_native_min = b;
        if (first || b > g_native_max) g_native_max = b;
    }
    ++g_native_surface;if(anisotropy>=16)++g_native_af16;
}

// The game's own sampler table: every distinct sampler the game
// creates (heap, heap v2, static in a root signature) with how many times, so a log answers
// "are the materials already 16x / already biased?" without a capture.
struct SamplerRow { uint32_t kind, filter, aniso, u, v, w, cmp; float bias, min_lod, max_lod; uint64_t count; };
std::mutex g_sampler_table_m;
std::vector<SamplerRow> g_sampler_table;
std::atomic<uint64_t> g_sampler_table_total{0}, g_sampler_table_overflow{0};
template <typename D>
void note_sampler_desc(uint32_t kind, const D& d)
{
    g_sampler_table_total.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_sampler_table_m);
    for (SamplerRow& r : g_sampler_table)
        if (r.kind == kind && r.filter == uint32_t(d.Filter) && r.aniso == d.MaxAnisotropy && r.u == uint32_t(d.AddressU) &&
            r.v == uint32_t(d.AddressV) && r.w == uint32_t(d.AddressW) && r.cmp == uint32_t(d.ComparisonFunc) &&
            r.bias == d.MipLODBias && r.min_lod == d.MinLOD && r.max_lod == d.MaxLOD) { ++r.count; return; }
    if (g_sampler_table.size() >= 256) { g_sampler_table_overflow.fetch_add(1, std::memory_order_relaxed); return; }
    g_sampler_table.push_back({kind, uint32_t(d.Filter), d.MaxAnisotropy, uint32_t(d.AddressU), uint32_t(d.AddressV), uint32_t(d.AddressW),
                               uint32_t(d.ComparisonFunc), d.MipLODBias, d.MinLOD, d.MaxLOD, 1});
}

std::atomic<uint64_t> g_visible_sampler_uploads{0};
std::atomic<float> g_visible_sampler_bias{0.0f};

void visible_sampler_bias(float bias)
{
    g_visible_sampler_bias.store(bias, std::memory_order_relaxed);
    g_visible_sampler_uploads.fetch_add(1, std::memory_order_release);
}

bool shader_visible_sampler(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    const auto* heap = heap_for_cpu_locked(handle.ptr, &slot);
    return heap && heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && heap->gpu_start;
}

void STDMETHODCALLTYPE D_CreateSampler(ID3D12Device* dev, const D3D12_SAMPLER_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    if (!t_host_work) g_sampler_calls.fetch_add(1, std::memory_order_relaxed);
    if (d && !t_host_work) { note_sampler_desc(0, *d); na::af::Global().Observe(af_facts(*d)); }
    const float bias = g_comparison_recording.load(std::memory_order_relaxed) ? 0.f : g_mip_bias.load(std::memory_order_relaxed);
    const bool surface = d && !t_host_work && sampler_wants_bias(*d);
    const bool aniso_surface = d && !t_host_work && sampler_wants_aniso(*d);
    if (aniso_surface) note_native(d->MipLODBias,D3D12_DECODE_IS_ANISOTROPIC_FILTER(d->Filter)?d->MaxAnisotropy:0,surface);
    D3D12_SAMPLER_DESC m = d ? *d : D3D12_SAMPLER_DESC{};
    const bool bias_it = surface && bias != 0.0f && biased(d->MipLODBias, bias) != d->MipLODBias;
    if (bias_it) m.MipLODBias = biased(m.MipLODBias, bias);
    const bool aniso_it = aniso_surface && apply_aniso(m);
    if (bias_it || aniso_it) {
        o_CreateSampler(dev, &m, h);
        if (bias_it) g_biased_samplers.fetch_add(1, std::memory_order_relaxed);
        if (aniso_it) g_aniso_samplers.fetch_add(1, std::memory_order_relaxed);
    } else {
        o_CreateSampler(dev, d, h);
    }
    if (!t_host_work) note_sampler_change(h.ptr, bias_it || aniso_it);
    SamplerRecipe recipe;
    const bool retain = surface && g_mip_live_enabled.load(std::memory_order_relaxed);
    if (retain) {
        recipe.desc = m;
        recipe.native_bias = d->MipLODBias;
        recipe.stored_bias = m.MipLODBias;
        recipe.world = aniso_surface;
        recipe.native_filter = uint32_t(d->Filter); recipe.native_aniso = d->MaxAnisotropy;
        recipe.stored_filter = uint32_t(m.Filter); recipe.stored_aniso = m.MaxAnisotropy;
        if (shader_visible_sampler(h)) visible_sampler_bias(recipe.stored_bias);
    }
    note_descriptor_write(h, NA_DESC_SAMPLER, nullptr, NA_UNKNOWN_U32, NA_UNKNOWN_U32, NA_UNKNOWN_U32, retain ? &recipe : nullptr);
}
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
// ID3D12Device11::CreateSampler2 (Agility SDK games): the same sampler as CreateSampler with
// integer border colours / flags. It was never hooked, so a game that creates its material
// samplers this way got neither the mip bias nor anisotropic filtering (the tester 2026-11-05:
// "x16 shows no difference", raised=0). Same rules as D_CreateSampler.
void STDMETHODCALLTYPE D_CreateSampler2(ID3D12Device11* dev, const D3D12_SAMPLER_DESC2* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    if (!t_host_work) g_sampler2_calls.fetch_add(1, std::memory_order_relaxed);
    if (d && !t_host_work) { note_sampler_desc(1, *d); na::af::Global().Observe(af_facts(*d)); }
    const float bias = g_comparison_recording.load(std::memory_order_relaxed) ? 0.f : g_mip_bias.load(std::memory_order_relaxed);
    const bool surface = d && !t_host_work && sampler_wants_bias(*d);
    const bool aniso_surface = d && !t_host_work && sampler_wants_aniso(*d);
    if (aniso_surface) note_native(d->MipLODBias,D3D12_DECODE_IS_ANISOTROPIC_FILTER(d->Filter)?d->MaxAnisotropy:0,surface);
    D3D12_SAMPLER_DESC2 m = d ? *d : D3D12_SAMPLER_DESC2{};
    const bool bias_it = surface && bias != 0.0f && biased(d->MipLODBias, bias) != d->MipLODBias;
    if (bias_it) m.MipLODBias = biased(m.MipLODBias, bias);
    const bool aniso_it = aniso_surface && apply_aniso(m);
    if (bias_it || aniso_it) {
        o_CreateSampler2(dev, &m, h);
        if (bias_it) g_biased_samplers.fetch_add(1, std::memory_order_relaxed);
        if (aniso_it) g_aniso_samplers.fetch_add(1, std::memory_order_relaxed);
    } else {
        o_CreateSampler2(dev, d, h);
    }
    if (!t_host_work) note_sampler_change(h.ptr, bias_it || aniso_it);
    SamplerRecipe recipe;
    const bool retain = surface && g_mip_live_enabled.load(std::memory_order_relaxed);
    if (retain) {
        recipe.desc2 = m;
        recipe.modern = true;
        recipe.native_bias = d->MipLODBias;
        recipe.stored_bias = m.MipLODBias;
        recipe.world = aniso_surface;
        recipe.native_filter = uint32_t(d->Filter); recipe.native_aniso = d->MaxAnisotropy;
        recipe.stored_filter = uint32_t(m.Filter); recipe.stored_aniso = m.MaxAnisotropy;
        if (shader_visible_sampler(h)) visible_sampler_bias(recipe.stored_bias);
    }
    note_descriptor_write(h, NA_DESC_SAMPLER, nullptr, NA_UNKNOWN_U32, NA_UNKNOWN_U32, NA_UNKNOWN_U32, retain ? &recipe : nullptr);
}
#endif

// D3D11On12 stages samplers in CPU heaps and refreshes shader-visible tables
// with CopyDescriptors. Change only that fresh destination, within the game's
// original write. CPU recipes stay intact, including through CPU-to-CPU copies.
void apply_sampler_upload(ID3D12Device* dev, uint64_t dst, uint64_t src, uint32_t n, uint32_t inc)
{
    if (!n || t_host_work) return;
    copy_sampler_changes(dst, src, n);
    if (!g_mip_live_enabled.load(std::memory_order_relaxed)) return;
    const bool native = g_comparison_recording.load(std::memory_order_relaxed) != 0;
    const float target = native ? 0.f : g_mip_bias.load(std::memory_order_relaxed);
    const uint32_t af_action = native ? 0 : g_aniso_level.load(std::memory_order_relaxed);
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
    Microsoft::WRL::ComPtr<ID3D12Device11> device11;
#endif
    uint32_t copied = 0;
    while (copied < n) {
        std::array<std::shared_ptr<const SamplerRecipe>, 16> recipes{};
        uint32_t run = 0;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            uint32_t ds = 0, ss = 0;
            const auto* dest = heap_for_cpu_locked(dst + uint64_t(copied) * inc, &ds);
            const auto* source = heap_for_cpu_locked(src + uint64_t(copied) * inc, &ss);
            if (!dest || !source || !dest->gpu_start || source->gpu_start ||
                dest->type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER || source->type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
            run = std::min({n - copied, dest->count - ds, source->count - ss, uint32_t(recipes.size())});
            SlotShared stripe;
            for (uint32_t i = 0; i < run; ++i) {
                stripe.lock(source, ss + i);
                const auto& info = source->info[ss + i];
                if (info.kind == NA_DESC_SAMPLER) recipes[i] = std::static_pointer_cast<const SamplerRecipe>(info.details);
            }
        }
        if (!run) return;
        for (uint32_t i = 0; i < run; ++i) {
            const auto& recipe = recipes[i];
            if (!recipe) continue;
            float total = biased(recipe->native_bias, target);
            uint32_t filter = recipe->stored_filter, aniso = recipe->stored_aniso;
            if (recipe->world) {
                na::af::Facts f = recipe->native_af();
                na::af::Apply(f, af_action);
                filter = f.filter; aniso = f.max_anisotropy;
            }
            if (total != recipe->stored_bias || filter != recipe->stored_filter || aniso != recipe->stored_aniso) {
                const D3D12_CPU_DESCRIPTOR_HANDLE handle{static_cast<SIZE_T>(dst + uint64_t(copied + i) * inc)};
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
                if (recipe->modern) {
                    if (!device11) dev->QueryInterface(IID_PPV_ARGS(&device11));
                    if (device11) {
                        auto desc = recipe->desc2;
                        desc.MipLODBias = total;
                        desc.Filter = D3D12_FILTER(filter);
                        desc.MaxAnisotropy = aniso;
                        o_CreateSampler2(device11.Get(), &desc, handle);
                    } else {
                        total = recipe->stored_bias;
                        filter = recipe->stored_filter;
                        aniso = recipe->stored_aniso;
                    }
                } else
#endif
                {
                    auto desc = recipe->desc;
                    desc.MipLODBias = total;
                    desc.Filter = D3D12_FILTER(filter);
                    desc.MaxAnisotropy = aniso;
                    o_CreateSampler(dev, &desc, handle);
                }
                note_sampler_change(handle.ptr, total != recipe->native_bias || filter != recipe->native_filter ||
                                                aniso != recipe->native_aniso);
            }
            visible_sampler_bias(total);
        }
        copied += run;
    }
}

void STDMETHODCALLTYPE D_CopyDescriptors(ID3D12Device* dev, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDescriptors(dev, nd, ds, dsz, ns, ss, ssz, type);
    if (!ds || !ss) return;
    const uint32_t inc = descriptor_increment(dev, type);
    // Walk both range lists in step; null size arrays mean ranges of 1. The runs are gathered first
    // and applied as one unit when they fit (note_descriptor_copies_batch); otherwise run by run.
    constexpr uint32_t kBatch = 64;
    uint64_t bd[kBatch], bs[kBatch];
    uint32_t bc[kBatch], nb = 0;
    bool fits = true;
    {
        uint32_t di = 0, si = 0, doff = 0, soff = 0;
        while (di < nd && si < ns) {
            const uint32_t dlen = dsz ? dsz[di] : 1, slen = ssz ? ssz[si] : 1;
            if (doff >= dlen) { ++di; doff = 0; continue; }
            if (soff >= slen) { ++si; soff = 0; continue; }
            const uint32_t run = std::min(dlen - doff, slen - soff);
            if (nb == kBatch) { fits = false; break; }
            bd[nb] = ds[di].ptr + static_cast<uint64_t>(doff) * inc;
            bs[nb] = ss[si].ptr + static_cast<uint64_t>(soff) * inc;
            bc[nb++] = run;
            doff += run;
            soff += run;
        }
    }
    g_copy_calls.fetch_add(1, std::memory_order_relaxed);
    if (fits && note_descriptor_copies_batch(bd, bs, bc, nb, inc)) {
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
            for (uint32_t i = 0; i < nb; ++i) apply_sampler_upload(dev, bd[i], bs[i], bc[i], inc);
        return;
    }
    uint32_t di = 0, si = 0, doff = 0, soff = 0;
    while (di < nd && si < ns) {
        const uint32_t dlen = dsz ? dsz[di] : 1, slen = ssz ? ssz[si] : 1;
        if (doff >= dlen) { ++di; doff = 0; continue; }
        if (soff >= slen) { ++si; soff = 0; continue; }
        const uint32_t run = std::min(dlen - doff, slen - soff);
        const uint64_t dst = ds[di].ptr + uint64_t(doff) * inc, src = ss[si].ptr + uint64_t(soff) * inc;
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) apply_sampler_upload(dev, dst, src, run, inc);
        note_descriptor_copy(dst, src, run, inc);
        doff += run;
        soff += run;
    }
}

void STDMETHODCALLTYPE D_CopyDescriptorsSimple(ID3D12Device* dev, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                               D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDescriptorsSimple(dev, n, dst, src, type);
    g_copy_simple.fetch_add(1, std::memory_order_relaxed);
    const uint32_t inc = descriptor_increment(dev, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) apply_sampler_upload(dev, dst.ptr, src.ptr, n, inc);
    note_descriptor_copy(dst.ptr, src.ptr, n, inc);
}

HRESULT STDMETHODCALLTYPE D_CreateCommittedResource(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* p, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* d,
                                                    D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, REFIID riid, void** out)
{
    Depth depth("CreateCommittedResource");
    const HRESULT hr = o_CreateCommittedResource(dev, p, f, d, s, c, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_COMMITTED, nullptr, 0, p, s);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreateCommittedResource1(ID3D12Device4* dev, const D3D12_HEAP_PROPERTIES* p, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* d,
                                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, ID3D12ProtectedResourceSession* ps, REFIID riid, void** out)
{
    Depth depth("CreateCommittedResource1");
    const HRESULT hr = o_CreateCommittedResource1(dev, p, f, d, s, c, ps, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_COMMITTED, nullptr, 0, p, s);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreateCommittedResource2(ID3D12Device8* dev, const D3D12_HEAP_PROPERTIES* p, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC1* d,
                                                     D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, ID3D12ProtectedResourceSession* ps, REFIID riid, void** out)
{
    Depth depth("CreateCommittedResource2");
    const HRESULT hr = o_CreateCommittedResource2(dev, p, f, d, s, c, ps, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_COMMITTED, nullptr, 0, p, s);
    return hr;
}

void heap_created(ID3D12Device* dev, IUnknown* obj, const D3D12_HEAP_DESC* desc)
{
    const na_object_id dev_id = device_id(dev);
    na_ev_resource_heap_created e;
    init_header(e, NA_EV_RESOURCE_HEAP_CREATED, NA_EVF_FOUNDATIONAL);
    e.heap = register_object(obj, NA_OBJ_RESOURCE_HEAP);
    e.device = dev_id;
    e.size_in_bytes = desc ? desc->SizeInBytes : NA_UNKNOWN_U64;
    e.heap_type = desc ? static_cast<uint32_t>(desc->Properties.Type) : NA_UNKNOWN_U32;
    e.heap_flags = desc ? static_cast<uint32_t>(desc->Flags) : NA_UNKNOWN_U32;
    remember_creation(obj, e);
    emit(e, NA_GROUP_RESOURCE);
}
HRESULT STDMETHODCALLTYPE D_CreateHeap(ID3D12Device* dev, const D3D12_HEAP_DESC* desc, REFIID riid, void** out)
{
    Depth depth("CreateHeap");
    const HRESULT hr = o_CreateHeap(dev, desc, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) heap_created(dev, obj, desc);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreateHeap1(ID3D12Device4* dev, const D3D12_HEAP_DESC* desc, ID3D12ProtectedResourceSession* ps, REFIID riid, void** out)
{
    Depth depth("CreateHeap1");
    const HRESULT hr = o_CreateHeap1(dev, desc, ps, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) heap_created(dev, obj, desc);
    return hr;
}

HRESULT STDMETHODCALLTYPE D_CreatePlacedResource(ID3D12Device* dev, ID3D12Heap* heap, UINT64 off, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES s,
                                                 const D3D12_CLEAR_VALUE* c, REFIID riid, void** out)
{
    Depth depth("CreatePlacedResource");
    const HRESULT hr = o_CreatePlacedResource(dev, heap, off, d, s, c, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_PLACED, heap, off, nullptr, s);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreatePlacedResource1(ID3D12Device8* dev, ID3D12Heap* heap, UINT64 off, const D3D12_RESOURCE_DESC1* d, D3D12_RESOURCE_STATES s,
                                                  const D3D12_CLEAR_VALUE* c, REFIID riid, void** out)
{
    Depth depth("CreatePlacedResource1");
    const HRESULT hr = o_CreatePlacedResource1(dev, heap, off, d, s, c, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_PLACED, heap, off, nullptr, s);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreateReservedResource(ID3D12Device* dev, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c,
                                                   REFIID riid, void** out)
{
    Depth depth("CreateReservedResource");
    const HRESULT hr = o_CreateReservedResource(dev, d, s, c, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_RESERVED, nullptr, 0, nullptr, s);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_CreateReservedResource1(ID3D12Device4* dev, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c,
                                                    ID3D12ProtectedResourceSession* ps, REFIID riid, void** out)
{
    Depth depth("CreateReservedResource1");
    const HRESULT hr = o_CreateReservedResource1(dev, d, s, c, ps, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) note_resource(dev, obj, NA_CREATE_RESERVED, nullptr, 0, nullptr, s);
    return hr;
}

HRESULT STDMETHODCALLTYPE D_CreateFence(ID3D12Device* dev, UINT64 initial, D3D12_FENCE_FLAGS flags, REFIID riid, void** out)
{
    Depth depth("CreateFence");
    const HRESULT hr = o_CreateFence(dev, initial, flags, riid, out);
    if (IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr) {
        const na_object_id dev_id = device_id(dev);
        na_ev_fence_created e;
        init_header(e, NA_EV_FENCE_CREATED, NA_EVF_FOUNDATIONAL);
        e.fence = register_object(obj, NA_OBJ_FENCE);
        e.device = dev_id;
        e.initial_value = initial;
        e.fence_flags = flags;
        remember_creation(obj, e);
        emit(e, NA_GROUP_QUEUE);
    }
    return hr;
}

// ------------------------------------------------------------------ queues
std::shared_ptr<QueueState> queue_state(ID3D12CommandQueue* q, na_object_id* id)
{
    // Serialize first-use registration so two callers cannot replace the queue
    // sentinel/state before either receives its retained token.
    static std::mutex registration;
    std::lock_guard<std::mutex> first_use(registration);
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto it = g_objs.find(canon(q));
        if (it != g_objs.end() && it->second.queue) {
            *id = it->second.id;
            return it->second.queue;
        }
    }
    // A queue created before installation: identity from now on, flagged.
    const na_object_id qid = register_object(q, NA_OBJ_QUEUE);
    if (g_queue_table && *reinterpret_cast<void***>(q) != g_queue_table) g_unhooked_queues.fetch_add(1); // Signal/Wait unobserved
    {
        ID3D12Device* qd = nullptr;
        if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&qd))) && qd) {
            if (g_device_table && *reinterpret_cast<void***>(qd) != g_device_table) g_unhooked_devices.fetch_add(1);
            qd->Release();
        }
    }
    na_ev_queue_created e;
    init_header(e, NA_EV_QUEUE_CREATED, NA_EVF_FOUNDATIONAL | NA_EVF_PREEXISTING);
    e.queue = qid;
    e.device = 0;
    const D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
    e.queue_type = d.Type;
    e.queue_flags = d.Flags;
    remember_creation(q, e);
    emit(e, NA_GROUP_QUEUE);
    std::shared_lock<RegistryLock> lock(g_m);
    auto it = g_objs.find(canon(q));
    *id = qid;
    return (it != g_objs.end() && it->second.queue) ? it->second.queue : nullptr;
}

// All queue operation kinds share the same entry/exit linearization.
void unlock_submission(const ExecuteToken& t)
{
    if (!t.submit_locked) return;
    if (auto qs = std::static_pointer_cast<QueueState>(t.queue_state)) {
        --t_submit_depth;
        qs->submit_m.unlock();
    }
}
bool end_occurrence(const ExecuteToken& t)
{
    auto qs = std::static_pointer_cast<QueueState>(t.queue_state);
    const bool overlap = !qs || qs->occurrences.End({t.ticket,t.overlap_gen,t.overlapped_at_entry});
    return overlap || t.nested_unlocked; // a nested occurrence bypassed serialization
}
void sync_event(uint32_t kind, const ExecuteToken& t, ID3D12Fence* f, UINT64 value, HRESULT hr)
{
    const bool ambiguous = end_occurrence(t);
    na_ev_queue_sync e;
    init_header(e, kind, ambiguous ? NA_EVF_ORDER_AMBIGUOUS : 0u);
    e.queue = t.queue_id;
    e.fence = lookup(f);
    e.value = value;
    e.queue_ticket = t.ticket;
    e.hresult = hr;
    // Failed calls still consume an occurrence, but establish no dependency.
    // H1 game-fence waits never imply a cross-queue ordering edge.
    e.provenance = kind == NA_EV_QUEUE_SIGNAL ? NA_FENCE_PROV_OBSERVED_QUEUE_SIGNAL : NA_FENCE_PROV_UNKNOWN;
    emit(e, NA_GROUP_QUEUE);
    unlock_submission(t);
}
HRESULT STDMETHODCALLTYPE D_Signal(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v)
{
    if (t_host_work) return o_Signal(q, f, v); // the host's own sample fence
    const auto token = ExecuteBegin(q);
    const HRESULT hr = o_Signal(q, f, v);
    sync_event(NA_EV_QUEUE_SIGNAL, token, f, v, hr);
    return hr;
}
HRESULT STDMETHODCALLTYPE D_Wait(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v)
{
    if (t_host_work) return o_Wait(q, f, v); // private completion, as for D_Signal
    const auto token = ExecuteBegin(q);
    const HRESULT hr = o_Wait(q, f, v);
    sync_event(NA_EV_QUEUE_WAIT, token, f, v, hr);
    return hr;
}

void STDMETHODCALLTYPE D_ExecuteCommandLists(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    const CostScope cost(kCostExec, !t_host_work);
    ReleaseParkedTwins();
    const ExecuteToken t = ExecuteBegin(q, n, lists);
    o_ExecuteCommandLists(q, n, lists);
    ExecuteEnd(t, q, n, lists);
}

// ---------------------------------------------------------------- snapshot
bool snapshot()
{
    // Snapshot runs after start/resync publishes the current session/epoch.
    // Query the coherent status; never emit an unscoped capability report.
    na_observe_status status{};
    status.size_bytes = sizeof(status);
    if (na_observe_query_status(&status) != NA_OK || status.size_bytes < sizeof(status) ||
        status.session == 0 || status.session == NA_UNKNOWN_U64) return false;
    // Capability report first: what this producer set observes.
    struct Report {
        na_ev_capability_report r;
        na_cap_entry entries[NA_GROUP_COUNT_V1];
    } rep;
    std::memset(&rep, 0, sizeof(rep));
    rep.r.hdr.size_bytes = sizeof(rep);
    rep.r.hdr.kind = NA_EV_CAPABILITY_REPORT;
    rep.r.hdr.flags = NA_EVF_FOUNDATIONAL;
    rep.r.hdr.producer_thread = GetCurrentThreadId();
    rep.r.session = status.session;
    rep.r.host_version_major = NA_OBSERVE_ABI_MAJOR;
    rep.r.host_version_minor = NA_OBSERVE_ABI_MINOR;
    rep.r.entry_count = NA_GROUP_COUNT_V1;
    rep.r.entries_offset = offsetof(Report, entries);
    rep.r.entry_stride = sizeof(na_cap_entry);
    // PARTIAL = observed with documented gaps (bundles, ExecuteIndirect,
    // GPU-written data, unhooked variants, pre-installation objects).
    const bool device_gaps = g_c.missing.load() > 0 || g_unhooked_devices.load() > 0;
    const bool lists = g_lists_hooked.load();
    const uint32_t creation = static_cast<uint32_t>(device_gaps ? NA_CAP_PARTIAL : NA_CAP_SUPPORTED);
    const uint32_t recorded = static_cast<uint32_t>(lists ? NA_CAP_PARTIAL : NA_CAP_UNSUPPORTED); // bundles/indirect/variants: never complete
    const uint32_t queue_cap = static_cast<uint32_t>(g_unhooked_queues.load() ? NA_CAP_PARTIAL : NA_CAP_SUPPORTED);
    const uint32_t support[NA_GROUP_COUNT_V1] = {
        NA_CAP_SUPPORTED /* session */, creation /* resource */, NA_CAP_PARTIAL /* descriptor: CPU record-time view */,
        recorded /* list reset/close */, queue_cap /* queue */, NA_CAP_UNSUPPORTED /* swapchain: not emitted yet */,
        creation /* pipeline */, recorded /* pass */, recorded /* resource use */, recorded /* CPU constants */,
        recorded /* snapshot: upload-heap CBVs, app-sync-unknown */};
    for (uint32_t g = 0; g < NA_GROUP_COUNT_V1; ++g) {
        rep.entries[g].group = g;
        rep.entries[g].support = support[g];
    }
    bool ok = na::observe_internal::Emit(&rep, NA_GROUP_SESSION);
    // Live inventory: creation events in id (= creation) order.
    std::vector<std::pair<na_object_id, std::vector<uint8_t>>> events;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        events.reserve(g_objs.size());
        for (const auto& kv : g_objs)
            if (!kv.second.created.empty()) events.emplace_back(kv.second.id, kv.second.created);
    }
    std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& ev : events) {
        auto* hdr = reinterpret_cast<na_event_header*>(ev.second.data());
        hdr->thread_seq = ++t_seq;
        hdr->producer_thread = GetCurrentThreadId();
        uint32_t group = NA_GROUP_SESSION;
        switch (hdr->kind) {
        case NA_EV_RESOURCE_CREATED:
        case NA_EV_RESOURCE_HEAP_CREATED: group = NA_GROUP_RESOURCE; break;
        case NA_EV_DESCRIPTOR_HEAP_CREATED: group = NA_GROUP_DESCRIPTOR; break;
        case NA_EV_LIST_CREATED: group = NA_GROUP_LIST; break;
        case NA_EV_QUEUE_CREATED:
        case NA_EV_FENCE_CREATED: group = NA_GROUP_QUEUE; break;
        default: break;
        }
        ok = na::observe_internal::Emit(ev.second.data(), group) && ok;
    }
    return ok;
}

// ======================================================================
// C8b / ABI 0.2: pipelines, root signatures, recorded list operations.
// ======================================================================
uint64_t fnv1a(const void* data, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

thread_local std::vector<ShaderDimension> g_next_dimensions;
thread_local std::vector<ShaderResource> g_next_shader_resources;
thread_local bool g_next_reflection_complete=true;
thread_local bool g_next_shader_readonly=true;
thread_local uint32_t g_next_shader_rejection=0;
thread_local bool g_next_pixel_position=false;
void bytecode(na_ev_pipeline_created& e, uint32_t stage, const D3D12_SHADER_BYTECODE& b)
{
    if (!b.pShaderBytecode || !b.BytecodeLength) return;
    e.stage_hash[stage] = fnv1a(b.pShaderBytecode, b.BytecodeLength);
    e.stage_bytes[stage] = static_cast<uint32_t>(b.BytecodeLength);
    if(g_operation_snapshots.load()&&!t_host_work){
        const uint32_t visibility[]={D3D12_SHADER_VISIBILITY_VERTEX,D3D12_SHADER_VISIBILITY_PIXEL,D3D12_SHADER_VISIBILITY_DOMAIN,D3D12_SHADER_VISIBILITY_HULL,D3D12_SHADER_VISIBILITY_GEOMETRY};
        bool pixel_position=false;
        const bool reflected=ReflectDimensions(b,g_next_dimensions,stage<5?visibility[stage]:D3D12_SHADER_VISIBILITY_ALL,&g_next_shader_resources,
            stage==NA_STAGE_PS?&pixel_position:nullptr);
        g_next_reflection_complete &= reflected;
        uint32_t rejection=0;
        g_next_shader_readonly &= ExecutableReadOnly(b,stage==NA_STAGE_PS?&pixel_position:nullptr,&rejection);
        g_next_shader_rejection|=rejection;
        if(stage==NA_STAGE_PS)g_next_pixel_position=pixel_position;
    }
}

void depth_blend(na_ev_pipeline_created& e, BOOL depth_enable, D3D12_DEPTH_WRITE_MASK mask, D3D12_COMPARISON_FUNC func)
{
    e.depth_enable = depth_enable ? 1u : 0u;
    e.depth_write = mask == D3D12_DEPTH_WRITE_MASK_ALL ? 1u : 0u;
    e.depth_func = static_cast<uint32_t>(func);
}

void blend_mask(na_ev_pipeline_created& e, const D3D12_BLEND_DESC& b)
{
    e.blend_enable_mask = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        const BOOL on = b.IndependentBlendEnable ? b.RenderTarget[i].BlendEnable : b.RenderTarget[0].BlendEnable;
        if (on) e.blend_enable_mask |= 1u << i;
    }
}

// RGB replay uses out=a+dst*b. Opaque, straight/premultiplied alpha-over,
// and pure colour multiplication fit it without saturating the grey witness.
// MIN/MAX/logic/additive-clipping and destination-alpha coupling instead keep
// the original full picture and use the draw-derived protection method.
thread_local bool g_next_hud_affine=false;
thread_local uint8_t g_next_blend_class=0;
// RT0 colour blend as the HUD un-blend replay sees it (BlendClass in producers.hpp): the result
// must be A + M * destination per channel with A, M independent of the destination, which
// rules out MIN/MAX, logic ops and any factor reading the destination's ALPHA (the replay
// targets carry alpha 1, the game's do not). A destination COLOUR factor on the source side is
// still linear in the destination. DestBlend ZERO with no destination factor: the draw replaces
// what is there, exactly like an opaque draw, although blending is switched on.
uint8_t blend_class(const D3D12_BLEND_DESC& blend)
{
    const auto& b=blend.RenderTarget[0];
    if(b.LogicOpEnable)return 4;
    if(!b.BlendEnable)return 1;
    if(b.BlendOp==D3D12_BLEND_OP_MIN||b.BlendOp==D3D12_BLEND_OP_MAX)return 4;
    const auto dest_alpha=[](D3D12_BLEND f){return f==D3D12_BLEND_DEST_ALPHA||f==D3D12_BLEND_INV_DEST_ALPHA||f==D3D12_BLEND_SRC_ALPHA_SAT;};
    const auto dest_colour=[](D3D12_BLEND f){return f==D3D12_BLEND_DEST_COLOR||f==D3D12_BLEND_INV_DEST_COLOR;};
    if(dest_alpha(b.SrcBlend)||dest_alpha(b.DestBlend)||dest_colour(b.DestBlend))return 4;
    if(b.DestBlend==D3D12_BLEND_ZERO&&!dest_colour(b.SrcBlend))return 3;
    return 2;
}
thread_local bool g_next_stream_output=false;
bool hud_affine(const D3D12_BLEND_DESC& blend)
{
    const auto& b=blend.RenderTarget[0];
    if(b.LogicOpEnable)return false;
    if(!b.BlendEnable)return true;
    if(b.BlendOp!=D3D12_BLEND_OP_ADD)return false;
    return ((b.SrcBlend==D3D12_BLEND_SRC_ALPHA||b.SrcBlend==D3D12_BLEND_ONE)&&b.DestBlend==D3D12_BLEND_INV_SRC_ALPHA)||
           (b.SrcBlend==D3D12_BLEND_ZERO&&(b.DestBlend==D3D12_BLEND_SRC_COLOR||b.DestBlend==D3D12_BLEND_INV_SRC_COLOR));
}

void pipeline_unknowns(na_ev_pipeline_created& e)
{
    g_next_hud_affine=false;
    g_next_blend_class=0;
    g_next_stream_output=false;
    for (auto& f : e.rtv_formats) f = 0;
    e.dsv_format = 0;
    e.sample_count = NA_UNKNOWN_U32;
    e.depth_enable = e.depth_write = e.depth_func = NA_UNKNOWN_U32;
    e.blend_enable_mask = NA_UNKNOWN_U32;
}

void emit_pipeline(ID3D12Device* dev, IUnknown* obj, na_ev_pipeline_created& e, ID3D12RootSignature* rs)
{
    e.device = device_id(dev);
    e.pipeline = register_object(obj, NA_OBJ_PIPELINE_HOST);
    e.root_signature = rs ? lookup(rs) : 0;
    remember_creation(obj, e);
    if(g_operation_snapshots.load()&&!t_host_work){
        std::unique_lock<RegistryLock> lock(g_m);
        const auto found=g_objs.find(canon(obj));if(found!=g_objs.end()){
            found->second.dimensions=g_next_dimensions;found->second.shader_resources=g_next_shader_resources;
            found->second.reflection_complete=g_next_reflection_complete;
            found->second.shader_rejection=g_next_shader_rejection|(g_next_stream_output?ShaderStreamOutput:0u);}
        if(found!=g_objs.end())found->second.shader_readonly=g_next_shader_readonly&&!g_next_stream_output&&
            std::none_of(g_next_shader_resources.begin(),g_next_shader_resources.end(),[](const auto& r){return r.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV;});
    }
    {std::unique_lock<RegistryLock> lock(g_m);const auto found=g_objs.find(canon(obj));if(found!=g_objs.end()){
        found->second.native_hud_affine=g_next_hud_affine;found->second.blend_class=g_next_blend_class;found->second.pixel_position=g_next_pixel_position;}}
    emit(e, NA_GROUP_PIPELINE);
}

NA_ORIG(CreateRootSignature, HRESULT, ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
NA_ORIG(CreateCommandSignature, HRESULT, ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
HRESULT STDMETHODCALLTYPE D_CreateCommandSignature(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* desc,
    ID3D12RootSignature* root, REFIID iid, void** out)
{
    Depth depth("CreateCommandSignature");
    const HRESULT hr=o_CreateCommandSignature(dev,desc,root,iid,out);
    if(SUCCEEDED(hr)&&out&&*out&&desc&&depth.outermost()&&!t_host_work) {
        auto* object=static_cast<IUnknown*>(*out);
        register_object(object,NA_OBJ_PIPELINE_HOST);
        uint8_t kind=0;
        if(desc->NumArgumentDescs==1&&desc->pArgumentDescs&&!root) {
            const auto type=desc->pArgumentDescs[0].Type;
            if(type==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW&&desc->ByteStride>=sizeof(D3D12_DRAW_ARGUMENTS))kind=1;
            if(type==D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED&&desc->ByteStride>=sizeof(D3D12_DRAW_INDEXED_ARGUMENTS))kind=2;
        }
        std::unique_lock<RegistryLock> lock(g_m);
        const auto found=g_objs.find(canon(object));if(found!=g_objs.end())found->second.indirect_draw_kind=kind;
    }
    return hr;
}
uint8_t indirect_draw_kind(ID3D12CommandSignature* signature)
{
    std::shared_lock<RegistryLock> lock(g_m);
    const auto found=g_objs.find(canon(signature));return found==g_objs.end()?0:found->second.indirect_draw_kind;
}
NA_ORIG(CreateGraphicsPipelineState, HRESULT, ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
NA_ORIG(CreateComputePipelineState, HRESULT, ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
NA_ORIG(CreatePipelineState, HRESULT, ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);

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
template <typename T>
const T& inner_of(const uint8_t* p) { return reinterpret_cast<const Sub<T>*>(p)->inner; }

size_t sub_size(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t)
{
    switch (t) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return sizeof(Sub<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return sizeof(Sub<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return sizeof(Sub<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return sizeof(Sub<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return sizeof(Sub<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return sizeof(Sub<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return sizeof(Sub<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return sizeof(Sub<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return sizeof(Sub<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return sizeof(Sub<D3D12_PRIMITIVE_TOPOLOGY_TYPE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return sizeof(Sub<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return sizeof(Sub<DXGI_FORMAT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return sizeof(Sub<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return sizeof(Sub<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return sizeof(Sub<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return sizeof(Sub<D3D12_PIPELINE_STATE_FLAGS>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return sizeof(Sub<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return sizeof(Sub<D3D12_VIEW_INSTANCING_DESC>);
    default: return 0; // newer subobject: stop here, the rest is reported unobserved
    }
}

// ---- Live sampler variants: creation copies and twin building.
// A creation copy owns everything its description pointed at (shader bytecode, shared
// between pipelines that use the same shader; input layouts; stream-output declarations;
// view-instancing locations), so the background worker can build more twins long after
// the game's call returned. The cached-PSO blob is never copied: it belongs to the game's
// variant. A device reference is held for as long as the entry exists.
constexpr GUID kReplayRootBlob = {0x12adf671, 0xa84c, 0x43e0, {0xa7, 0x39, 0x11, 0x80, 0x43, 0xbc, 0xf8, 0x3e}};

void remember_replay_root(ID3D12RootSignature* root, const void* blob, SIZE_T size)
{
    if (!root || !blob || !size || size > UINT_MAX) return;
    UINT known = 0; // the runtime gives equal signatures one object: what it was first made from still describes it
    if (SUCCEEDED(root->GetPrivateData(kReplayRootBlob, &known, nullptr)) && known) return;
    root->SetPrivateData(kReplayRootBlob, static_cast<UINT>(size), blob);
}

// Pipelines built ahead (observe/pipelines_ahead.hpp): the game's first root signature says its device is in
// use; every pipeline the game makes is told with the description the driver really got.
void ahead_device(ID3D12Device* dev, bool made_a_pipeline)
{
    if (!na::pipelines::Enabled()) return;
    na::pipelines::DeviceReady(dev, {
        [](ID3D12Device* d, const void* blob, SIZE_T size, ID3D12RootSignature** out) { return o_CreateRootSignature(d, 0, blob, size, IID_PPV_ARGS(out)); },
        [](ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, ID3D12PipelineState** out) { return o_CreateGraphicsPipelineState(d, desc, IID_PPV_ARGS(out)); },
        [](ID3D12Device* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, ID3D12PipelineState** out) { return o_CreateComputePipelineState(d, desc, IID_PPV_ARGS(out)); },
        [](ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, ID3D12PipelineState** out) -> HRESULT {
            Microsoft::WRL::ComPtr<ID3D12Device2> d2;
            if (!o_CreatePipelineState || FAILED(d->QueryInterface(IID_PPV_ARGS(&d2)))) return E_NOINTERFACE;
            return o_CreatePipelineState(d2.Get(), desc, IID_PPV_ARGS(out));
        }}, made_a_pipeline);
}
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
std::mutex g_code_m;
std::unordered_map<uint64_t, std::vector<std::weak_ptr<const std::vector<uint8_t>>>>& g_code =
    *new std::unordered_map<uint64_t, std::vector<std::weak_ptr<const std::vector<uint8_t>>>>();
D3D12_SHADER_BYTECODE own_code(VariantRecipe& r, const D3D12_SHADER_BYTECODE& b)
{
    if (!b.pShaderBytecode || !b.BytecodeLength) return {};
    const auto* bytes = static_cast<const uint8_t*>(b.pShaderBytecode);
    // DXBC/DXIL containers carry their content digest right after the magic; the size and
    // the first bytes key the cache, and a hit is compared in full before it is shared.
    const uint64_t k = fnv1a(bytes, b.BytecodeLength < 64 ? b.BytecodeLength : 64) ^ (static_cast<uint64_t>(b.BytecodeLength) * 0x9E3779B97F4A7C15ull);
    std::shared_ptr<const std::vector<uint8_t>> sp;
    {
        std::lock_guard<std::mutex> lk(g_code_m);
        auto& bucket = g_code[k];
        bucket.erase(std::remove_if(bucket.begin(), bucket.end(), [](const auto& w) { return w.expired(); }), bucket.end());
        for (const auto& w : bucket)
            if (auto hit = w.lock())
                if (hit->size() == b.BytecodeLength && std::memcmp(hit->data(), bytes, b.BytecodeLength) == 0) { sp = hit; break; }
        if (!sp) {
            sp = std::make_shared<const std::vector<uint8_t>>(bytes, bytes + b.BytecodeLength);
            bucket.push_back(sp);
        }
    }
    r.code.push_back(sp);
    return {sp->data(), sp->size()};
}
D3D12_INPUT_LAYOUT_DESC own_layout(VariantRecipe& r, const D3D12_INPUT_LAYOUT_DESC& d)
{
    if (!d.NumElements || !d.pInputElementDescs) return {nullptr, 0};
    r.elems.assign(d.pInputElementDescs, d.pInputElementDescs + d.NumElements);
    for (auto& e : r.elems)
        if (e.SemanticName) { r.names.emplace_back(e.SemanticName); e.SemanticName = r.names.back().c_str(); }
    return {r.elems.data(), d.NumElements};
}
D3D12_STREAM_OUTPUT_DESC own_so(VariantRecipe& r, const D3D12_STREAM_OUTPUT_DESC& d)
{
    D3D12_STREAM_OUTPUT_DESC o = d;
    if (d.NumEntries && d.pSODeclaration) {
        r.so.assign(d.pSODeclaration, d.pSODeclaration + d.NumEntries);
        for (auto& e : r.so)
            if (e.SemanticName) { r.names.emplace_back(e.SemanticName); e.SemanticName = r.names.back().c_str(); }
        o.pSODeclaration = r.so.data();
    } else { o.pSODeclaration = nullptr; o.NumEntries = 0; }
    if (d.NumStrides && d.pBufferStrides) { r.strides.assign(d.pBufferStrides, d.pBufferStrides + d.NumStrides); o.pBufferStrides = r.strides.data(); }
    else { o.pBufferStrides = nullptr; o.NumStrides = 0; }
    return o;
}
std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d)
{
    auto r = std::make_shared<VariantRecipe>();
    r->kind = VariantRecipe::Graphics;
    r->dev = dev;
    r->g = d;
    r->g.VS = own_code(*r, d.VS); r->g.PS = own_code(*r, d.PS); r->g.DS = own_code(*r, d.DS);
    r->g.HS = own_code(*r, d.HS); r->g.GS = own_code(*r, d.GS);
    r->g.StreamOutput = own_so(*r, d.StreamOutput);
    r->g.InputLayout = own_layout(*r, d.InputLayout);
    r->g.CachedPSO = {};
    r->g.pRootSignature = nullptr;
    return r;
}
std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d)
{
    auto r = std::make_shared<VariantRecipe>();
    r->kind = VariantRecipe::Compute;
    r->dev = dev;
    r->c = d;
    r->c.CS = own_code(*r, d.CS);
    r->c.CachedPSO = {};
    r->c.pRootSignature = nullptr;
    return r;
}
// A stream with a subobject this build does not know cannot be copied safely: no recipe
// (its twins at creation still work; a background build falls back for it).
std::shared_ptr<const VariantRecipe> recipe_of(ID3D12Device* dev, const D3D12_PIPELINE_STATE_STREAM_DESC& d)
{
    if (!d.pPipelineStateSubobjectStream || !d.SizeInBytes) return nullptr;
    auto r = std::make_shared<VariantRecipe>();
    r->kind = VariantRecipe::Stream;
    r->dev = dev;
    const auto* p = static_cast<const uint8_t*>(d.pPipelineStateSubobjectStream);
    r->stream.assign(p, p + d.SizeInBytes);
    uint8_t* q = r->stream.data();
    size_t at = 0;
    while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= d.SizeInBytes) {
        const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(q + at);
        const size_t n = sub_size(type);
        if (!n || at + n > d.SizeInBytes) return nullptr;
        uint8_t* s = q + at;
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: r->rs_offset = at; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: {
            auto& b = reinterpret_cast<Sub<D3D12_SHADER_BYTECODE>*>(s)->inner;
            b = own_code(*r, b);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
            auto& so = reinterpret_cast<Sub<D3D12_STREAM_OUTPUT_DESC>*>(s)->inner;
            so = own_so(*r, so);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
            auto& il = reinterpret_cast<Sub<D3D12_INPUT_LAYOUT_DESC>*>(s)->inner;
            il = own_layout(*r, il);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            reinterpret_cast<Sub<D3D12_CACHED_PIPELINE_STATE>*>(s)->inner = {};
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
            auto& vi = reinterpret_cast<Sub<D3D12_VIEW_INSTANCING_DESC>*>(s)->inner;
            if (vi.ViewInstanceCount && vi.pViewInstanceLocations) {
                r->vil.assign(vi.pViewInstanceLocations, vi.pViewInstanceLocations + vi.ViewInstanceCount);
                vi.pViewInstanceLocations = r->vil.data();
            } else vi.pViewInstanceLocations = nullptr;
            break;
        }
        default: break;
        }
        at += n;
    }
    if (r->rs_offset == SIZE_MAX) return nullptr; // no root-signature subobject: nothing to swap
    return r;
}
IUnknown* VariantRecipe::make(ID3D12RootSignature* trs) const
{
    const HostWorkScope host;
    ID3D12PipelineState* t = nullptr;
    switch (kind) {
    case Graphics: {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = g;
        d.pRootSignature = trs;
        return SUCCEEDED(o_CreateGraphicsPipelineState(dev.Get(), &d, IID_PPV_ARGS(&t))) ? t : nullptr;
    }
    case Compute: {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = c;
        d.pRootSignature = trs;
        return SUCCEEDED(o_CreateComputePipelineState(dev.Get(), &d, IID_PPV_ARGS(&t))) ? t : nullptr;
    }
    case Stream: {
        Microsoft::WRL::ComPtr<ID3D12Device2> d2;
        if (FAILED(dev.As(&d2))) return nullptr;
        std::vector<uint8_t> copy(stream);
        std::memcpy(copy.data() + rs_offset + offsetof(Sub<ID3D12RootSignature*>, inner), &trs, sizeof(trs));
        D3D12_PIPELINE_STATE_STREAM_DESC sd{copy.size(), copy.data()};
        return SUCCEEDED(o_CreatePipelineState(d2.Get(), &sd, IID_PPV_ARGS(&t))) ? t : nullptr;
    }
    default: return nullptr;
    }
}
// Root-signature twins for anisotropic index `af` at the mip levels in `levels` that `base`
// (the current set, may be null) has not prepared yet. Level 0 at index 0 is the game's own.
// Returns null when nothing new was prepared.
std::shared_ptr<Obj::Twins> build_rs_set(const VariantRecipe& r, int af, uint32_t levels, const Obj::Twins* base)
{
    ID3D12VersionedRootSignatureDeserializer* rd = nullptr;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* u = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(r.blob.data(), r.blob.size(), IID_PPV_ARGS(&rd))) || !rd ||
        !(u = rd->GetUnconvertedRootSignatureDesc()) ||
        (u->Version != D3D_ROOT_SIGNATURE_VERSION_1_0 && u->Version != D3D_ROOT_SIGNATURE_VERSION_1_1)) {
        if (rd) rd->Release();
        return nullptr;
    }
    const UINT ns = u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? u->Desc_1_0.NumStaticSamplers : u->Desc_1_1.NumStaticSamplers;
    const D3D12_STATIC_SAMPLER_DESC* src = u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? u->Desc_1_0.pStaticSamplers : u->Desc_1_1.pStaticSamplers;
    auto set = base ? std::make_shared<Obj::Twins>(*base) : std::make_shared<Obj::Twins>();
    bool added = false;
    for (int level = 0; level < kMipCount; ++level) {
        if (!(levels >> level & 1u) || set->built[level]) continue;
        set->built[level] = true;
        added = true;
        std::vector<D3D12_STATIC_SAMPLER_DESC> ss(src, src + ns);
        uint32_t aniso_changed=0;
        const uint32_t changed = (level == 0 && af == 0) ? 0u : variant_samplers(ss, level, af,&aniso_changed);
        if (!changed) { set->same[level] = true; continue; }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy = *u;
        if (u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) copy.Desc_1_0.pStaticSamplers = ss.data();
        else copy.Desc_1_1.pStaticSamplers = ss.data();
        ID3DBlob* b = nullptr;
        ID3DBlob* err = nullptr;
        ID3D12RootSignature* twin = nullptr;
        if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&copy, &b, &err)) && b) {
            const HostWorkScope host;
            if (FAILED(o_CreateRootSignature(r.dev.Get(), r.node_mask, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&twin)))) twin = nullptr;
        }
        if (twin && b) remember_replay_root(twin, b->GetBufferPointer(), b->GetBufferSize());
        if (b) b->Release();
        if (err) err->Release();
        if (!twin) { g_mip_twin_fail.fetch_add(1, std::memory_order_relaxed); continue; }
        // D3D12 returns the same object for identical bytes: a twin that is one of the game's
        // own root signatures is not kept (holding it could make two game root signatures own
        // each other). That level has no twin: recordings at it fall back to the game's objects.
        bool game_obj = false;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            game_obj = g_objs.find(canon(twin)) != g_objs.end();
        }
        if (game_obj) {
            twin->Release();
            g_mip_shared_skips.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        set->obj[level] = twin;
        g_mip_twin_rs.fetch_add(1, std::memory_order_relaxed);
        g_var_static_changed[level * 4 + af].fetch_add(changed, std::memory_order_relaxed);
        g_var_aniso_changed[level * 4 + af].fetch_add(aniso_changed, std::memory_order_relaxed);
    }
    rd->Release();
    return added ? set : nullptr;
}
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
// Levels to prepare at creation for anisotropic index `af`: the saved choice's levels
// (g_mip_level_mask at g_pre_af) plus the chosen and the in-use variants.
uint32_t creation_levels(int af)
{
    uint32_t m = 0;
    if (af == g_pre_af.load(std::memory_order_relaxed)) m |= g_mip_level_mask.load(std::memory_order_relaxed);
    for (const uint32_t v : {g_var_want.load(std::memory_order_relaxed), g_var_live.load(std::memory_order_relaxed)})
        if (var_af(v) == af) m |= 1u << var_level(v);
    if (af == 0) m &= ~1u; // the game's own
    return m;
}

HRESULT STDMETHODCALLTYPE D_CreateRootSignature(ID3D12Device* dev, UINT mask, const void* blob, SIZE_T size, REFIID riid, void** out)
{
    Depth depth("CreateRootSignature");
    if (!t_host_work && depth.outermost()) ahead_device(dev, false);
    // Static samplers. Live variants on (the default): the game's root signature is created
    // exactly as the game asked, and twins carry the mip bias / anisotropic filtering (see
    // the live sampler variants above). Off ([j2] mip_bias_live=0): it is re-serialised with
    // the chosen variant (versions 1.0 / 1.1; objects created from then on only).
    ID3DBlob* rebuilt = nullptr;
    bool decodable = false, has_surface = false;
    const bool live = g_mip_live_enabled.load(std::memory_order_relaxed);
    if (blob && size && !t_host_work && depth.outermost()) { // also when off: native biases are recorded
        ID3D12VersionedRootSignatureDeserializer* rd = nullptr;
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* u = nullptr;
        if (SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&rd))) && rd &&
            (u = rd->GetUnconvertedRootSignatureDesc()) != nullptr &&
            (u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 || u->Version == D3D_ROOT_SIGNATURE_VERSION_1_1)) {
            decodable = true;
            const UINT ns = u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? u->Desc_1_0.NumStaticSamplers : u->Desc_1_1.NumStaticSamplers;
            const D3D12_STATIC_SAMPLER_DESC* src = u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? u->Desc_1_0.pStaticSamplers : u->Desc_1_1.pStaticSamplers;
            for (UINT i = 0; i < ns; ++i) { note_sampler_desc(2, src[i]); na::af::Global().Observe(af_facts(src[i])); }
            for (UINT i = 0; i < ns; ++i) if (sampler_wants_aniso(src[i])) {
                has_surface=true;note_native(src[i].MipLODBias,D3D12_DECODE_IS_ANISOTROPIC_FILTER(src[i].Filter)?src[i].MaxAnisotropy:0,sampler_wants_bias(src[i]));
            }
            const uint32_t want = g_var_want.load(std::memory_order_relaxed);
            if (!live && has_surface && want && !g_comparison_recording.load(std::memory_order_relaxed)) {
                std::vector<D3D12_STATIC_SAMPLER_DESC> ss(src, src + ns);
                uint32_t biased_n = 0, aniso_n = 0;
                for (auto& x : ss) {
                    const bool bias=sampler_wants_bias(x),aniso=sampler_wants_aniso(x);
                    if(!bias&&!aniso)continue;
                    const float nb = bias?biased(x.MipLODBias, kMipLevels[var_level(want)]):x.MipLODBias;
                    if (nb != x.MipLODBias) { x.MipLODBias = nb; ++biased_n; }
                    if (aniso&&aniso_to(x, uint32_t(var_af(want)))) ++aniso_n;
                }
                if (biased_n || aniso_n) {
                    D3D12_VERSIONED_ROOT_SIGNATURE_DESC copy = *u;
                    if (u->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) copy.Desc_1_0.pStaticSamplers = ss.data();
                    else copy.Desc_1_1.pStaticSamplers = ss.data();
                    ID3DBlob* err = nullptr;
                    if (FAILED(D3D12SerializeVersionedRootSignature(&copy, &rebuilt, &err))) rebuilt = nullptr;
                    if (err) err->Release();
                    if (rebuilt) {
                        g_biased_static.fetch_add(biased_n, std::memory_order_relaxed);
                        g_aniso_static.fetch_add(aniso_n, std::memory_order_relaxed);
                    }
                }
            }
        }
        if (rd) rd->Release();
    }
    const HRESULT hr = rebuilt ? o_CreateRootSignature(dev, mask, rebuilt->GetBufferPointer(), rebuilt->GetBufferSize(), riid, out)
                               : o_CreateRootSignature(dev, mask, blob, size, riid, out);
    if (depth.outermost() && !t_host_work && SUCCEEDED(hr) && out && *out) {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(&root)))) {
            if (rebuilt) remember_replay_root(root.Get(), rebuilt->GetBufferPointer(), rebuilt->GetBufferSize());
            else remember_replay_root(root.Get(), blob, size);
        }
    }
    if (rebuilt) rebuilt->Release();
    std::shared_ptr<const VariantRecipe> recipe;
    std::shared_ptr<Obj::Twins> sets[4];
    if (live && decodable && has_surface && SUCCEEDED(hr) && out && *out) {
        ReleaseParkedTwins();
        auto r = std::make_shared<VariantRecipe>();
        r->kind = VariantRecipe::RootSignature;
        r->dev = dev;
        r->node_mask = mask;
        r->blob.assign(static_cast<const uint8_t*>(blob), static_cast<const uint8_t*>(blob) + size);
        for (int af = 0; af < 4; ++af)
            if (const uint32_t lv = creation_levels(af)) sets[af] = build_rs_set(*r, af, lv, nullptr);
        recipe = std::move(r);
    }
    IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr;
    if (!obj) return hr;
    constexpr uint32_t kMaxParams = 64, kMaxRanges = 256;
    struct Ev {
        na_ev_root_signature_created e;
        na_root_param p[kMaxParams];
        na_root_range r[kMaxRanges]; // packed right after the used params (offset field says where)
    };
    static thread_local Ev ev;
    std::memset(&ev, 0, sizeof(ev));
    na_root_param* params = ev.p;
    na_root_range ranges[kMaxRanges];
    uint32_t nranges = 0;
    ev.e.hdr.kind = NA_EV_ROOT_SIGNATURE_CREATED;
    ev.e.hdr.thread_seq = ++t_seq;
    ev.e.hdr.producer_thread = GetCurrentThreadId();
    ev.e.hdr.flags = NA_EVF_FOUNDATIONAL;
    ev.e.blob_hash = blob ? fnv1a(blob, size) : 0;
    ev.e.blob_bytes = size;
    ev.e.flags = NA_UNKNOWN_U32;
    ev.e.params_offset = offsetof(Ev, p);
    ev.e.param_stride = sizeof(na_root_param);
    ev.e.range_stride = sizeof(na_root_range);
    ID3D12VersionedRootSignatureDeserializer* des = nullptr;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
    if (blob && SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&des))) && des &&
        SUCCEEDED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd)) && vd) {
        const D3D12_ROOT_SIGNATURE_DESC1& rd = vd->Desc_1_1;
        ev.e.flags = rd.Flags;
        const uint32_t n = std::min<uint32_t>(rd.NumParameters, kMaxParams);
        if (n < rd.NumParameters) ev.e.hdr.flags |= NA_EVF_TRUNCATED;
        ev.e.param_count = n;
        for (uint32_t i = 0; i < n; ++i) {
            const D3D12_ROOT_PARAMETER1& rp = rd.pParameters[i];
            na_root_param& o = params[i];
            o.visibility = rp.ShaderVisibility;
            o.range_type = NA_UNKNOWN_U32;
            switch (rp.ParameterType) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                o.param_type = NA_ROOT_TABLE;
                o.count = rp.DescriptorTable.NumDescriptorRanges;
                o.first_range = nranges;
                uint32_t next = 0; // running table offset; NA_UNKNOWN_U32 after an unbounded range
                for (uint32_t k = 0; k < o.count; ++k) {
                    const D3D12_DESCRIPTOR_RANGE1& rr = rp.DescriptorTable.pDescriptorRanges[k];
                    if (k == 0) {
                        o.range_type = rr.RangeType;
                        o.range_descriptors = rr.NumDescriptors;
                        o.shader_register = rr.BaseShaderRegister;
                        o.register_space = rr.RegisterSpace;
                    }
                    const uint32_t off = rr.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? next
                                                                                                                       : rr.OffsetInDescriptorsFromTableStart;
                    next = (off == NA_UNKNOWN_U32 || rr.NumDescriptors == UINT_MAX) ? NA_UNKNOWN_U32 : off + rr.NumDescriptors;
                    if (nranges >= kMaxRanges) {
                        ev.e.hdr.flags |= NA_EVF_TRUNCATED;
                        continue;
                    }
                    ranges[nranges++] = na_root_range{static_cast<uint32_t>(rr.RangeType), rr.NumDescriptors, rr.BaseShaderRegister,
                                                      rr.RegisterSpace, off, static_cast<uint32_t>(rr.Flags)};
                }
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                o.param_type = NA_ROOT_CONSTANTS;
                o.shader_register = rp.Constants.ShaderRegister;
                o.register_space = rp.Constants.RegisterSpace;
                o.count = rp.Constants.Num32BitValues;
                break;
            default:
                o.param_type = rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? NA_ROOT_CBV
                             : rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? NA_ROOT_SRV : NA_ROOT_UAV;
                o.shader_register = rp.Descriptor.ShaderRegister;
                o.register_space = rp.Descriptor.RegisterSpace;
                break;
            }
        }
    } else {
        ev.e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED; // blob not decodable here
    }
    if (des) des->Release();
    // Ranges follow the used params directly.
    const uint32_t ranges_at = static_cast<uint32_t>(offsetof(Ev, p) + ev.e.param_count * sizeof(na_root_param));
    auto* raw = reinterpret_cast<uint8_t*>(&ev);
    std::memcpy(raw + ranges_at, ranges, nranges * sizeof(na_root_range));
    ev.e.range_count = nranges;
    ev.e.ranges_offset = ranges_at;
    ev.e.hdr.size_bytes = ranges_at + nranges * static_cast<uint32_t>(sizeof(na_root_range));
    ev.e.device = device_id(dev);
    ev.e.root_signature = register_object(obj, NA_OBJ_PIPELINE_HOST);
    {
        std::unique_lock<RegistryLock> lock(g_m);
        auto it = g_objs.find(canon(obj));
        if (it != g_objs.end()) {
            if (it->second.retirement_unobservable) ev.e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED;
            it->second.created.assign(raw, raw + ev.e.hdr.size_bytes);
            it->second.root_params.assign(params, params + ev.e.param_count);
            it->second.root_ranges.assign(ranges, ranges + nranges);
            for (int af = 0; af < 4; ++af) sets[af].swap(it->second.af_sets[af]); // previous sets released after g_m
            recipe.swap(it->second.recipe);
            it->second.variant_kind = it->second.recipe ? 1 : 0;
            // Structural hash of the layout (parameter and range records), not the object:
            // identical layouts created in another session hash the same.
            uint64_t layout_hash = 1469598103934665603ull;
            const auto mix = [&layout_hash](const void* data, size_t len) {
                for (size_t b = 0; b < len; ++b) layout_hash = (layout_hash ^ static_cast<const uint8_t*>(data)[b]) * 1099511628211ull;
            };
            mix(params, ev.e.param_count * sizeof(na_root_param));
            mix(ranges, nranges * sizeof(na_root_range));
            it->second.root_hash = layout_hash ? layout_hash : 1;
        }
    }
    na::observe_internal::Emit(&ev, NA_GROUP_PIPELINE);
    return hr;
}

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

// Block shading on thin surfaces (core/dxbc_centroid.hpp), one rule with the DX11 route (native11/provider.cpp):
// the game's pipeline is made with its pixel shader's interpolated inputs declared centroid, so a block whose
// centre is off the surface is shaded on the surface. MSAA and forced multisampling keep the
// original interpolation and its gradients. New-style (DXIL) shaders too (core/dxil_centroid.hpp); one that
// cannot be rewritten in place is counted (new_style_left) and left as it is.
std::atomic<uint64_t> g_ps_on_surface{0}, g_ps_on_surface_same{0}, g_ps_on_surface_refused{0}, g_ps_on_surface_new_style{0},
    g_ps_on_surface_partly{0}; // rewritten with some new-style inputs left as they were
bool on_surface_shader(const D3D12_SHADER_BYTECODE& ps, std::vector<uint8_t>& out)
{
    if (!ps.pShaderBytecode || !ps.BytecodeLength || t_host_work ||
        !na::dxbc::g_shade_on_surface.load(std::memory_order_relaxed)) return false;
    switch (na::dxbc::CentroidInputs(ps.pShaderBytecode, ps.BytecodeLength, &out)) {
    case na::dxbc::Centroid::Changed: return true;
    case na::dxbc::Centroid::ChangedPartly: g_ps_on_surface_partly.fetch_add(1, std::memory_order_relaxed); return true;
    case na::dxbc::Centroid::Unchanged: g_ps_on_surface_same.fetch_add(1, std::memory_order_relaxed); break;
    case na::dxbc::Centroid::NewStyle: g_ps_on_surface_new_style.fetch_add(1, std::memory_order_relaxed); break;
    default: break;
    }
    return false;
}

void replay_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, const na_ev_pipeline_created& e); // Draw replay (below)
HRESULT STDMETHODCALLTYPE D_CreateGraphicsPipelineState(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID riid, void** out)
{
    const CostScope cost(kCostPso, !t_host_work);
    Depth depth("CreateGraphicsPipelineState");
    HRESULT hr = S_OK;
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* const game = d;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC on_surface{};
    std::vector<uint8_t> on_surface_ps;
    if (d && depth.outermost() && d->SampleDesc.Count == 1 && d->RasterizerState.ForcedSampleCount <= 1 &&
        on_surface_shader(d->PS, on_surface_ps)) {
        on_surface = *d;
        on_surface.PS = {on_surface_ps.data(), on_surface_ps.size()};
        d = &on_surface;
    }
    const int64_t began = na::pipelines::Now();
    {
        const CostScope driver(kCostPsoDriver, !t_host_work);
        hr = o_CreateGraphicsPipelineState(dev, d, riid, out);
        if (d != game) {
            // A pipeline the game saved before the shader was rewritten no longer fits it: made anew, once.
            if (FAILED(hr) && on_surface.CachedPSO.pCachedBlob) {
                on_surface.CachedPSO = {};
                hr = o_CreateGraphicsPipelineState(dev, d, riid, out);
            }
            if (FAILED(hr)) {
                g_ps_on_surface_refused.fetch_add(1, std::memory_order_relaxed);
                d = game; // the game's own program, untouched
                hr = o_CreateGraphicsPipelineState(dev, d, riid, out);
            } else g_ps_on_surface.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const CostScope reflect(kCostPsoReflect, !t_host_work); // everything of ours after the driver returned
    IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr;
    if (!obj || !d) return hr;
    ahead_asked(dev, d->pRootSignature, *d, began);
    g_next_dimensions.clear();g_next_shader_resources.clear();g_next_reflection_complete=true;g_next_shader_readonly=true;g_next_shader_rejection=0;g_next_pixel_position=false;
    na_ev_pipeline_created e;
    init_header(e, NA_EV_PIPELINE_CREATED, NA_EVF_FOUNDATIONAL);
    e.pipeline_kind = NA_PIPELINE_GRAPHICS;
    bytecode(e, NA_STAGE_VS, d->VS);
    bytecode(e, NA_STAGE_PS, game->PS); // named by the game's own program, so what is remembered about it still fits
    bytecode(e, NA_STAGE_DS, d->DS);
    bytecode(e, NA_STAGE_HS, d->HS);
    bytecode(e, NA_STAGE_GS, d->GS);
    e.rt_count = d->NumRenderTargets;
    for (uint32_t i = 0; i < 8; ++i) e.rtv_formats[i] = d->RTVFormats[i];
    e.dsv_format = d->DSVFormat;
    e.sample_count = d->SampleDesc.Count;
    depth_blend(e, d->DepthStencilState.DepthEnable, d->DepthStencilState.DepthWriteMask, d->DepthStencilState.DepthFunc);
    blend_mask(e, d->BlendState);
    g_next_hud_affine=hud_affine(d->BlendState);
    g_next_blend_class=blend_class(d->BlendState);
    g_next_stream_output=d->StreamOutput.NumEntries!=0;
    emit_pipeline(dev, obj, e, d->pRootSignature);
    replay_note_pipeline(dev, obj, *d, e);
    make_pso_twins(obj, d->pRootSignature, [&](int, ID3D12RootSignature* trs) -> IUnknown* {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC c = *d;
        c.pRootSignature = trs;
        c.CachedPSO = {}; // the cache belongs to the game's variant
        ID3D12PipelineState* t = nullptr;
        return SUCCEEDED(o_CreateGraphicsPipelineState(dev, &c, IID_PPV_ARGS(&t))) ? t : nullptr;
    }, [&] { return recipe_of(dev, *d); });
    return hr;
}

HRESULT STDMETHODCALLTYPE D_CreateComputePipelineState(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid, void** out)
{
    const CostScope cost(kCostPso, !t_host_work);
    Depth depth("CreateComputePipelineState");
    HRESULT hr = S_OK;
    const int64_t began = na::pipelines::Now();
    { const CostScope driver(kCostPsoDriver, !t_host_work); hr = o_CreateComputePipelineState(dev, d, riid, out); }
    const CostScope reflect(kCostPsoReflect, !t_host_work); // everything of ours after the driver returned
    IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr;
    if (!obj || !d) return hr;
    ahead_asked(dev, d->pRootSignature, *d, began);
    g_next_dimensions.clear();g_next_shader_resources.clear();g_next_reflection_complete=true;g_next_shader_readonly=true;g_next_shader_rejection=0;g_next_pixel_position=false;
    na_ev_pipeline_created e;
    init_header(e, NA_EV_PIPELINE_CREATED, NA_EVF_FOUNDATIONAL);
    e.pipeline_kind = NA_PIPELINE_COMPUTE;
    pipeline_unknowns(e);
    e.sample_count = 0;
    e.depth_enable = e.depth_write = 0;
    e.blend_enable_mask = 0;
    bytecode(e, NA_STAGE_CS, d->CS);
    emit_pipeline(dev, obj, e, d->pRootSignature);
    make_pso_twins(obj, d->pRootSignature, [&](int, ID3D12RootSignature* trs) -> IUnknown* {
        D3D12_COMPUTE_PIPELINE_STATE_DESC c = *d;
        c.pRootSignature = trs;
        c.CachedPSO = {};
        ID3D12PipelineState* t = nullptr;
        return SUCCEEDED(o_CreateComputePipelineState(dev, &c, IID_PPV_ARGS(&t))) ? t : nullptr;
    }, [&] { return recipe_of(dev, *d); });
    return hr;
}


HRESULT STDMETHODCALLTYPE D_CreatePipelineState(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID riid, void** out)
{
    const CostScope cost(kCostPso, !t_host_work);
    Depth depth("CreatePipelineState");
    HRESULT hr = S_OK;
    // Block shading on thin surfaces (on_surface_shader): the stream is copied with its pixel shader rewritten.
    const D3D12_PIPELINE_STATE_STREAM_DESC* const game = d;
    D3D12_PIPELINE_STATE_STREAM_DESC on_surface{};
    std::vector<uint8_t> on_surface_ps, on_surface_stream;
    size_t on_surface_cached = SIZE_MAX;
    if (d && d->pPipelineStateSubobjectStream && depth.outermost()) {
        const auto* bytes = static_cast<const uint8_t*>(d->pPipelineStateSubobjectStream);
        size_t ps_at = SIZE_MAX;
        bool single_sample = true; // the default when SAMPLE_DESC is absent
        for (size_t at = 0; at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= d->SizeInBytes;) {
            const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(bytes + at);
            const size_t n = sub_size(type);
            if (!n || at + n > d->SizeInBytes) { ps_at = SIZE_MAX; break; } // a stream this reader cannot follow is left alone
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) ps_at = at;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC && inner_of<DXGI_SAMPLE_DESC>(bytes + at).Count != 1)
                single_sample = false;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER && inner_of<D3D12_RASTERIZER_DESC>(bytes + at).ForcedSampleCount > 1)
                single_sample = false;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) on_surface_cached = at;
            at += n;
        }
        if (single_sample && ps_at != SIZE_MAX && on_surface_shader(inner_of<D3D12_SHADER_BYTECODE>(bytes + ps_at), on_surface_ps)) {
            on_surface_stream.assign(bytes, bytes + d->SizeInBytes);
            const D3D12_SHADER_BYTECODE ps{on_surface_ps.data(), on_surface_ps.size()};
            std::memcpy(on_surface_stream.data() + ps_at + offsetof(Sub<D3D12_SHADER_BYTECODE>, inner), &ps, sizeof ps);
            on_surface = {d->SizeInBytes, on_surface_stream.data()};
            d = &on_surface;
        }
    }
    const int64_t began = na::pipelines::Now();
    {
        const CostScope driver(kCostPsoDriver, !t_host_work);
        hr = o_CreatePipelineState(dev, d, riid, out);
        if (d != game) {
            if (FAILED(hr) && on_surface_cached != SIZE_MAX) { // a pipeline saved before the rewrite: made anew, once
                std::memset(on_surface_stream.data() + on_surface_cached + offsetof(Sub<D3D12_CACHED_PIPELINE_STATE>, inner), 0, sizeof(D3D12_CACHED_PIPELINE_STATE));
                hr = o_CreatePipelineState(dev, d, riid, out);
            }
            if (FAILED(hr)) {
                g_ps_on_surface_refused.fetch_add(1, std::memory_order_relaxed);
                d = game; // the game's own program, untouched
                hr = o_CreatePipelineState(dev, d, riid, out);
            } else g_ps_on_surface.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const CostScope reflect(kCostPsoReflect, !t_host_work); // everything of ours after the driver returned
    IUnknown* obj = depth.outermost() ? out_object(hr, out) : nullptr;
    if (!obj || !d || !d->pPipelineStateSubobjectStream) return hr;
    g_next_dimensions.clear();g_next_shader_resources.clear();g_next_reflection_complete=true;g_next_shader_readonly=true;g_next_shader_rejection=0;g_next_pixel_position=false;
    na_ev_pipeline_created e;
    init_header(e, NA_EV_PIPELINE_CREATED, NA_EVF_FOUNDATIONAL);
    e.pipeline_kind = NA_PIPELINE_STREAM;
    pipeline_unknowns(e);
    e.sample_count = 1;
    ID3D12RootSignature* rs = nullptr;
    const auto* p = static_cast<const uint8_t*>(d->pPipelineStateSubobjectStream);
    size_t at = 0;
    size_t rs_offset = SIZE_MAX, cached_offset = SIZE_MAX; // live mip bias: subobjects patched in the twins
    bool saw_depth = false;
    // Draw replay: the stream's graphics state as a description (its defaults where a subobject is absent),
    // so a stream-created pipeline gets a replay recipe like a described one.
    D3D12_GRAPHICS_PIPELINE_STATE_DESC replay_desc{};
    replay_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    replay_desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    replay_desc.RasterizerState.DepthClipEnable = TRUE;
    replay_desc.SampleMask = UINT_MAX;
    replay_desc.SampleDesc.Count = 1;
    bool replay_unusable = false;
    while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= d->SizeInBytes) {
        const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(p + at);
        const size_t n = sub_size(type);
        if (!n || at + n > d->SizeInBytes) {
            e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED;
            break;
        }
        const uint8_t* s = p + at;
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: rs = inner_of<ID3D12RootSignature*>(s); rs_offset = at; replay_desc.pRootSignature = rs; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: replay_desc.InputLayout = inner_of<D3D12_INPUT_LAYOUT_DESC>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: replay_desc.IBStripCutValue = inner_of<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: replay_desc.PrimitiveTopologyType = inner_of<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: replay_desc.RasterizerState = inner_of<D3D12_RASTERIZER_DESC>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: replay_desc.NodeMask = inner_of<UINT>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: replay_unusable = true; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: cached_offset = at; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: bytecode(e, NA_STAGE_VS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.VS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: // named by the game's own program, so what is remembered about it still fits
            bytecode(e, NA_STAGE_PS, inner_of<D3D12_SHADER_BYTECODE>(static_cast<const uint8_t*>(game->pPipelineStateSubobjectStream) + at)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: bytecode(e, NA_STAGE_DS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.DS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: bytecode(e, NA_STAGE_HS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.HS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: bytecode(e, NA_STAGE_GS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.GS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: bytecode(e, NA_STAGE_CS, inner_of<D3D12_SHADER_BYTECODE>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: bytecode(e, NA_STAGE_AS, inner_of<D3D12_SHADER_BYTECODE>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: bytecode(e, NA_STAGE_MS, inner_of<D3D12_SHADER_BYTECODE>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: blend_mask(e, inner_of<D3D12_BLEND_DESC>(s)); g_next_hud_affine=hud_affine(inner_of<D3D12_BLEND_DESC>(s)); g_next_blend_class=blend_class(inner_of<D3D12_BLEND_DESC>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: g_next_stream_output=inner_of<D3D12_STREAM_OUTPUT_DESC>(s).NumEntries!=0;replay_desc.StreamOutput=inner_of<D3D12_STREAM_OUTPUT_DESC>(s);break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: {
            const auto& ds = inner_of<D3D12_DEPTH_STENCIL_DESC>(s);
            depth_blend(e, ds.DepthEnable, ds.DepthWriteMask, ds.DepthFunc);
            saw_depth = true;
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
            const auto& ds = inner_of<D3D12_DEPTH_STENCIL_DESC1>(s);
            depth_blend(e, ds.DepthEnable, ds.DepthWriteMask, ds.DepthFunc);
            saw_depth = true;
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
            const auto& f = inner_of<D3D12_RT_FORMAT_ARRAY>(s);
            e.rt_count = f.NumRenderTargets;
            for (uint32_t i = 0; i < 8; ++i) e.rtv_formats[i] = f.RTFormats[i];
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: e.dsv_format = inner_of<DXGI_FORMAT>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: e.sample_count = inner_of<DXGI_SAMPLE_DESC>(s).Count; break;
        default: break;
        }
        at += n;
    }
    ahead_asked(dev, rs, *d, began);
    // A stream without a depth-stencil subobject uses the defaults (depth on, write all, LESS).
    if (!saw_depth && e.stage_hash[NA_STAGE_CS] == 0) depth_blend(e, TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS);
    if (e.blend_enable_mask == NA_UNKNOWN_U32 && e.stage_hash[NA_STAGE_CS] == 0) e.blend_enable_mask = 0; // default: no blending
    emit_pipeline(dev, obj, e, rs);
    // Draw replay: a stream-created graphics pipeline gets a recipe too (before 2026-11-27 only described ones did).
    if (!replay_unusable && e.stage_hash[NA_STAGE_CS] == 0 && e.stage_hash[NA_STAGE_MS] == 0 && e.stage_hash[NA_STAGE_AS] == 0)
        replay_note_pipeline(dev, obj, replay_desc, e);
    if (rs_offset != SIZE_MAX)
        make_pso_twins(obj, rs, [&](int, ID3D12RootSignature* trs) -> IUnknown* {
            // Copy the stream, point its root-signature subobject at the twin, drop any cache.
            std::vector<uint8_t> copy(p, p + d->SizeInBytes);
            std::memcpy(copy.data() + rs_offset + offsetof(Sub<ID3D12RootSignature*>, inner), &trs, sizeof(trs));
            if (cached_offset != SIZE_MAX) std::memset(copy.data() + cached_offset + offsetof(Sub<D3D12_CACHED_PIPELINE_STATE>, inner), 0, sizeof(D3D12_CACHED_PIPELINE_STATE));
            D3D12_PIPELINE_STATE_STREAM_DESC c{d->SizeInBytes, copy.data()};
            ID3D12PipelineState* t = nullptr;
            return SUCCEEDED(o_CreatePipelineState(dev, &c, IID_PPV_ARGS(&t))) ? t : nullptr;
        }, [&] { return recipe_of(dev, *d); });
    else make_pso_twins(obj, nullptr, [](int, ID3D12RootSignature*) -> IUnknown* { return nullptr; },
                        [] { return std::shared_ptr<const VariantRecipe>(); });
    return hr;
}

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
thread_local ListCacheEntry t_list_cache[kListCache];
thread_local uint64_t t_list_cache_gen = 0;
thread_local uint32_t t_list_cache_next = 0;
ListState* find_list_state_locked(const void* l, na_object_id* id)
{
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire);
    if (gen != t_list_cache_gen) { for (auto& e : t_list_cache) e = {}; t_list_cache_gen = gen; }
    if (l) for (const auto& e : t_list_cache) if (e.key == l) { *id = e.id; return e.ls; }
    auto it = g_objs.find(canon(l));
    if (it == g_objs.end() || !it->second.list) return nullptr;
    *id = it->second.id;
    if (l) t_list_cache[t_list_cache_next++ % kListCache] = {l, it->second.list.get(), it->second.id};
    return it->second.list.get();
}
// referee/dx12-draw-runs: this thread, as the owner of the calls written down in a recording.
thread_local char t_run_self = 0;
void file_run_locked(ListState& ls, na_object_id id); // under the shared g_m, not under bind_m
void end_run_locked(ListState& ls, na_object_id id)
{
    if (ls.run.n) file_run_locked(ls, id);
    ls.run.same_draw = false;
}
// Every reader and writer of a recording comes through here, so none can miss a call still written down. Another
// thread than the recording one leaves them alone: it reads a list that is closed (nothing is left) or one that is
// being recorded this moment, whose latest calls it could never count on.
ListState* list_state_locked(const void* l, na_object_id* id)
{
    ListState* const ls = find_list_state_locked(l, id);
    if (ls && ls->run.owner.load(std::memory_order_relaxed) == &t_run_self) end_run_locked(*ls, *id);
    return ls;
}
// For the calls that record: a game may hand an open list to another thread, which then files what the first one left.
ListState* recording_state_locked(const void* l, na_object_id* id)
{
    ListState* const ls = find_list_state_locked(l, id);
    if (ls) end_run_locked(*ls, *id);
    return ls;
}
// The bound pipeline's entry (nullptr if unknown), cached per recording like root_sig_obj_locked.
const Obj* pso_obj_locked(ListState& ls)
{
    if (!ls.pso) return nullptr;
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire);
    if (ls.pso_key == ls.pso && ls.pso_gen == gen) return static_cast<const Obj*>(ls.pso_obj);
    const auto it = g_objs.find(canon(ls.pso));
    const Obj* o = it != g_objs.end() ? &it->second : nullptr;
    if (o) { ls.pso_key = ls.pso; ls.pso_obj = o; ls.pso_gen = gen; }
    return o;
}
const na_ev_pipeline_created* pso_created_locked(ListState& ls)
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
// A clear of the live scene depth, kept with the recording it was recorded in.
void de_clear(const void* l, uint64_t resource, float value)
{
    uint64_t sel_depth = 0, sel_color = 0;
    GetLiveSelection(&sel_depth, &sel_color);
    if (!resource || resource != sel_depth) return;
    with_list_state(l, [&](ListState& ls) {
        std::lock_guard<std::mutex> bl(ls.bind_m);
        ls.de.clear(sel_depth, value);
    });
}

constexpr size_t kMaxListUses = 4096;
void add_use_locked(ListState& ls, na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64 || (!ls.uses.empty() && ls.uses.back() == id)) return;
    if (!ls.uses_sorted && ls.uses.size() >= kMaxListUses) {
        std::sort(ls.uses.begin(), ls.uses.end());
        ls.uses.erase(std::unique(ls.uses.begin(), ls.uses.end()), ls.uses.end());
        ls.uses_sorted = true;
    }
    if (ls.uses_sorted) {
        // Previously a saturated list sorted all 4096 IDs on EVERY later use,
        // even duplicates. Keep its compacted set sorted for the rest of this
        // recording. The small-list append path remains unchanged.
        const auto at = std::lower_bound(ls.uses.begin(), ls.uses.end(), id);
        if (at != ls.uses.end() && *at == id) return;
        if (ls.uses.size() == kMaxListUses) { ls.uses_complete = false; return; }
        ls.uses.insert(at, id);
        return;
    }
    ls.uses.push_back(id);
}
void note_uses(const void* l, std::initializer_list<na_object_id> ids)
{
    with_list_state(l, [&](ListState& ls) {
        std::lock_guard<std::mutex> bl(ls.bind_m);
        for (na_object_id id : ids) add_use_locked(ls, id);
    });
}

constexpr uint32_t kRootCbvBytes = 512; // a root CBV has no size: capture this much (bounded by the buffer)

// A list first met through a recorded op (created before installation).
void preexisting_list(ID3D12GraphicsCommandList* l)
{
    bool created = false;
    const na_object_id id = ensure_registered(l, NA_OBJ_LIST, &created);
    if (!created) return; // another thread met it first and reports it
    na_ev_list_created e;
    init_header(e, NA_EV_LIST_CREATED, NA_EVF_FOUNDATIONAL | NA_EVF_PREEXISTING);
    e.list = id;
    e.device = 0;
    e.initial_allocator = 0;
    e.list_type = l->GetType();
    e.is_bundle = e.list_type == D3D12_COMMAND_LIST_TYPE_BUNDLE ? 1u : 0u;
    e.initially_open = NA_UNKNOWN_U32;
    remember_creation(l, e);
    emit(e, NA_GROUP_LIST);
}

bool begin_op(ID3D12GraphicsCommandList* l, Rec* r, bool work = true)
{
    if (t_host_work || !na::observe_internal::Started() || !l) return false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        {
            std::shared_lock<RegistryLock> lock(g_m);
            na_object_id id = 0;
            if (ListState* ls = recording_state_locked(l, &id)) {
                r->list = id;
                r->gen = ls->generation_known.load() ? ls->generation.load() : NA_UNKNOWN_U64;
                r->op_index = ls->op_index.fetch_add(1) + 1;
                if (work) ls->NoteWork();
                if (!ls->recording_observed.load() || !ls->coverage_complete.load() || r->gen == NA_UNKNOWN_U64)
                    r->flags |= NA_EVF_METHOD_UNOBSERVED;
                return true;
            }
        }
        preexisting_list(l);
    }
    return false;
}

template<class Fn>
bool recorded_locked(ID3D12GraphicsCommandList* l,Rec& r,Fn&& fn){
    if(t_host_work||!na::observe_internal::Started()||!l)return false;
    for(int attempt=0;attempt<2;++attempt){
        {std::shared_lock<RegistryLock> lock(g_m);na_object_id id=0;
            if(auto* ls=recording_state_locked(l,&id)){
                r.list=id;r.gen=ls->generation_known.load()?ls->generation.load():NA_UNKNOWN_U64;r.op_index=ls->op_index.fetch_add(1)+1;
                ls->NoteWork();
                if(!ls->recording_observed.load()||!ls->coverage_complete.load()||r.gen==NA_UNKNOWN_U64)r.flags|=NA_EVF_METHOD_UNOBSERVED;
                std::lock_guard<std::mutex> bind(ls->bind_m);fn(*ls);return true;
            }
        }
        preexisting_list(l);
    }
    return false;
}

void emit_op(const Rec& r, uint32_t op, std::initializer_list<uint64_t> a, const void* payload = nullptr, uint32_t bytes = 0,
             uint32_t stride = 0, uint32_t extra_flags = 0, uint32_t group = NA_GROUP_PASS)
{
    if (na::observe_internal::OpSkipped(op)) return; // nobody reads it: not numbered, as a skipped kind
    const CostScope cost(kCostEmit);
    constexpr uint32_t kMaxPayload = 64 * sizeof(na_barrier);
    struct Ev {
        na_ev_list_op e;
        uint8_t payload[kMaxPayload];
    } ev;
    std::memset(&ev.e, 0, sizeof(ev.e));
    uint32_t flags = r.flags | extra_flags;
    if (bytes > kMaxPayload) {
        bytes = stride ? (kMaxPayload / stride) * stride : kMaxPayload;
        flags |= NA_EVF_TRUNCATED;
    }
    const uint32_t padded = (bytes + 7u) & ~7u;
    ev.e.hdr.size_bytes = static_cast<uint32_t>(sizeof(na_ev_list_op) + padded);
    ev.e.hdr.kind = NA_EV_LIST_OP;
    ev.e.hdr.thread_seq = ++t_seq;
    ev.e.hdr.producer_thread = GetCurrentThreadId();
    ev.e.hdr.flags = flags;
    ev.e.list = r.list;
    ev.e.recording_generation = r.gen;
    ev.e.op_index = r.op_index;
    ev.e.op = op;
    if (bytes) {
        ev.e.payload_offset = sizeof(na_ev_list_op);
        ev.e.payload_bytes = bytes;
        ev.e.payload_stride = stride;
        std::memcpy(ev.payload, payload, bytes);
        if (padded > bytes) std::memset(ev.payload + bytes, 0, padded - bytes);
    }
    uint32_t i = 0;
    for (uint64_t v : a) if (i < 6) ev.e.a[i++] = v;
    na::observe_internal::Emit(&ev, group);
}

na_object_id id_or_unknown(const void* obj)
{
    if (!obj) return 0;
    const na_object_id id = lookup(obj);
    return id ? id : NA_UNKNOWN_U64;
}

DescHeap* heap_for_gpu_locked(uint64_t ptr, uint32_t* slot)
{
    // Fast path: the shader-visible heap with the greatest start at or below ptr.
    auto it = std::upper_bound(g_heap_gpu_index.begin(), g_heap_gpu_index.end(), ptr,
                               [](uint64_t v, const std::pair<uint64_t, DescHeap*>& e) { return v < e.first; });
    if (it != g_heap_gpu_index.begin()) {
        DescHeap* h = std::prev(it)->second;
        if (h->increment && ptr >= h->gpu_start) {
            const uint64_t off = ptr - h->gpu_start;
            if (off % h->increment == 0 && off / h->increment < h->count) {
                *slot = static_cast<uint32_t>(off / h->increment);
                return h;
            }
        }
    }
    // Overlapping or unindexed heaps (not expected): the original full walk.
    for (auto& h : g_heaps) {
        if (!h->gpu_start || !h->increment || ptr < h->gpu_start) continue;
        const uint64_t off = ptr - h->gpu_start;
        if (off % h->increment) continue;
        const uint64_t s = off / h->increment;
        if (s < h->count) {
            *slot = static_cast<uint32_t>(s);
            return h.get();
        }
    }
    return nullptr;
}

// g_m and the list's bind_m are held. Registry changes invalidate the raw
// pointers BEFORE they may be inspected; game-owned heaps retain their native
// lifetime rules. A table lookup examines at most the two currently bound heaps.
void bound_heaps_locked(ListState& ls){
    if(ls.heap_metadata_revision==g_heap_registry_revision)return;
    ls.heap_metadata[0]=ls.heap_metadata[1]=nullptr;
    for(uint32_t i=0;i<ls.nheaps;++i){const auto* key=canon(ls.heaps[i]);
        for(const auto& h:g_heaps)if(h->key==ls.heaps[i]||h->key==key){ls.heap_metadata[i]=h.get();break;}}
    ls.heap_metadata_revision=g_heap_registry_revision;
}
DescHeap* bound_heap_for_gpu_locked(ListState& ls,uint64_t ptr,uint32_t* slot){
    bound_heaps_locked(ls);
    for(uint32_t i=0;i<ls.nheaps;++i){auto* h=ls.heap_metadata[i];if(!h||!h->gpu_start||!h->increment||ptr<h->gpu_start)continue;
        const auto offset=ptr-h->gpu_start;if(offset%h->increment||offset/h->increment>=h->count)continue;
        *slot=static_cast<uint32_t>(offset/h->increment);return h;}
    return nullptr;
}

na_view_ref view_ref_locked(DescHeap* h, uint32_t slot)
{
    na_view_ref v{};
    if (!h) {
        v.resource = NA_UNKNOWN_U64;
        v.descriptor_kind = NA_UNKNOWN_U32;
        v.format = v.first_subresource = NA_UNKNOWN_U32;
        return v;
    }
    const SlotShared stripe(h, slot);
    const DescHeap::SlotInfo& si = h->info[slot];
    v.heap = h->id;
    v.slot = slot;
    v.slot_version = h->versions[slot];
    v.descriptor_kind = si.kind;
    v.resource = si.resource;
    v.format = si.format;
    v.first_subresource = si.first_sub;
    return v;
}

na_view_ref cpu_ref(D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* dh = heap_for_cpu_locked(h.ptr, &slot);
    return view_ref_locked(dh, slot);
}

uint64_t float_bits(float a, float b)
{
    uint32_t x = 0, y = 0;
    std::memcpy(&x, &a, 4);
    std::memcpy(&y, &b, 4);
    return static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 32);
}

using GL = ID3D12GraphicsCommandList;

// Per-slot recording, run after the original call (only on the outermost scope).
template <uint32_t Slot>
struct On;

template <>
struct On<sl::list::Reset> {
    static void run(GL* l, HRESULT hr, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso)
    {
        if (t_host_work) return;
        na_object_id id = 0;
        bool known = false;
        uint64_t gen = 0;
        bool bundle = false;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            known = list_state_locked(l, &id) != nullptr;
        }
        if (!known) preexisting_list(l);
        const auto cov = na::hooking::variants::CoverageOf(na::hooking::variants::Kind::CommandList, l);
        {
            std::shared_lock<RegistryLock> lock(g_m);
            ListState* ls = list_state_locked(l, &id);
            if (!ls) return;
            if (SUCCEEDED(hr)) {
                // H1: generation increments only on a successful Reset; an
                // unknown generation stays unknown (we never invent a count).
                if (ls->generation_known.load()) ls->generation.fetch_add(1);
                ls->run.n = 0; // a new recording (the old one's calls were filed at its Close)
                ls->run.same_draw = false;
                ls->op_index.store(0);
                ls->work_tail.store(0);
                ls->recording_observed.store(true);
                ls->comparison_epoch.store(g_comparison_recording.load());
                {
                    std::lock_guard<std::mutex> bl(ls->bind_m);
                    ls->bindings.clear();
                    ls->vpj_resolved = {};
                    ls->vpj_cleared_depth = 0;
                    ls->vpj_counted_local = ls->vpj_counted_submitted = ls->vpj_discarded = false;
                    ls->states.clear();
                    ls->evidence_complete = true;
                    ls->uses.clear();
                    ls->uses_complete = true;
                    ls->uses_sorted = false;
                    ls->targets.clear();
                    ls->insertion.Reset();
                    ls->last_draw_rt = 0;
                    ls->comparison_scene = false;
                    ls->pending_entry = 0;
                    ls->entry_barrier=0;
                    ls->sampled_textures.clear();
                    std::fill_n(ls->sampled_ranges,16,ListState::SampledRange{});
                    ls->vpj_layer_seen_rt = 0; ls->vpj_layer_seen_frame = 0; ls->vpj_layer_read = {};
                    ls->sampled_range_next=0;
                    ls->cleared.clear();
                    ls->pso = pso;
                    ls->heaps[0] = ls->heaps[1] = nullptr;
                    ls->nheaps = 0;
                    ls->heap_metadata_revision=0;
                    ls->operation_key[0].valid=ls->operation_key[1].valid=false;
                    ++ls->key_revision[0];++ls->key_revision[1];++ls->read_revision[0];++ls->read_revision[1];
                    ls->args[0].clear();
                    ls->args[1].clear();
                    ls->cur_rt = ls->cur_ds = 0;
                    ls->cur_nrt = 0;
                    ls->de = DepthWrites{}; // a new recording: the old one's depth facts go with it
                    ls->native_colors.clear();
                    ls->native_depth.reset();
                    ls->restorable = true;
                    ls->active_queries=0;
                    ls->active_pixel_counts=0;
                    ls->in_render_pass = ls->pass_continues = false;
                    ls->raster_viewports_known = ls->raster_scissors_known = ls->raster_topology_known = false;
                    ls->vertex_mask=0;ls->index_known=false;ls->index_buffer={};ls->stencil_ref=0;
                    std::fill_n(ls->blend_factor,4,0.f);ls->predicate=nullptr;ls->predicate_offset=0;
                    ls->game_stream_output = false;
                    std::fill_n(ls->game_so, D3D12_SO_BUFFER_SLOT_COUNT, D3D12_GPU_VIRTUAL_ADDRESS{0});
                    ls->raster_targets_known = false;
                    ls->raster_tracking = g_raster_tracking.load(std::memory_order_acquire);
                }
                ls->root_sig[0] = ls->root_sig[1] = nullptr;
                ls->coverage_complete.store(cov == na::hooking::variants::Coverage::Complete);
            }
            gen = ls->generation_known.load() ? ls->generation.load() : NA_UNKNOWN_U64;
            auto it = g_objs.find(canon(l));
            bundle = it != g_objs.end() && it->second.created.size() >= sizeof(na_ev_list_created) &&
                     reinterpret_cast<const na_ev_list_created*>(it->second.created.data())->is_bundle;
        }
        if (!na::observe_internal::Started()) return;
        na_object_id alloc_id = alloc ? lookup(alloc) : 0;
        if (alloc && !alloc_id) {
        bool created = false;
        alloc_id = ensure_registered(alloc, NA_OBJ_ALLOCATOR, &created);
    }
        na_ev_list_reset_close e;
        init_header(e, NA_EV_LIST_RESET, 0);
        e.list = id;
        e.allocator = alloc_id;
        e.recording_generation = gen;
        e.hresult = hr;
        e.list_flags = (FAILED(hr) ? NA_LISTF_RESET_FAILED : 0u) | (bundle ? NA_LISTF_IS_BUNDLE : 0u);
        emit(e, NA_GROUP_LIST);
    }
};
template <>
struct On<sl::list::Close> {
    static void run(GL* l, HRESULT hr)
    {
        Rec r;
        if (!begin_op(l, &r, false)) return;
        na_ev_list_reset_close e;
        init_header(e, NA_EV_LIST_CLOSE, 0);
        e.list = r.list;
        e.recording_generation = r.gen;
        e.hresult = hr;
        emit(e, NA_GROUP_LIST);
    }
};
void note_draw_locked(ListState* ls, uint32_t draws = 1){
    const CostScope cost(kCostNoteDraw);
    ls->last_draw_rt = ls->cur_nrt == 1 ? ls->cur_rts[0] : 0;
    uint64_t sel_depth = 0, sel_color = 0;
    GetLiveSelection(&sel_depth, &sel_color);
    for (uint32_t i = 0; i < ls->cur_nrt; ++i)
        if (ls->cur_rts[i]) {
            na::j2::InsertionEvent ev{ls->cur_rts[i], 0, reinterpret_cast<uint64_t>(ls->pso), true, na::j2::Op::DrawWrite};
            ev.with_depth = sel_depth && ls->cur_ds == sel_depth; // scene content, not a reuse of the texture
            ev.repeat = draws;
            ls->insertion.Add(ev);
        }
    const na_ev_pipeline_created* p = ls->cur_ds && ls->cur_ds_sub != NA_UNKNOWN_U32 ? pso_created_locked(*ls) : nullptr;
    if (p) {
        if (ls->comparison_epoch.load(std::memory_order_relaxed) && p->depth_enable == 1 && ls->cur_nrt &&
            (!sel_depth || ls->cur_ds == sel_depth)) ls->comparison_scene = true;
        if(p->depth_enable==1&&p->depth_write==1&&ls->states.size()<4096){
            const bool same=!ls->states.empty()&&ls->states.back().resource==ls->cur_ds&&ls->states.back().subresource==ls->cur_ds_sub&&ls->states.back().state_after==D3D12_RESOURCE_STATE_DEPTH_WRITE;
            if(!same)ls->states.push_back({ls->cur_ds,ls->cur_ds_sub,D3D12_RESOURCE_STATE_DEPTH_WRITE});
        }
    }
}
void note_draw(GL* l){with_list_state(l,[&](ListState& ls){std::lock_guard<std::mutex> lock(ls.bind_m);note_draw_locked(&ls);});}
void draw_operation(GL* l,uint32_t op,uint64_t count,uint64_t instances){
    Rec r;if(recorded_locked(l,r,[&](ListState& ls){note_draw_locked(&ls);}))emit_op(r,op,{count,instances});
}

template <>
struct On<sl::list::DrawInstanced> {
    static void run(GL* l, UINT v, UINT i, UINT, UINT)
    {
        draw_operation(l,NA_OP_DRAW,v,i);
    }
};
template<> struct On<sl::list::BeginQuery>{static void run(GL* l,ID3D12QueryHeap*,D3D12_QUERY_TYPE type,UINT){
    const bool pixels=type==D3D12_QUERY_TYPE_OCCLUSION||type==D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    if(type!=D3D12_QUERY_TYPE_TIMESTAMP)with_list_state(l,[pixels](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);++s.active_queries;if(pixels)++s.active_pixel_counts;});
}};
template<> struct On<sl::list::EndQuery>{static void run(GL* l,ID3D12QueryHeap*,D3D12_QUERY_TYPE type,UINT){
    const bool pixels=type==D3D12_QUERY_TYPE_OCCLUSION||type==D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    if(type!=D3D12_QUERY_TYPE_TIMESTAMP)with_list_state(l,[pixels](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);if(s.active_queries)--s.active_queries;if(pixels&&s.active_pixel_counts)--s.active_pixel_counts;});
}};
template <>
struct On<sl::list::DrawIndexedInstanced> {
    static void run(GL* l, UINT n, UINT i, UINT, INT, UINT)
    {
        draw_operation(l,NA_OP_DRAW_INDEXED,n,i);
    }
};
template <>
struct On<sl::list::Dispatch> {
    static void run(GL* l, UINT x, UINT y, UINT z)
    {
        Rec r;
        if (begin_op(l, &r)) emit_op(r, NA_OP_DISPATCH, {x, y, z});
    }
};
template <>
struct On<sl::list::CopyBufferRegion> {
    static void run(GL* l, ID3D12Resource* dst, UINT64 doff, ID3D12Resource* src, UINT64 soff, UINT64 n)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        const na_object_id d = resource_id(dst), s = resource_id(src);
        emit_op(r, NA_OP_COPY_BUFFER_REGION, {d, doff, s, soff, n}, nullptr, 0, 0, 0, NA_GROUP_RESOURCE_USE);
        note_uses(l, {d, s});
    }
};
template <>
struct On<sl::list::CopyTextureRegion> {
    static void run(GL* l, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT dx, UINT dy, UINT dz, const D3D12_TEXTURE_COPY_LOCATION* src,
                    const D3D12_BOX* box)
    {
        Rec r;
        if (!begin_op(l, &r) || !dst || !src) return;
        const auto sub = [](const D3D12_TEXTURE_COPY_LOCATION* c) {
            return c->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? static_cast<uint64_t>(c->SubresourceIndex) : uint64_t{NA_UNKNOWN_U32};
        };
        na_copy_region cr{};
        cr.dst_x = dx;
        cr.dst_y = dy;
        cr.dst_z = dz;
        if (box) {
            cr.has_box = 1;
            const uint32_t b6[6] = {box->left, box->top, box->front, box->right, box->bottom, box->back};
            std::memcpy(cr.box, b6, sizeof(b6));
        }
        const auto fpinfo = [](const D3D12_TEXTURE_COPY_LOCATION* c, uint64_t* off, uint32_t* f) {
            if (c->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) return;
            const D3D12_SUBRESOURCE_FOOTPRINT& fp = c->PlacedFootprint.Footprint;
            *off = c->PlacedFootprint.Offset;
            f[0] = static_cast<uint32_t>(fp.Format);
            f[1] = fp.Width;
            f[2] = fp.Height;
            f[3] = fp.Depth;
            f[4] = fp.RowPitch;
        };
        fpinfo(dst, &cr.dst_footprint_offset, cr.dst_footprint);
        fpinfo(src, &cr.src_footprint_offset, cr.src_footprint);
        const na_object_id d = resource_id(dst->pResource), s = resource_id(src->pResource);
        emit_op(r, NA_OP_COPY_TEXTURE_REGION, {d, sub(dst), s, sub(src)}, &cr, sizeof(cr), sizeof(cr), 0, NA_GROUP_RESOURCE_USE);
        note_uses(l, {d, s});
    }
};
void vpj_note_still_copy(na_object_id dst, na_object_id src); // VARIANT: jitter/stationary-source-readers
template <>
struct On<sl::list::CopyResource> {
    static void run(GL* l, ID3D12Resource* dst, ID3D12Resource* src)
    {
        vpj_note_still_copy(resource_id(dst), resource_id(src));
        Rec r;
        if (!begin_op(l, &r)) return;
        const na_object_id d = resource_id(dst), s = resource_id(src);
        if (d && s) {
            std::shared_lock<RegistryLock> lock(g_m);
            na_object_id list_id = 0;
            if (auto* state = list_state_locked(l, &list_id)) {
                std::lock_guard<std::mutex> bindings(state->bind_m);
                state->copy_source = s;
                state->copy_destination = d;
                state->work_tail.fetch_or(ListState::kTerminalCopy, std::memory_order_relaxed);
            }
        }
        emit_op(r, NA_OP_COPY_RESOURCE, {d, s}, nullptr, 0, 0, 0, NA_GROUP_RESOURCE_USE);
        note_uses(l, {d, s});
    }
};
template <>
struct On<sl::list::ResolveSubresourceRegion> { // only its sample positions are looked after (ListHook)
    static void run(GL*, ID3D12Resource*, UINT, UINT, UINT, ID3D12Resource*, UINT, D3D12_RECT*, DXGI_FORMAT, D3D12_RESOLVE_MODE) {}
};
template <>
struct On<sl::list::ResolveSubresource> {
    static void run(GL* l, ID3D12Resource* dst, UINT ds, ID3D12Resource* src, UINT ss, DXGI_FORMAT f)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        const na_object_id d = resource_id(dst), s = resource_id(src);
        emit_op(r, NA_OP_RESOLVE, {d, ds, s, ss, static_cast<uint64_t>(f)}, nullptr, 0, 0, 0, NA_GROUP_RESOURCE_USE);
        note_uses(l, {d, s});
    }
};
std::atomic<RasterStateListener> g_raster_listener{nullptr};
void notify_raster_state(GL* l)
{
    const auto listener = g_raster_listener.load(std::memory_order_acquire);
    if (!listener) return;
    RasterScissors s;
    if (!ListRasterScissors(l, s)) return;
    HostWorkScope own;
    listener(l, s);
}
template <>
struct On<sl::list::RSSetViewports> {
    static void run(GL* l, UINT n, const D3D12_VIEWPORT* v)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            ++ls.viewport_serial;ls.raster_viewports_known = n <= D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE && (!n || v);
            if (ls.raster_viewports_known) {
                ls.raster_viewport_count = n;
                if (n) std::copy_n(v, n, ls.raster_viewports);
            }
        });
        if (!n || !v) {
            emit_op(r, NA_OP_RS_VIEWPORT, {0}, nullptr, 0, 0, n ? NA_EVF_METHOD_UNOBSERVED : 0u);
            return;
        }
        // Every viewport (review): 6 floats each, first one also in a[].
        constexpr UINT kMax = D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        float all[kMax * 6];
        const UINT m = std::min<UINT>(n, kMax);
        for (UINT i = 0; i < m; ++i) {
            const float vals[6] = {v[i].TopLeftX, v[i].TopLeftY, v[i].Width, v[i].Height, v[i].MinDepth, v[i].MaxDepth};
            std::memcpy(all + i * 6, vals, sizeof(vals));
        }
        emit_op(r, NA_OP_RS_VIEWPORT, {n, float_bits(v->TopLeftX, v->TopLeftY), float_bits(v->Width, v->Height), float_bits(v->MinDepth, v->MaxDepth)},
                all, m * 6 * 4, 6 * 4, m < n ? NA_EVF_TRUNCATED : 0u);
    }
};
template <>
struct On<sl::list::RSSetScissorRects> {
    static void run(GL* l, UINT n, const D3D12_RECT* rc)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            ++ls.scissor_serial;ls.raster_scissors_known = n <= D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE && (!n || rc);
            if (ls.raster_scissors_known) {
                ls.raster_scissor_count = n;
                if (n) std::copy_n(rc, n, ls.raster_scissors);
            }
        });
        notify_raster_state(l);
        if (!n || !rc) return;
        const auto pack = [](LONG a, LONG b) { return static_cast<uint64_t>(static_cast<uint32_t>(a)) | (static_cast<uint64_t>(static_cast<uint32_t>(b)) << 32); };
        constexpr UINT kMax = D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        int32_t all[kMax * 4];
        const UINT m = std::min<UINT>(n, kMax);
        for (UINT i = 0; i < m; ++i) {
            all[i * 4 + 0] = rc[i].left;
            all[i * 4 + 1] = rc[i].top;
            all[i * 4 + 2] = rc[i].right;
            all[i * 4 + 3] = rc[i].bottom;
        }
        emit_op(r, NA_OP_RS_SCISSOR, {n, pack(rc->left, rc->top), pack(rc->right, rc->bottom)}, all, m * 16, 16, m < n ? NA_EVF_TRUNCATED : 0u);
    }
};
template <>
struct On<sl::list::IASetPrimitiveTopology> {
    static void run(GL* l, D3D12_PRIMITIVE_TOPOLOGY topology) {
        if (t_host_work) return;
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            ls.raster_topology = topology; ls.raster_topology_known = true;
        });
    }
};
template <>
struct On<sl::list::ClearState> {
    static void run(GL* l,ID3D12PipelineState* pso){with_list_state(l,[&](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);
        s.pso=pso;s.root_sig[0]=s.root_sig[1]=nullptr;s.args[0].clear();s.args[1].clear();s.nheaps=0;
        s.cur_rt=s.cur_ds=0;s.cur_nrt=0;s.native_colors.clear();s.native_depth.reset();
        s.raster_rt_count=s.raster_viewport_count=s.raster_scissor_count=0;s.raster_has_depth=false;
        s.raster_targets_known=s.raster_viewports_known=s.raster_scissors_known=s.raster_topology_known=true;
        s.raster_topology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;s.restorable=true;
        s.vertex_mask=0;s.index_known=false;s.index_buffer={};s.stencil_ref=0;std::fill_n(s.blend_factor,4,0.f);
        s.game_stream_output=false;std::fill_n(s.game_so,D3D12_SO_BUFFER_SLOT_COUNT,D3D12_GPU_VIRTUAL_ADDRESS{0});s.predicate=nullptr;s.predicate_offset=0;++s.key_revision[0];++s.key_revision[1];++s.read_revision[0];++s.read_revision[1];
    });
        Rec r;
        if (begin_op(l, &r)) emit_op(r, NA_OP_RS_VIEWPORT, {0});
    }
};
template <>
struct On<sl::list::SOSetTargets> {
    static void run(GL* list, UINT start, UINT count, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* views)
    {
        // Track each slot, so unbinding (null views or zero locations) clears the state again.
        // Previously the first binding made every later draw of the recording ineligible.
        with_list_state(list, [&](ListState& state) {
            std::lock_guard<std::mutex> lock(state.bind_m);
            for (UINT i = 0; i < count && start + i < D3D12_SO_BUFFER_SLOT_COUNT; ++i)
                state.game_so[start + i] = views ? views[i].BufferLocation : 0;
            state.game_stream_output = false;
            for (const auto location : state.game_so) state.game_stream_output |= location != 0;
        });
    }
};
template <>
struct On<sl::list::SetPredication> {
    static void run(GL* l,ID3D12Resource* buffer,UINT64 offset,D3D12_PREDICATION_OP op){with_list_state(l,[&](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);
        s.predicate=buffer;s.predicate_offset=offset;s.predicate_op=op;});}
};
template <>
struct On<sl::list::IASetVertexBuffers> {
    static void run(GL* l,UINT first,UINT count,const D3D12_VERTEX_BUFFER_VIEW* views){
        if(first>32||count>32-first)return;
        with_list_state(l,[&](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);
            if(!s.raster_tracking)return;
            for(UINT i=0;i<count;++i){s.vertex_buffers[first+i]=views?views[i]:D3D12_VERTEX_BUFFER_VIEW{};s.vertex_mask|=1u<<(first+i);}});
    }
};
template <>
struct On<sl::list::IASetIndexBuffer> {
    static void run(GL* l,const D3D12_INDEX_BUFFER_VIEW* view){with_list_state(l,[&](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);
        if(s.raster_tracking){s.index_buffer=view?*view:D3D12_INDEX_BUFFER_VIEW{};s.index_known=true;}});}
};
template <>
struct On<sl::list::OMSetBlendFactor> {
    static void run(GL* l,const FLOAT factor[4]){with_list_state(l,[&](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);
        if(s.raster_tracking)for(UINT i=0;i<4;++i)s.blend_factor[i]=factor?factor[i]:1.f;});}
};
template <>
struct On<sl::list::OMSetStencilRef> {
    static void run(GL* l,UINT value){with_list_state(l,[&](ListState& s){std::lock_guard<std::mutex> lock(s.bind_m);if(s.raster_tracking)s.stencil_ref=value;});}
};
template <>
struct On<sl::list::SetPipelineState> {
    static void run(GL* l, ID3D12PipelineState* p)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        emit_op(r, NA_OP_SET_PIPELINE, {id_or_unknown(p)});
        with_list_state(l, [&](ListState& ls) { std::lock_guard<std::mutex> bl(ls.bind_m);
            if(ls.pso!=p){++ls.key_revision[0];++ls.key_revision[1];ls.operation_key[0].valid=ls.operation_key[1].valid=false;}ls.pso = p; });
    }
};
template <>
struct On<sl::list::ResourceBarrier> {
    static void run(GL* l, UINT n, const D3D12_RESOURCE_BARRIER* b)
    {
        Rec r;
        if (!begin_op(l, &r, false) || !n || !b) return;
        constexpr uint32_t kMax = 64;
        na_barrier out[kMax];
        const uint32_t m = std::min<uint32_t>(n, kMax);
        for (uint32_t i = 0; i < m; ++i) {
            na_barrier& o = out[i];
            std::memset(&o, 0, sizeof(o));
            o.barrier_type = b[i].Type;
            o.barrier_flags = b[i].Flags;
            o.state_before = o.state_after = NA_UNKNOWN_U32;
            switch (b[i].Type) {
            case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
                o.resource = resource_id(b[i].Transition.pResource);
                o.subresource = b[i].Transition.Subresource;
                o.state_before = b[i].Transition.StateBefore;
                o.state_after = b[i].Transition.StateAfter;
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
                o.resource = resource_id(b[i].Aliasing.pResourceBefore);
                o.resource_after = resource_id(b[i].Aliasing.pResourceAfter);
                break;
            default:
                o.resource = resource_id(b[i].UAV.pResource);
                break;
            }
        }
        emit_op(r, NA_OP_RESOURCE_BARRIER, {n}, out, m * static_cast<uint32_t>(sizeof(na_barrier)), sizeof(na_barrier), m < n ? NA_EVF_TRUNCATED : 0u,
                NA_GROUP_RESOURCE_USE);
        // C9b: state evidence for sample copies (explicit transitions only).
        // G3-06: the host records EVERY transition of the call; only the wire
        // event is limited to 64 entries (it stays flagged TRUNCATED). An
        // overflow of the recording's evidence store still invalidates it
        // (C9B-R4). BEGIN_ONLY leaves the state pending until its END_ONLY half.
        // Aliasing barriers make the named resources' states unknown (both
        // sides). A wildcard alias can name ANY placed resource, so it marks
        // this recording incomplete and invalidates carried states at submission.
        // Allocation is bounded by the 8192-entry
        // recording store before anything proportional to n is reserved.
        constexpr size_t kMaxStates = 8192;
        std::vector<ListState::StateNote> add;
        std::vector<na_object_id> used;
        add.reserve(std::min<size_t>(n, kMaxStates));
        used.reserve(std::min<size_t>(n, 2 * kMaxListUses));
        bool overflow = false;
        for (uint32_t i = 0; i < n && !overflow; ++i) {
            const auto push = [&](na_object_id id, uint32_t subresource, uint32_t state) {
                if (add.size() >= kMaxStates) overflow = true;
                else add.push_back({id, subresource, state});
            };
            const auto known_id = [](na_object_id id) { return id && id != NA_UNKNOWN_U64; };
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                const na_object_id id = i < m ? out[i].resource : resource_id(b[i].Transition.pResource);
                if (!known_id(id)) continue;
                const bool begin_only = (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) != 0;
                push(id, b[i].Transition.Subresource, begin_only ? kStatePending : static_cast<uint32_t>(b[i].Transition.StateAfter));
                if (used.size() < 2 * kMaxListUses) used.push_back(id);
            } else if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                if (!b[i].Aliasing.pResourceBefore || !b[i].Aliasing.pResourceAfter) overflow = true;
                const na_object_id before = i < m ? out[i].resource : resource_id(b[i].Aliasing.pResourceBefore);
                const na_object_id after = i < m ? out[i].resource_after : resource_id(b[i].Aliasing.pResourceAfter);
                for (na_object_id id : {before, after})
                    if (known_id(id)) push(id, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kStatePending);
            } else {
                const na_object_id id = i < m ? out[i].resource : resource_id(b[i].UAV.pResource);
                if (known_id(id) && used.size() < 2 * kMaxListUses) used.push_back(id);
            }
        }
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            if (overflow || ls.states.size() + add.size() > kMaxStates) ls.evidence_complete = false;
            else ls.states.insert(ls.states.end(), add.begin(), add.end());
            for (na_object_id id : used) add_use_locked(ls, id);
            if (used.size() >= 2 * kMaxListUses) ls.uses_complete = false;
        });
    }
};
template <>
struct On<sl::list::ExecuteBundle> {
    static void run(GL* l, ID3D12GraphicsCommandList* bundle)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        emit_op(r, NA_OP_EXECUTE_BUNDLE, {id_or_unknown(bundle)}, nullptr, 0, 0, NA_EVF_METHOD_UNOBSERVED);
        with_list_state(l, [&](ListState& ls) { std::lock_guard<std::mutex> bl(ls.bind_m); ls.restorable = false; ls.comparison_epoch.store(0); }); // a bundle's state changes are not observed
    }
};
template <>
struct On<sl::list::SetDescriptorHeaps> {
    static void run(GL* l, UINT n, ID3D12DescriptorHeap* const* h)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        for (UINT i = 0; h && i < n; ++i) ensure_heap_registered(h[i]); // G3-03
        na_object_id res = 0, smp = 0;
        for (UINT i = 0; h && i < n; ++i) {
            if (!h[i]) continue;
            std::shared_lock<RegistryLock> lock(g_m);
            for (auto& dh : g_heaps)
                if (dh->key == h[i]) (dh->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? smp : res) = dh->id;
        }
        emit_op(r, NA_OP_SET_DESCRIPTOR_HEAPS, {res, smp});
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            ls.nheaps = 0;
            ls.heap_metadata_revision=0;++ls.key_revision[0];++ls.key_revision[1];++ls.read_revision[0];++ls.read_revision[1];
            for (UINT i = 0; h && i < n && i < 2; ++i) ls.heaps[ls.nheaps++] = h[i];
        });
    }
};
template <uint32_t Compute>
void root_sig(GL* l, ID3D12RootSignature* rs)
{
    Rec r;
    if (!begin_op(l, &r)) return;
    emit_op(r, NA_OP_SET_ROOT_SIGNATURE, {id_or_unknown(rs), Compute});
    with_list_state(l, [&](ListState& ls) {
        std::lock_guard<std::mutex> bl(ls.bind_m);
        const bool changed = ls.root_sig[Compute] != rs;ls.root_sig[Compute] = rs;++ls.root_serial[Compute];
        if(changed){++ls.key_revision[Compute];++ls.read_revision[Compute];ls.operation_key[Compute].valid=false;}
        if (changed) ls.args[Compute].clear(); // a different root signature invalidates every root argument
    });
}
template <>
struct On<sl::list::SetComputeRootSignature> { static void run(GL* l, ID3D12RootSignature* rs) { root_sig<1>(l, rs); } };
template <>
struct On<sl::list::SetGraphicsRootSignature> { static void run(GL* l, ID3D12RootSignature* rs) { root_sig<0>(l, rs); } };
// The bound root signature's registry entry, reused while the same signature stays bound and no
// object retired (g_retire_gen; std::unordered_map nodes never move otherwise). Under g_m + bind_m.
// WWII: every table bind (~280k/s) looked it up twice (shadow_arg_locked and root_table).
const Obj* root_sig_obj_locked(ListState& ls, uint32_t compute)
{
    if (!ls.root_sig[compute]) return nullptr;
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire);
    if (ls.rs_key[compute] == ls.root_sig[compute] && ls.rs_gen[compute] == gen) return static_cast<const Obj*>(ls.rs_obj[compute]);
    const auto it = g_objs.find(canon(ls.root_sig[compute]));
    const Obj* rso = it != g_objs.end() ? &it->second : nullptr;
    if (rso) { ls.rs_key[compute] = ls.root_sig[compute]; ls.rs_obj[compute] = rso; ls.rs_gen[compute] = gen; }
    return rso;
}
void shadow_arg_locked(ListState& ls,uint32_t compute,UINT param,uint8_t type,uint64_t value,const void* consts=nullptr,UINT count=0,UINT dest=0){
    if(param>=64)return;
        auto& v = ls.args[compute];
        if (v.size() <= param) v.resize(param + 1);
        ListState::RootArg& a = v[param];
        if(a.type!=type||a.value!=value||type==5){
            if(type==1||a.type==1){
                bool texture_table=true;
                const Obj* root = type==1&&a.type==1 ? root_sig_obj_locked(ls, compute) : nullptr;
                if(root&&param<root->root_params.size()){
                    const auto& p=root->root_params[param];
                    if(p.param_type==NA_ROOT_TABLE&&p.first_range<=root->root_ranges.size()&&p.count<=root->root_ranges.size()-p.first_range){
                        texture_table=false;
                        for(UINT i=0;i<p.count;++i){const auto& range=root->root_ranges[p.first_range+i];
                            texture_table|=range.range_type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV||range.range_type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV;}
                    }
                }
                if(texture_table)++ls.read_revision[compute];
            }
            const auto& cached=ls.operation_key[compute];
            if(type!=2||(a.type!=2&&a.type!=0)||!cached.valid||(cached.dimension_cbvs&(uint64_t(1)<<param)))++ls.key_revision[compute];
        }
        ++a.serial;
        if (type == 5) {
            if (a.type != 5) a.consts.clear();
            if (dest + count > 64) return;
            if (a.consts.size() < dest + count) a.consts.resize(dest + count, 0u);
            std::memcpy(a.consts.data() + dest, consts, count * 4u);
        } else {
            a.consts.clear();
        }
        a.type = type;
        a.value = value;
}
std::atomic<TableBindCallback> g_table_cb{nullptr};
std::atomic<EntryCallback> g_entry_cb{nullptr};
template <uint32_t Compute>
void root_table(GL* l,UINT param,D3D12_GPU_DESCRIPTOR_HANDLE h){
    const CostScope cost(kCostRootTable);
    Rec r;na_object_id heap=0;uint32_t slot=0;uint64_t version=0;
    if(!recorded_locked(l,r,[&](ListState& state){auto* ls=&state;
        shadow_arg_locked(state,Compute,param,1,h.ptr);
        // Legal shader tables live in one of the recording's two bound heaps.
        // Reuse their generation-checked metadata before searching every heap
        // in a large game. Keep the original fallback for out-of-order evidence.
        DescHeap* dh = bound_heap_for_gpu_locked(state,h.ptr,&slot);
        if (!dh) dh = heap_for_gpu_locked(h.ptr, &slot);
        if (dh) {
            heap = dh->id;
            const SlotShared stripe(dh, slot);
            version = dh->versions[slot];
        }
        // C9: CBV ranges of this table, per the bound root signature.

        // WWII p31660: ~250k table binds/s on the translator thread. Both per-recording budgets full
        // (256 sampled textures, 4096 CBV bindings) means the range loops below add nothing: skip them,
        // and reuse the root signature's entry instead of two hash lookups per bind.
        if (dh && ls->root_sig[Compute] && (ls->sampled_textures.size() < 256 || ls->bindings.size() < 4096)) {
            const Obj* rso = root_sig_obj_locked(*ls, Compute);
            if (rso && param < rso->root_params.size()) {
                const na_root_param& rp = rso->root_params[param];
                if (rp.param_type == NA_ROOT_TABLE) {
                    const auto& rr = rso->root_ranges;
                    for (uint32_t q = 0; q < rp.count && rp.first_range + q < rr.size(); ++q) {
                        const na_root_range& range = rr[rp.first_range + q];
                        if (range.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && range.table_offset != NA_UNKNOWN_U32 && ls->sampled_textures.size()<256) {
                            const CostScope sampled(kCostSampled);
                            const uint64_t first=uint64_t(slot)+range.table_offset;
                            const uint32_t count=std::min<uint32_t>(range.num_descriptors,64);
                            const uint64_t revision=g_operation_revision.load();
                            const auto seen=std::find_if(std::begin(ls->sampled_ranges),std::end(ls->sampled_ranges),[&](const auto& r){
                                return r.heap==dh->id&&r.first==first&&r.count==count&&r.revision==revision;
                            });
                            if(seen!=std::end(ls->sampled_ranges))continue;
                            SlotShared stripe;
                            for (uint32_t k = 0; k < count && ls->sampled_textures.size()<256; ++k) {
                                const uint64_t index = first + k;
                                if (index >= dh->count) break;
                                stripe.lock(dh, index);
                                const auto& si = dh->info[static_cast<size_t>(index)];
                                if (si.kind == NA_DESC_SRV && si.resource && si.resource != NA_UNKNOWN_U64 &&
                                    ls->sampled_textures.size() < 256 &&
                                    std::find(ls->sampled_textures.begin(), ls->sampled_textures.end(), si.resource) == ls->sampled_textures.end())
                                    ls->sampled_textures.push_back(si.resource);
                            }
                            ls->sampled_ranges[ls->sampled_range_next++%16]={dh->id,first,revision,count};
                        }
                        if (range.range_type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || range.table_offset == NA_UNKNOWN_U32) continue;
                        // Cover the complete conventional hardware CB register bank.
                        // Microsoft D3D11On12 uses 4/8/14/15-entry tables; the old
                        // eight-entry budget silently hid its later camera buffers.
                        constexpr uint32_t max_cbvs = D3D12_COMMONSHADER_CONSTANT_BUFFER_HW_SLOT_COUNT;
                        const uint64_t first = uint64_t(slot) + range.table_offset;
                        const uint32_t available = first < dh->count ? static_cast<uint32_t>(dh->count - first) : 0;
                        const uint32_t n = std::min({range.num_descriptors, max_cbvs, available});
                        const bool cut = range.num_descriptors > n; // incl. unbounded: coverage flagged
                        SlotShared stripe;
                        for (uint32_t k = 0; k < n && ls->bindings.size() < 4096; ++k) {
                            stripe.lock(dh, first + k);
                            const DescHeap::SlotInfo& si = dh->info[static_cast<size_t>(first + k)];
                            if (si.kind != NA_DESC_CBV) continue;
                            ListState::Binding b;
                            b.kind = NA_SNAP_TABLE_CBV;
                            b.param = param;
                            b.compute = Compute;
                            b.size = si.cbv_size;
                            b.op_index = r.op_index;
                            b.offset = si.cbv_offset;
                            b.resource = si.resource == NA_UNKNOWN_U64 ? 0 : si.resource;
                            b.range_truncated = cut;
                            if(ls->bindings.size()<4096)ls->bindings.push_back(b);
                        }
                    }
                }
            }
        }
    }))return;
    emit_op(r,NA_OP_SET_ROOT_TABLE,{heap,heap?slot:uint64_t{NA_UNKNOWN_U32},heap?version:NA_UNKNOWN_U64,param,Compute},nullptr,0,0,heap?0u:NA_EVF_METHOD_UNOBSERVED);
}

template <>
struct On<sl::list::SetComputeRootDescriptorTable> { static void run(GL* l, UINT p, D3D12_GPU_DESCRIPTOR_HANDLE h) { root_table<1>(l, p, h); } };
template <>
struct On<sl::list::SetGraphicsRootDescriptorTable> { static void run(GL* l, UINT p, D3D12_GPU_DESCRIPTOR_HANDLE h) { root_table<0>(l, p, h); } };
template <uint32_t Compute>
void root_consts(GL* l, UINT param, UINT count, const void* data, UINT dest)
{
    // One registry lock for the whole bind, as root_table and the draws (it was two: games set these per draw).
    Rec r;
    if (!recorded_locked(l, r, [&](ListState& ls) { if (data) shadow_arg_locked(ls, Compute, param, 5, 0, data, count, dest); }) || !data) return;
    emit_op(r, NA_OP_SET_ROOT_CONSTANTS, {param, dest, count, Compute}, data, count * 4u, 4u, 0, NA_GROUP_CPU_CONSTANTS);
}
template <>
struct On<sl::list::SetComputeRoot32BitConstant> { static void run(GL* l, UINT p, UINT v, UINT d) { root_consts<1>(l, p, 1, &v, d); } };
template <>
struct On<sl::list::SetGraphicsRoot32BitConstant> { static void run(GL* l, UINT p, UINT v, UINT d) { root_consts<0>(l, p, 1, &v, d); } };
template <>
struct On<sl::list::SetComputeRoot32BitConstants> { static void run(GL* l, UINT p, UINT n, const void* v, UINT d) { root_consts<1>(l, p, n, v, d); } };
template <>
struct On<sl::list::SetGraphicsRoot32BitConstants> { static void run(GL* l, UINT p, UINT n, const void* v, UINT d) { root_consts<0>(l, p, n, v, d); } };
void note_root_cbv_locked(ListState& ls, uint32_t compute, UINT param, uint64_t op, bool known, na_object_id res, uint64_t off)
{
    if (ls.bindings.size() >= 4096) return;
    ListState::Binding b;
    b.kind = NA_SNAP_ROOT_CBV;
    b.param = param;
    b.compute = compute;
    b.size = kRootCbvBytes;
    b.op_index = op;
    b.offset = known ? off : 0;
    b.resource = known ? res : 0;
    ls.bindings.push_back(b);
}
void emit_root_view(const Rec& r, bool known, na_object_id res, uint64_t off, UINT param, uint32_t kind, uint32_t compute)
{
    // A bare GPU VA is never an identity (A2-R02): unresolved -> UNKNOWN.
    emit_op(r, NA_OP_SET_ROOT_VIEW, {known ? res : NA_UNKNOWN_U64, known ? off : NA_UNKNOWN_U64, param, kind, compute}, nullptr, 0, 0,
            known ? 0u : NA_EVF_METHOD_UNOBSERVED);
}
template <uint32_t Kind, uint32_t Compute>
void root_view(GL* l, UINT param, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    // One registry lock for the whole bind, as root_table and the draws. It was four (the operation, the shadow, the
    // address, the binding): 0.23 us a call, and many games bind an object's constants this way before every draw
    // (2026-12-24, 11,200 draws: 2.6 of 9.2 ms a picture in the list hooks).
    Rec r;
    na_object_id res = 0;
    uint64_t off = 0;
    bool known = false;
    if (!recorded_locked(l, r, [&](ListState& ls) {
            shadow_arg_locked(ls, Compute, param, Kind == NA_DESC_CBV ? 2 : (Kind == NA_DESC_SRV ? 3 : 4), va);
            known = resolve_va_locked(va, &res, &off);
            if (Kind == NA_DESC_CBV) note_root_cbv_locked(ls, Compute, param, r.op_index, known, res, off);
        })) return;
    emit_root_view(r, known, res, off, param, Kind, Compute);
}
template <>
struct On<sl::list::SetComputeRootConstantBufferView> { static void run(GL* l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { root_view<NA_DESC_CBV, 1>(l, p, a); } };
template <>
struct On<sl::list::SetGraphicsRootConstantBufferView> { static void run(GL* l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { root_view<NA_DESC_CBV, 0>(l, p, a); } };
template <>
struct On<sl::list::SetComputeRootShaderResourceView> { static void run(GL* l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { root_view<NA_DESC_SRV, 1>(l, p, a); } };
template <>
struct On<sl::list::SetGraphicsRootShaderResourceView> { static void run(GL* l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { root_view<NA_DESC_SRV, 0>(l, p, a); } };
template <>
struct On<sl::list::SetComputeRootUnorderedAccessView> { static void run(GL* l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { root_view<NA_DESC_UAV, 1>(l, p, a); } };
template <>
struct On<sl::list::SetGraphicsRootUnorderedAccessView> { static void run(GL* l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { root_view<NA_DESC_UAV, 0>(l, p, a); } };
// Current targets + target history of a recording (OMSetRenderTargets and BeginRenderPass).
// refs: render targets, then the depth view last when has_dsv.
void set_targets_locked(ListState& ls, const na_view_ref* refs, uint32_t m, bool has_dsv)
{
    const uint32_t nrt = has_dsv ? (m ? m - 1 : 0) : m;
    ls.cur_rt = nrt ? refs[0].resource : 0;
    ls.cur_rt_sub = nrt ? refs[0].first_subresource : NA_UNKNOWN_U32;
    ls.cur_nrt = nrt;
    for (uint32_t i = 0; i < nrt; ++i) ls.cur_rts[i] = refs[i].resource;
    ls.cur_ds = has_dsv && m ? refs[m - 1].resource : 0;
    ls.cur_ds_sub = has_dsv && m ? refs[m - 1].first_subresource : NA_UNKNOWN_U32;
    for (uint32_t i = 0; i < m; ++i) add_use_locked(ls, refs[i].resource);
    if (m > 0 && ls.targets.size() < 4096) {
        const na_object_id ds = has_dsv ? refs[m - 1].resource : 0; // 0: no depth target
        const uint32_t ds_sub = has_dsv ? refs[m - 1].first_subresource : 0;
        for (uint32_t i = 0; i < nrt; ++i)
            if (refs[i].resource && (ls.targets.empty() || !ls.targets.back().same(refs[i].resource, ds) ||
                                     ls.targets.back().rt_sub != refs[i].first_subresource))
                ls.targets.push_back({refs[i].resource, ds, refs[i].first_subresource, ds_sub}); // UNKNOWN: a view J2 cannot place
    }
}
template <>
struct On<sl::list::OMSetRenderTargets> {
    static void run(GL* l, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        na_view_ref refs[9];
        uint32_t m = 0;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            for (UINT i = 0; rts && i < n && i < 8; ++i) {
                // Single range: consecutive descriptors from rts[0].
                const D3D12_CPU_DESCRIPTOR_HANDLE h = single ? D3D12_CPU_DESCRIPTOR_HANDLE{rts[0].ptr + static_cast<SIZE_T>(i) * descriptor_increment_cached(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)} : rts[i];
                uint32_t slot = 0;
                DescHeap* heap = heap_for_cpu_locked(h.ptr, &slot);
                refs[m++] = view_ref_locked(heap, slot);
            }
            if (dsv) {
                uint32_t slot = 0;
                DescHeap* heap = heap_for_cpu_locked(dsv->ptr, &slot);
                refs[m++] = view_ref_locked(heap, slot);
            }
        }
        emit_op(r, NA_OP_OM_SET_RENDER_TARGETS, {std::min<UINT>(n, 8), dsv ? 1u : 0u}, refs, m * static_cast<uint32_t>(sizeof(na_view_ref)), sizeof(na_view_ref), 0,
                NA_GROUP_RESOURCE_USE);
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            set_targets_locked(ls, refs, m, dsv != nullptr);
        });
        notify_raster_state(l);
    }
};
template <>
struct On<sl::list::ClearDepthStencilView> {
    static void run(GL* l, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT depth, UINT8 stencil, UINT rect_count, const D3D12_RECT*)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        const na_view_ref v = cpu_ref(h);
        emit_op(r, NA_OP_CLEAR_DSV, {static_cast<uint64_t>(f), float_bits(depth, 0.f), stencil}, &v, sizeof(v), sizeof(v), 0, NA_GROUP_RESOURCE_USE);
        if ((f & D3D12_CLEAR_FLAG_DEPTH) && g_de_on.load(std::memory_order_relaxed)) de_clear(l, v.resource, depth);
        note_uses(l, {v.resource});
        if ((f & D3D12_CLEAR_FLAG_DEPTH) && v.resource && v.first_subresource != NA_UNKNOWN_U32)
            with_list_state(l, [&](ListState& ls) {
                std::lock_guard<std::mutex> bl(ls.bind_m);
                if (!rect_count) ls.NewDepthImage(v.resource);
                if (ls.states.size() < 4096) ls.states.push_back({v.resource, v.first_subresource, D3D12_RESOURCE_STATE_DEPTH_WRITE});
            });
    }
};
template <>
struct On<sl::list::ClearRenderTargetView> {
    static void run(GL* l, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c, UINT rect_count, const D3D12_RECT*)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        const na_view_ref v = cpu_ref(h);
        const float z[4] = {0, 0, 0, 0};
        const float* cc = c ? c : z;
        emit_op(r, NA_OP_CLEAR_RTV, {float_bits(cc[0], cc[1]), float_bits(cc[2], cc[3])}, &v, sizeof(v), sizeof(v), 0, NA_GROUP_RESOURCE_USE);
        note_uses(l, {v.resource});
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            if (v.resource && !rect_count && (ls.vpj_resolved.color == v.resource || ls.vpj_resolved.destination == v.resource))
                ls.vpj_resolved = {};
            if (v.resource) ls.insertion.Add({v.resource, 0, 0, true, rect_count ? na::j2::Op::ClearWrite : na::j2::Op::FullViewClear});
            if (v.resource == ls.pending_entry) ls.pending_entry = 0;
            if (v.resource && ls.cleared.size() < 64 && std::find(ls.cleared.begin(), ls.cleared.end(), v.resource) == ls.cleared.end())
                ls.cleared.push_back(v.resource);
        });
    }
};
struct TailWork {
    template<typename... Args> static void run(GL* list, Args...) {
        Rec r;
        begin_op(list, &r);
    }
};
template<> struct On<sl::list::ClearUnorderedAccessViewUint> : TailWork {};
template<> struct On<sl::list::ClearUnorderedAccessViewFloat> : TailWork {};
template<> struct On<sl::list::DiscardResource> {
    static void run(GL* list, ID3D12Resource* resource, const D3D12_DISCARD_REGION*) {
        Rec r;
        if (!begin_op(list, &r) || !resource || !g_vpj_ever.load(std::memory_order_relaxed)) return;
        const auto id = IdOf(resource);
        with_list_state(list, [&](ListState& ls) {
            std::lock_guard<std::mutex> lock(ls.bind_m);
            ls.vpj_discarded = true;
            if (id == ls.vpj_resolved.color || id == ls.vpj_resolved.depth || id == ls.vpj_resolved.destination)
                ls.vpj_resolved = {};
        });
    }
};

template <>
struct On<sl::list::ExecuteIndirect> {
    static void run(GL* l, ID3D12CommandSignature*, UINT max, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64)
    {
        Rec r;
        if (begin_op(l, &r)) emit_op(r, NA_OP_EXECUTE_INDIRECT, {max}, nullptr, 0, 0, NA_EVF_METHOD_UNOBSERVED);
        bool graphics=false;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            na_object_id id=0;auto* ls=list_state_locked(l,&id);
            if(ls) {
                std::lock_guard<std::mutex> bl(ls->bind_m);
                const auto p=g_objs.find(canon(ls->pso));
                if(p!=g_objs.end() && p->second.created.size()>=sizeof(na_ev_pipeline_created)) {
                    const auto* d=reinterpret_cast<const na_ev_pipeline_created*>(p->second.created.data());
                    graphics=d->pipeline_kind==NA_PIPELINE_GRAPHICS || (d->pipeline_kind==NA_PIPELINE_STREAM && !d->stage_bytes[NA_STAGE_CS]);
                }
            }
        }
        if(r.list && graphics)note_draw(l);
    }
};

std::atomic<TextureTraceListener> g_texture_trace_listener{nullptr};

// ID3D12GraphicsCommandList4 render passes (Kind::CommandList4). BeginRenderPass binds
// the attachments (and may clear them); EndRenderPass leaves bindings UNDEFINED
// (Microsoft's contract), so current bindings are cleared, history kept. Host
// copies/dispatches are illegal inside a pass: ListStateRestorable is false there.
template <>
struct On<sl::list::BeginRenderPass> {
    static void run(GL* l, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds,
                    D3D12_RENDER_PASS_FLAGS)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        na_view_ref refs[9];
        std::shared_ptr<const DescriptorDetails> color_views[8];
        std::shared_ptr<const DescriptorDetails> depth_view;
        const bool snapshot=g_operation_snapshots.load(std::memory_order_relaxed);
        uint32_t m = 0;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            for (UINT i = 0; rts && i < n && i < 8; ++i) {
                uint32_t slot = 0;
                auto* heap=heap_for_cpu_locked(rts[i].cpuDescriptor.ptr,&slot);
                refs[m++]=view_ref_locked(heap,slot);
                if(snapshot&&heap){const SlotShared stripe(heap,slot);color_views[i]=heap->info[slot].details;}
            }
            if (ds) {
                uint32_t slot = 0;
                auto* heap=heap_for_cpu_locked(ds->cpuDescriptor.ptr,&slot);
                refs[m++]=view_ref_locked(heap,slot);
                if(snapshot&&heap){const SlotShared stripe(heap,slot);depth_view=heap->info[slot].details;}
            }
        }
        const uint32_t nrt = ds ? (m ? m - 1 : 0) : m;
        emit_op(r, NA_OP_OM_SET_RENDER_TARGETS, {nrt, ds ? 1u : 0u}, refs, m * static_cast<uint32_t>(sizeof(na_view_ref)), sizeof(na_view_ref), 0,
                NA_GROUP_RESOURCE_USE);
        // Beginning clears are clears of those attachments (as separate ops, like the Clear* calls).
        for (uint32_t i = 0; i < nrt; ++i) {
            if (rts[i].BeginningAccess.Type != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) continue;
            Rec rc;
            if (!begin_op(l, &rc)) break;
            const FLOAT* c = rts[i].BeginningAccess.Clear.ClearValue.Color;
            emit_op(rc, NA_OP_CLEAR_RTV, {float_bits(c[0], c[1]), float_bits(c[2], c[3])}, &refs[i], sizeof(refs[i]), sizeof(refs[i]), 0, NA_GROUP_RESOURCE_USE);
        }
        if (const auto trace=g_texture_trace_listener.load(std::memory_order_relaxed)) {
            const HostWorkScope own;
            for (uint32_t i=0;i<nrt;++i) {
                if (rts[i].BeginningAccess.Type!=D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR &&
                    rts[i].BeginningAccess.Type!=D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD) continue;
                TextureCall call;
                call.kind=TextureKind::ClearColor;
                call.target=rts[i].cpuDescriptor;
                call.target_id=refs[i].resource;
                trace(l,call); // both modes discard the previous contents
            }
        }
        const bool depth_clear = ds && ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
        if (depth_clear) {
            Rec rc;
            if (begin_op(l, &rc)) {
                const auto& v = ds->DepthBeginningAccess.Clear.ClearValue.DepthStencil;
                emit_op(rc, NA_OP_CLEAR_DSV, {static_cast<uint64_t>(D3D12_CLEAR_FLAG_DEPTH), float_bits(v.Depth, 0.f), v.Stencil}, &refs[m - 1],
                        sizeof(refs[m - 1]), sizeof(refs[m - 1]), 0, NA_GROUP_RESOURCE_USE);
                if (g_de_on.load(std::memory_order_relaxed)) de_clear(l, refs[m - 1].resource, v.Depth);
            }
        }
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            set_targets_locked(ls, refs, m, ds != nullptr);
            ls.in_render_pass = true;
            if (ds && (depth_clear || ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD))
                ls.NewDepthImage(refs[m - 1].resource);
            ls.raster_targets_known = false; // in-pass snapshots are observation only
            ls.native_colors.assign(color_views,color_views+nrt);
            ls.native_depth=std::move(depth_view);
            for (uint32_t i = 0; i < nrt; ++i) {
                const auto access = rts[i].BeginningAccess.Type;
                if ((access == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR || access == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD) &&
                    refs[i].resource && (ls.vpj_resolved.color == refs[i].resource || ls.vpj_resolved.destination == refs[i].resource))
                    ls.vpj_resolved = {};
                if (access == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD) ls.vpj_discarded = true;
                if (access != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR || !refs[i].resource) continue;
                ls.insertion.Add({refs[i].resource, 0, 0, true, na::j2::Op::FullViewClear});
                if (ls.cleared.size() < 64 && std::find(ls.cleared.begin(), ls.cleared.end(), refs[i].resource) == ls.cleared.end())
                    ls.cleared.push_back(refs[i].resource);
            }
            if (depth_clear && refs[m - 1].resource && refs[m - 1].first_subresource != NA_UNKNOWN_U32 && ls.states.size() < 4096)
                ls.states.push_back({refs[m - 1].resource, refs[m - 1].first_subresource, D3D12_RESOURCE_STATE_DEPTH_WRITE});
        });
    }
};
template <>
struct On<sl::list::EndRenderPass> {
    static void run(GL* l)
    {
        Rec r;
        if (!begin_op(l, &r)) return;
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            ls.in_render_pass = false;
            ls.cur_rt = ls.cur_ds = 0; // attachments are not bound after the pass
            ls.cur_nrt = 0;
            ls.native_colors.clear();
            ls.native_depth.reset();
            ls.raster_targets_known = false;
            for (auto& t : ls.cur_rts) t = 0;
            ls.cur_ds_sub = NA_UNKNOWN_U32;
        });
    }
};

// Width/height/format of a resource from its recorded creation (no COM calls under g_m).
bool resource_dims_locked(na_object_id id, uint32_t* w, uint32_t* h, uint32_t* fmt)
{
    const auto key = g_res_keys.find(id);
    if (key == g_res_keys.end()) return false;
    const auto o = g_objs.find(key->second);
    if (o == g_objs.end() || o->second.created.size() < sizeof(na_ev_resource_created)) return false;
    const auto* e = reinterpret_cast<const na_ev_resource_created*>(o->second.created.data());
    if (e->hdr.kind != NA_EV_RESOURCE_CREATED || e->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    *w = static_cast<uint32_t>(e->width);
    *h = e->height;
    *fmt = e->format;
    return true;
}
// Minimal lineage (the team #3): textures copied/resolved from the scene colour this frame
// (and from those), so a read of the copy counts as continuation of the scene chain.
// Bounded; reset by J2 at each Present.
std::mutex g_derived_m;
na_object_id g_derived[16] = {};
std::atomic<uint32_t> g_derived_n{0}; // read without the lock as a fast "nothing derived" check
bool is_derived_any(const na_object_id* ids, uint32_t n)
{
    if (!n || !g_derived_n.load(std::memory_order_relaxed)) return false; // the common case: no copy of the scene yet
    std::lock_guard<std::mutex> lk(g_derived_m);
    const uint32_t m = g_derived_n.load(std::memory_order_relaxed);
    for (uint32_t k = 0; k < n; ++k)
        for (uint32_t i = 0; i < m; ++i) if (ids[k] && g_derived[i] == ids[k]) return true;
    return false;
}
bool is_derived(na_object_id id) { return is_derived_any(&id, 1); }
void add_derived(na_object_id id)
{
    if (!id) return;
    mark_hot_candidate(id);
    std::lock_guard<std::mutex> lk(g_derived_m);
    const uint32_t m = g_derived_n.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < m; ++i) if (g_derived[i] == id) return;
    if (m < 16) { g_derived[m] = id; g_derived_n.store(m + 1, std::memory_order_release); }
}

// Resolve bindings at use time: a table bind may precede PSO/target changes.
void before_read_transition(GL* l, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (t_host_work || !na::observe_internal::Started() || !barriers) return;
    uint64_t depth = 0, color = 0;
    GetLiveSelection(&depth, &color);
    if (!color) return;
    constexpr UINT reads = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                           D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    for (UINT i = 0; i < count; ++i) {
        const auto& b = barriers[i];
        if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || b.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
            !(b.Transition.StateBefore & D3D12_RESOURCE_STATE_RENDER_TARGET) || !(b.Transition.StateAfter & reads) ||
            resource_id(b.Transition.pResource) != color) continue;
        uint32_t cs = 0, ds = 0;
        const bool scene_here = ListSceneSubresource(l, color, depth, &cs, &ds);
        // Whole-resource handoff is exact evidence even in a pure post list.
        // Keep that entry for submitted-scene placement; it cannot insert inline
        // without this recording's scene metadata. No subresource is guessed.
        if ((!scene_here && b.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) ||
            (scene_here && b.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && b.Transition.Subresource != cs)) continue;
        std::vector<ListState::StateNote> entry_states;
        // The callback runs BEFORE this entire barrier batch. Its first
        // transition for each selected subresource supplies the exact entry
        // state, even when depth was only read and prior GPU work is in flight.
        // Never use StateAfter here, nor the before-state of an END_ONLY half.
        if(scene_here)for (const auto selected : {std::pair<na_object_id, uint32_t>{color, cs}, {depth, ds}}) {
            for (UINT j = 0; j < count; ++j) {
                const auto& entry = barriers[j];
                if (entry.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) break;
                if (entry.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
                    resource_id(entry.Transition.pResource) != selected.first ||
                    (entry.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
                     entry.Transition.Subresource != selected.second)) continue;
                if (!(entry.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY))
                    entry_states.push_back({selected.first, selected.second, static_cast<uint32_t>(entry.Transition.StateBefore)});
                break;
            }
        }
        {
            std::shared_lock<RegistryLock> lock(g_m);
            na_object_id lid = 0;
            auto* ls = list_state_locked(l, &lid);
            if (!ls) return;
            std::lock_guard<std::mutex> bl(ls->bind_m);
            if (ls->states.size() + entry_states.size() <= 8192)
                ls->states.insert(ls->states.end(), entry_states.begin(), entry_states.end());
            else ls->evidence_complete = false;
            ls->insertion.Add({color, 0, UINT64_MAX, false, na::j2::Op::Barrier});
            ls->pending_entry = color;
            ++ls->entry_barrier;
        }
        if (auto cb = g_table_cb.load(std::memory_order_acquire)) { const CostScope c(kCostSceneReadCb); cb(l, &color, 1, true); }
        break; // our pass runs before the whole original barrier batch
    }
}

void before_texture_copy(GL* l, ID3D12Resource* dst, ID3D12Resource* src)
{
    if (t_host_work || !na::observe_internal::Started() || !dst || !src) return;
    uint64_t depth = 0, color = 0;
    GetLiveSelection(&depth, &color);
    const auto source = resource_id(src), destination = resource_id(dst);
    if (!color) return;
    // A real copy consumes or replaces the handoff before any shader operation.
    // Do not later label an unrelated draw as its first entry.
    if (source == color || destination == color) {
        with_list_state(l, [&](ListState& ls) {
            std::lock_guard<std::mutex> bl(ls.bind_m);
            ls.pending_entry = 0;
        });
    }
    const bool from_color = source == color;
    if (!from_color && !is_derived(source)) return;
    add_derived(destination); // lineage: the copy carries the scene on
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id lid = 0;
        auto* ls = list_state_locked(l, &lid);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        na::j2::InsertionEvent ev{color, destination, 0, false, from_color ? na::j2::Op::CopyRead : na::j2::Op::DerivedRead};
        resource_dims_locked(destination, &ev.dst_w, &ev.dst_h, &ev.dst_fmt);
        ev.color_srvs = from_color ? 1 : 0;
        ls->insertion.Add(ev);
    }
    if (from_color) if (auto cb = g_table_cb.load(std::memory_order_acquire)) { const CostScope c(kCostSceneReadCb); cb(l, &color, 1, true); }
}

void after_texture_copy(GL* l, ID3D12Resource* dst)
{
    if (t_host_work || !na::observe_internal::Started() || !dst) return;
    const auto destination = resource_id(dst);
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id lid = 0;
    auto* ls = list_state_locked(l, &lid);
    if (!ls) return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    ls->insertion.Add({destination, 0, 0, true, na::j2::Op::CopyWrite});
}

// The same tables, ranges and bound-heap test as the walk below, reading only the hot bits.
// False = the walk would find no SRV of the colour and no SRV of a copy of it.
template <typename Sig>
bool read_filter_needs_walk_locked(ListState& ls, const Sig& sig, bool compute, na_object_id color)
{
    if (!g_hot_ready.load(std::memory_order_acquire) || g_hot_color != color) return true;
    const auto& params = sig.root_params;
    const auto& ranges = sig.root_ranges;
    for (size_t p = 0; p < ls.args[compute].size() && p < params.size(); ++p) {
        const auto& arg = ls.args[compute][p];
        if (arg.type != 1 || params[p].param_type != NA_ROOT_TABLE) continue;
        uint32_t slot = 0;
        auto* heap = bound_heap_for_gpu_locked(ls, arg.value, &slot);
        if (!heap) continue;
        bool bound = false;
        for (uint32_t h = 0; h < ls.nheaps; ++h) bound |= heap->key == ls.heaps[h];
        if (!bound) continue;
        for (uint32_t r = 0; r < params[p].count && params[p].first_range + r < ranges.size(); ++r) {
            const auto& range = ranges[params[p].first_range + r];
            if (range.table_offset == NA_UNKNOWN_U32 || range.range_type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV) continue;
            if (any_hot(heap, uint64_t(slot) + range.table_offset, std::min<uint32_t>(range.num_descriptors, 64))) return true;
        }
    }
    return false;
}
thread_local RunNote t_run_note; // referee/dx12-draw-runs: what the look at this thread's current draw found
void before_shader_use(GL* l, bool compute, bool indirect=false)
{
    if (t_host_work || !na::observe_internal::Started()) return;
    uint64_t depth = 0, color = 0;
    GetLiveSelection(&depth, &color);
    if (!color) return;
    bool reads_color = false;
    na::j2::InsertionEvent entry;
    {
        CostScope lookup(kCostUseLookup);
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id lid = 0;
        auto* ls = list_state_locked(l, &lid);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        const Obj* current_pso = pso_obj_locked(*ls);
        if(indirect) {
            if(!current_pso || current_pso->created.size()<sizeof(na_ev_pipeline_created))return;
            const auto* pd=reinterpret_cast<const na_ev_pipeline_created*>(current_pso->created.data());
            compute=pd->pipeline_kind==NA_PIPELINE_COMPUTE || pd->stage_bytes[NA_STAGE_CS]!=0;
        }
        const Obj* sig_obj = root_sig_obj_locked(*ls, compute);
        if (!sig_obj) return;
        const Obj& sig = *sig_obj;
        if(ls->pending_entry==color) {
            ls->pending_entry=0;
            entry={color,compute?0:ls->cur_rt,current_pso?current_pso->id:0,false,
                indirect?(compute?na::j2::Op::IndirectComputeEntry:na::j2::Op::IndirectGraphicsEntry):
                         (compute?na::j2::Op::ComputeEntry:na::j2::Op::GraphicsEntry),sig.root_hash};
            resource_dims_locked(entry.destination,&entry.dst_w,&entry.dst_h,&entry.dst_fmt);
            entry.recording=ls->generation.load();entry.operation=ls->op_index.load()+1;entry.barrier=ls->entry_barrier;
            ls->insertion.SetEntryContext(entry);
            ls->insertion.Add(entry);
        }
        na_object_id destination = compute ? 0 : ls->cur_rt;
        uint8_t color_srvs = 0;
        na_object_id srv_ids[16] = {};
        uint32_t nsrv = 0;
        bool reads_derived = false;
        auto& cached=ls->shader_reads[compute];
        const uint64_t revision_now=g_operation_revision.load(); // before reading: a concurrent copy then invalidates
        lookup.Switch(kCostUseWalk);
        if(cached.valid&&cached.state_revision==ls->read_revision[compute]&&cached.registry_revision==revision_now&&cached.color==color){
            color_srvs=cached.color_srvs;reads_color=color_srvs!=0;nsrv=cached.count;
            std::copy_n(cached.srvs,nsrv,srv_ids);if(compute)destination=cached.uav;
        }else if(!read_filter_needs_walk_locked(*ls, sig, compute, color)){
            g_hot_skipped.fetch_add(1, std::memory_order_relaxed); // no bound SRV of the colour or a copy: nothing to record
            t_run_note.filter_skip = true;
        }else{
        g_hot_walked.fetch_add(1, std::memory_order_relaxed);
        const auto& params = sig.root_params;
        const auto& ranges = sig.root_ranges;
        for (size_t p = 0; p < ls->args[compute].size() && p < params.size(); ++p) {
            const auto& arg = ls->args[compute][p];
            if (arg.type != 1 || params[p].param_type != NA_ROOT_TABLE) continue;
            uint32_t slot = 0;
            auto* heap = bound_heap_for_gpu_locked(*ls,arg.value, &slot);
            if (!heap) continue;
            bool bound = false;
            for (uint32_t h = 0; h < ls->nheaps; ++h) bound |= heap->key == ls->heaps[h];
            if (!bound) continue;
            for (uint32_t r = 0; r < params[p].count && params[p].first_range + r < ranges.size(); ++r) {
                const auto& range = ranges[params[p].first_range + r];
                if (range.table_offset == NA_UNKNOWN_U32) continue;
                SlotShared stripe;
                for (uint32_t k = 0; k < std::min<uint32_t>(range.num_descriptors, 64); ++k) {
                    const uint64_t index = uint64_t(slot) + range.table_offset + k;
                    if (index >= heap->count) break;
                    stripe.lock(heap, index);
                    const auto& info = heap->info[static_cast<size_t>(index)];
                    if (range.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && info.kind == NA_DESC_SRV) {
                        if (info.resource == color) {
                            reads_color = true;
                            if (color_srvs < 255) ++color_srvs;
                        } else if (info.resource) {
                            if (nsrv < 16) srv_ids[nsrv++] = info.resource;
                        }
                    }
                    if (compute && !destination && range.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && info.kind == NA_DESC_UAV)
                        destination = info.resource;
                }
            }
        }
        cached.state_revision=ls->read_revision[compute];cached.registry_revision=revision_now;cached.color=color;
        cached.color_srvs=color_srvs;cached.count=nsrv;cached.uav=compute?destination:0;
        std::copy_n(srv_ids,nsrv,cached.srvs);cached.valid=true;
        }
        if (reads_color) {
            // Role-class inputs (only for the few draws that read the scene colour).
            na::j2::InsertionEvent ev{color, destination, reinterpret_cast<uint64_t>(ls->pso), false,
                                      compute ? na::j2::Op::ComputeRead : na::j2::Op::GraphicsRead,
                                      sig.root_hash};
            ev.color_srvs = color_srvs;
            resource_dims_locked(destination, &ev.dst_w, &ev.dst_h, &ev.dst_fmt);
            uint32_t cw = 0, ch = 0, cf = 0;
            if (resource_dims_locked(color, &cw, &ch, &cf))
                for (uint32_t si = 0; si < nsrv; ++si) {
                    uint32_t sw = 0, sh = 0, sf = 0;
                    if (resource_dims_locked(srv_ids[si], &sw, &sh, &sf) && sw == cw && sh == ch && ev.view_srvs < 255) ++ev.view_srvs;
                }
            ls->insertion.Add(ev);
        } else {
            reads_derived = is_derived_any(srv_ids, nsrv);
            if (reads_derived) // lineage only: the scene chain continues through a copy
                ls->insertion.Add({color, destination, reinterpret_cast<uint64_t>(ls->pso), false, na::j2::Op::DerivedRead});
        }
        t_run_note.reads = !entry.resource && !reads_color && !reads_derived && current_pso;
        t_run_note.pipeline = current_pso ? current_pso->id : 0;
    }
    const CostScope callbacks(kCostUseCallback);
    if(entry.resource)if(auto cb=g_entry_cb.load(std::memory_order_acquire))cb(l,entry);
    if (reads_color) if (auto cb = g_table_cb.load(std::memory_order_acquire)) { const CostScope c(kCostSceneReadCb); cb(l, &color, 1, compute); }
}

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
void mip_on_pso(GL* l, ID3D12PipelineState*& p)
{
    if (!g_mip_switched.load(std::memory_order_relaxed) || !p) return;
    bool fallback = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id lid = 0;
        ListState* ls = list_state_locked(l, &lid);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (ls->mip_level < 0) return;
        bool untwinned = false;
        ID3D12PipelineState* t = mip_swap_locked(ls->mip_level, ls->af_latched, p, true, &untwinned);
        if (untwinned) { ls->mip_level = -1; fallback = true; }
        else { if (t != p) ++ls->mip_pso_twin; else ++ls->mip_pso_game; p = t; }
    }
    if (fallback) {
        g_mip_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const HostWorkScope host;
        RestoreListState(l); // re-binds the game's own root signatures + arguments (latch now -1)
    }
}
void mip_on_rs(GL* l, ID3D12RootSignature*& r)
{
    if (!g_mip_switched.load(std::memory_order_relaxed) || !r) return;
    bool fallback = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id lid = 0;
        ListState* ls = list_state_locked(l, &lid);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (ls->mip_level < 0) return;
        bool untwinned = false;
        ID3D12RootSignature* t = mip_swap_locked(ls->mip_level, ls->af_latched, r, false, &untwinned);
        if (untwinned) { ls->mip_level = -1; fallback = true; } // r (the game's) is bound as is
        else { if (t != r) ++ls->mip_rs_twin; else ++ls->mip_rs_game; r = t; }
    }
    if (fallback) {
        // A pipeline twin may be bound: switch the whole recording to the game's objects
        // (as mip_on_pso does) before the game's root signature goes in.
        g_mip_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const HostWorkScope host;
        RestoreListState(l);
    }
}
void mip_on_reset(GL* l, ID3D12PipelineState*& p)
{
    if (!g_mip_switched.load(std::memory_order_relaxed)) return;
    const uint32_t v = g_var_live.load(std::memory_order_acquire);
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id lid = 0;
    ListState* ls = list_state_locked(l, &lid);
    if (!ls) return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    // The previous recording's binds into the totals (one add per counter per recording).
    if (ls->mip_pso_twin) g_mip_bound_pso_twin.fetch_add(std::exchange(ls->mip_pso_twin, 0u), std::memory_order_relaxed);
    if (ls->mip_pso_game) g_mip_bound_pso_game.fetch_add(std::exchange(ls->mip_pso_game, 0u), std::memory_order_relaxed);
    if (ls->mip_rs_twin) g_mip_bound_rs_twin.fetch_add(std::exchange(ls->mip_rs_twin, 0u), std::memory_order_relaxed);
    if (ls->mip_rs_game) g_mip_bound_rs_game.fetch_add(std::exchange(ls->mip_rs_game, 0u), std::memory_order_relaxed);
    ls->mip_level = static_cast<int8_t>(v ? var_level(v) : -1); // 0 = the game's own objects
    ls->af_latched = static_cast<int8_t>(var_af(v));
    if (ls->mip_level >= 0 && p) {
        bool untwinned = false;
        ID3D12PipelineState* t = mip_swap_locked(ls->mip_level, ls->af_latched, p, true, &untwinned);
        if (untwinned) ls->mip_level = -1; // nothing bound yet: simply record with the game's objects
        else { if (t != p) ++ls->mip_pso_twin; else ++ls->mip_pso_game; p = t; }
    }
}

// Thunk pools (variant registry, A48/A49): one detour per implementation variant.
constexpr uint32_t kThunks = 4;
std::atomic<void (*)(ID3D12GraphicsCommandList*)> g_reset_listener{nullptr};
bool g_reset_registered = false; // installation thread only
bool g_barriers_registered=false;
std::atomic<void (*)(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*)> g_barrier_listener{nullptr};
std::atomic<bool> g_full_list_tracking{false};
struct ShaderHooks { std::shared_ptr<ShaderOperationHook> lane[2]; };
// Like the existing live registry, do not run D3D12-owning destructors during
// static teardown. Registration changes happen on the control/setup worker.
auto& g_shader_hooks = *new std::shared_ptr<const ShaderHooks>();
std::mutex g_shader_hooks_m;
std::atomic<bool> g_shader_hooks_enabled{false};
// The same hooks for a reader that may not take a lock (referee/dx12-draw-runs); every set ever installed is kept.
std::atomic<const ShaderHooks*> g_shader_hooks_plain{nullptr};
struct TextureHooks { std::shared_ptr<TextureOperationHook> lane[2]; };
auto& g_texture_hooks = *new std::shared_ptr<const TextureHooks>();
std::mutex g_texture_hooks_m;
std::atomic<DepthClearListener> g_depth_clear_listener{nullptr};
// Depth reads: the game has just moved the twinned depth from "being written" to "readable by a
// shader" on this recording. The listener refreshes the twin here, AFTER the game's barrier, so
// every read the game records from now on sees the depth as it is at this point of the list.
void after_depth_readable(GL* l, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    ID3D12Resource* depth = g_dr_depth.load(std::memory_order_relaxed);
    if (!depth || t_host_work || !b) return;
    constexpr UINT shader = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // The depth plane's LAST transition of the batch decides (plane 0 or all planes; a split
    // barrier counts where it completes).
    const D3D12_RESOURCE_BARRIER* last = nullptr;
    for (UINT i = 0; i < n; ++i) {
        const auto& x = b[i];
        if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || x.Transition.pResource != depth ||
            (x.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) continue;
        if (x.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && x.Transition.Subresource != 0) continue;
        last = &x;
    }
    if (!last) return;
    const UINT before = last->Transition.StateBefore, after = last->Transition.StateAfter;
    if ((after & shader) && !(before & shader)) g_dr_readable.fetch_add(1, std::memory_order_relaxed);
    else if (!(after & shader)) g_dr_other.fetch_add(1, std::memory_order_relaxed);
    if (const auto listen = g_dr_listener.load(std::memory_order_acquire)) {
        HostWorkScope own;
        listen(l, depth, before, after, last->Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    }
}
// A recording that could only take a plain copy at its barrier asks to be called before its next
// draw or dispatch, when the game has bound everything a host draw must hand back.
void depth_pending_before(GL* l)
{
    if (const auto listen = g_dr_pending_listener.load(std::memory_order_acquire)) {
        HostWorkScope own;
        listen(l);
    } else t_dr_pending = nullptr;
}


void capture_raster_targets(GL* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets,
    BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    if (t_host_work) return;
    bool enabled = false;
    with_list_state(list, [&](ListState& ls) {
        std::lock_guard<std::mutex> bl(ls.bind_m); enabled = ls.raster_tracking; ls.raster_targets_known = false;
    });
    if (!enabled) return;
    if (count > 8 || (count && !targets)) return;
    if (g_operation_snapshots.load()) {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0; auto* ls = list_state_locked(list, &id);
        if (ls) {
            std::lock_guard<std::mutex> bl(ls->bind_m);
            ++ls->target_serial;ls->native_colors.clear(); ls->native_depth.reset();
            UINT stride = 0;
            if (count) { uint32_t slot = 0; if (auto* heap = heap_for_cpu_locked(targets[0].ptr, &slot)) stride = heap->increment; }
            for (UINT i = 0; i < count; ++i) {
                uint32_t slot = 0;
                const auto handle = contiguous ? targets[0].ptr + SIZE_T(i) * stride : targets[i].ptr;
                const auto* heap = heap_for_cpu_locked(handle, &slot);
                std::shared_ptr<const DescriptorDetails> det;
                if (heap) { const SlotShared stripe(heap, slot); det = heap->info[slot].details; }
                ls->native_colors.push_back(std::move(det));
            }
            if (depth) { uint32_t slot = 0; if (const auto* heap = heap_for_cpu_locked(depth->ptr, &slot)) { const SlotShared stripe(heap, slot); ls->native_depth = heap->info[slot].details; } }
        }
    }
    std::shared_ptr<Obj::Twins> storage;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        const auto found = g_objs.find(canon(list));
        if (found == g_objs.end() || !found->second.list) return;
        storage = found->second.twins;
    }
    // CPU-only descriptor storage, once per observed list. Use the existing
    // deferred child-object release path: releasing these from a list's private
    // retirement sentinel would re-enter D3D12 under its destruction lock.
    HostWorkScope own;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return;
    if (!storage) {
        auto candidate = std::make_shared<Obj::Twins>();
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rt, ds;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rt)))) return;
        hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&ds)))) return;
        candidate->obj[0] = rt.Detach(); candidate->obj[1] = ds.Detach();
        {
            std::unique_lock<RegistryLock> lock(g_m);
            const auto found = g_objs.find(canon(list));
            if (found == g_objs.end() || !found->second.list) return;
            if (!found->second.twins) found->second.twins = candidate;
            storage = found->second.twins;
        }
    }
    auto* rt = static_cast<ID3D12DescriptorHeap*>(storage->obj[0]);
    auto* ds = static_cast<ID3D12DescriptorHeap*>(storage->obj[1]);
    if (!rt || !ds) return;
    const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto dst = rt->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; ++i) {
        const auto src = contiguous ? D3D12_CPU_DESCRIPTOR_HANDLE{targets[0].ptr + SIZE_T(i) * stride} : targets[i];
        device->CopyDescriptorsSimple(1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        dst.ptr += stride;
    }
    if (depth) device->CopyDescriptorsSimple(1, ds->GetCPUDescriptorHandleForHeapStart(), *depth, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    with_list_state(list, [&](ListState& ls) {
        std::lock_guard<std::mutex> bl(ls.bind_m);
        ls.raster_rt_count = count; ls.raster_has_depth = depth != nullptr; ls.raster_targets_known = true;
    });
}
// ---- Viewport jitter (real sub-pixel samples) ------------------------------------------
// The game's camera block is only half the story in some games (SE5: our matrix write never
// moved the rasterised picture). Every D3D12 game sets its viewports, so the sample offset is
// applied there instead: a draw whose bound depth is the live scene depth and whose pipeline
// tests depth gets the game's viewports moved by (x, y) render pixels (+x right, +y down), the
// content moves with them, and DLSS is told exactly that value. Post passes (no scene depth,
// or depth test off: full-screen passes) keep the game's own viewports, so nothing is shifted
// twice. Packed: frame (low 32 bits, never 0) << 32 | x << 16 | y, x/y int16 in 1/16384 px (kVpjUnits).
std::atomic<uint64_t> g_vpj{0};
std::atomic<uint64_t> g_vpj_local_layers{0}, g_vpj_submitted_layers{0};
std::atomic<uint64_t> g_vpj_sets{0}, g_vpj_restores{0}, g_vpj_draws{0}, g_vpj_unknown{0};
thread_local bool t_vpj_self = false; // our own RSSetViewports: not a change of the game's
// VARIANT: jitter/shader-depth-readers (the DX12 side of native11's aligned shader-depth draws).
// A full-size R32_FLOAT colour target written first by depth-tested scene draws that took the
// sample is a depth-like layer. Lists record in parallel, so a reader can be recorded before the
// list that writes the layer this frame: a layer seen in this frame or the one before counts.
// The same rule moves both in every frame, so the reader's sample is the writer's.
struct VpjDepthLayer { na_object_id resource = 0, depth = 0; uint32_t frame = 0; };
std::mutex g_vpj_layer_m;
VpjDepthLayer g_vpj_layers[4];
std::atomic<uint32_t> g_vpj_layer_frame{0}; // newest frame a layer was written in; 0 = never (the hot-path gate)
// VARIANT: jitter/stationary-source-readers (2026-11-26): depth-like layers written while a sample is live
// by draws that kept the game's grid, and whole copies of them. A mesh whose shader reads one stays on that grid.
VpjDepthLayer g_vpj_still_layers[4]; // under g_vpj_layer_m
std::atomic<uint32_t> g_vpj_still_frame{0}; // newest frame a stationary layer was noted in; 0 = never (the gate)
std::atomic<uint64_t> g_vpj_left_stationary{0};
std::atomic<uint64_t> g_vpj_shader_depth{0};
std::atomic<uint64_t> g_vpj_shader_depth_refused[static_cast<size_t>(neural_alias::ShaderDepthRefusal::Count)]{};
// Counted over all its instances, as on DX11: a cloud of sprites or a field of grass is a mesh, however small one piece is.
constexpr uint64_t drawn_vertices(uint64_t each, uint64_t instances) { return each * (instances ? instances : 1); }
constexpr uint64_t kVpjFullScreenVertices = 6; // two triangles: more than this is a mesh
// VARIANT: referee/sample-locked-dropout
// Set by the Referee through SetStillMeshJitter while it tries or keeps its reaction to dropouts.
std::atomic<bool> g_vpj_still_meshes{false};
std::atomic<uint64_t> g_vpj_still_moved{0}, g_vpj_still_asks{0};
// VARIANT: jitter/scene-overlays (on) | jitter/depth-tested-only (off; chosen again by the Referee's dropout
// watch when pixels drop out after the move). core/temporal_jitter.hpp SceneOverlayTakesJitter.
std::atomic<bool> g_vpj_overlays{true};
std::atomic<uint64_t> g_vpj_overlay_moved{0};
// Untested scene meshes (scene depth bound, sample in force) that kept the game's grid, by why:
// another target than the scene colour, their own viewport, the rule switched off, after the hand-over.
std::atomic<uint64_t> g_vpj_left_other_target{0}, g_vpj_left_own_viewport{0}, g_vpj_left_rule_off{0}, g_vpj_left_after_handover{0};
std::atomic<uint64_t> g_vpj_left_total{0};
// Variant jitter/screen-pass-on-the-game-grid (the rule and its reason: native11/provider.cpp), the DX12 side.
std::atomic<bool> g_vpj_screen_pass_rule{true};
std::atomic<uint64_t> g_vpj_screen_pass_still{0}; // depth-tested passes of two triangles or fewer left on the game's grid
// VARIANT: referee/coverage-trial (core/referee_coverage.hpp): the classes the Referee moves onto the sample, the
// one on trial, and the pipeline signatures moved during the trial / put back by an earlier one.
std::atomic<uint32_t> g_cov_mask{0};
std::atomic<int> g_cov_trial{-1};
std::mutex g_cov_m;
std::unordered_set<uint64_t> g_cov_trial_sigs, g_cov_still_sigs; // under g_cov_m
uint64_t g_cov_decisions = 0;                                    // under g_cov_m
std::atomic<uint64_t> g_cov_moved{0}, g_cov_kept_still{0};
uint64_t g_cov_last_left[na::referee::kLeftClasses] = {};          // cumulative counts at the last LeftByClass
// VARIANT: referee/depth-reading-screen-pass (core/screen_depth_reader.hpp): full-screen passes that read the scene
// depth onto a side picture, left as the game drew them; the side pictures painted this frame; totals for the log.
std::atomic<uint64_t> g_side_left{0}, g_side_readers{0}, g_side_copy_backs{0}, g_side_real_depth{0}, g_side_on_sample{0};
std::mutex g_side_m;
na_object_id g_side_pictures[4] = {}; // under g_side_m
uint32_t g_side_pictures_frame = 0;   // under g_side_m
// The frame a side picture was last added for. Written after the picture: whoever reads "none for this frame" here and
// later finds the same value has missed no picture of it (referee/dx12-draw-runs reads it without the lock).
std::atomic<uint32_t> g_side_added_frame{~0u};
// The recording whose next draw (this one) reads the game's own depth at the Referee's ask (depth_reads gets the call).
thread_local GL* t_side_real_depth = nullptr;
inline uint32_t vpj_frame(uint64_t sample) { return static_cast<uint32_t>(sample >> 32); }
// this frame, the one before, or (a list still recording the frame before) the one after
inline bool vpj_layer_fresh(uint32_t frame, uint32_t layer_frame) { return layer_frame && frame - layer_frame + 1u <= 2u; }
// The scene draw that is about to take the sample writes ls.cur_rt first. Caller holds g_m and ls.bind_m.
void vpj_note_depth_layer_locked(ListState& ls, uint64_t sample, na_object_id depth)
{
    const uint32_t frame = vpj_frame(sample);
    const na_object_id rt = ls.cur_rt;
    if (!rt || !ls.cur_nrt || (ls.vpj_layer_seen_rt == rt && ls.vpj_layer_seen_frame == frame)) return;
    ls.vpj_layer_seen_rt = rt;
    ls.vpj_layer_seen_frame = frame;
    uint32_t w = 0, h = 0, fmt = 0, dw = 0, dh = 0, dfmt = 0;
    if (!resource_dims_locked(rt, &w, &h, &fmt) || fmt != DXGI_FORMAT_R32_FLOAT ||
        !resource_dims_locked(depth, &dw, &dh, &dfmt) || w != dw || h != dh) return;
    std::lock_guard<std::mutex> lock(g_vpj_layer_m);
    VpjDepthLayer* slot = &g_vpj_layers[0];
    for (auto& e : g_vpj_layers) {
        if (e.resource == rt) { slot = &e; break; }
        // otherwise the entry least worth keeping: a stale one first, then the oldest
        const bool stale = !vpj_layer_fresh(frame, e.frame), slot_stale = !vpj_layer_fresh(frame, slot->frame);
        if ((stale && !slot_stale) || (stale == slot_stale && e.frame < slot->frame)) slot = &e;
    }
    *slot = {rt, depth, frame};
    g_vpj_layer_frame.store(frame, std::memory_order_release);
}
// A draw that kept the game's grid while the sample `sample` is live writes ls.cur_rt: a full-size R32_FLOAT
// target becomes a stationary layer of this frame. A draw on the sample's grid writing it ends that.
void vpj_note_still_layer_locked(const ListState& ls, uint64_t sample, na_object_id depth, bool on_sample)
{
    const na_object_id rt = ls.cur_rt;
    if (!rt || !ls.cur_nrt || !depth) return;
    if (on_sample) {
        if (!g_vpj_still_frame.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(g_vpj_layer_m);
        for (auto& e : g_vpj_still_layers) if (e.resource == rt) e = {};
        return;
    }
    uint32_t w = 0, h = 0, fmt = 0, dw = 0, dh = 0, dfmt = 0;
    if (!resource_dims_locked(rt, &w, &h, &fmt) || fmt != DXGI_FORMAT_R32_FLOAT ||
        !resource_dims_locked(depth, &dw, &dh, &dfmt) || w != dw || h != dh) return;
    const uint32_t frame = vpj_frame(sample);
    std::lock_guard<std::mutex> lock(g_vpj_layer_m);
    for (auto& e : g_vpj_layers) if (e.resource == rt) e = {}; // drawn again on the game's grid: no longer a sampled layer
    VpjDepthLayer* slot = &g_vpj_still_layers[0];
    for (auto& e : g_vpj_still_layers) {
        if (e.resource == rt) { slot = &e; break; }
        if (e.frame < slot->frame) slot = &e;
    }
    *slot = {rt, depth, frame};
    g_vpj_still_frame.store(frame, std::memory_order_release);
}
void vpj_note_still_copy(na_object_id dst, na_object_id src)
{
    if (!dst || !g_vpj_still_frame.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_vpj_layer_m);
    VpjDepthLayer from{};
    for (const auto& e : g_vpj_still_layers) if (src && e.resource == src) from = e;
    for (auto& e : g_vpj_still_layers) if (e.resource == dst) e = {};
    if (!from.resource) return;
    VpjDepthLayer* slot = &g_vpj_still_layers[0];
    for (auto& e : g_vpj_still_layers) if (e.frame < slot->frame) slot = &e;
    *slot = {dst, from.depth, from.frame};
}
uint32_t vpj_still_fresh_layers(uint32_t frame, na_object_id depth, na_object_id out[4])
{
    if (!g_vpj_still_frame.load(std::memory_order_acquire)) return 0;
    uint32_t n = 0;
    std::lock_guard<std::mutex> lock(g_vpj_layer_m);
    for (const auto& e : g_vpj_still_layers)
        if (e.resource && e.depth == depth && e.frame == frame) out[n++] = e.resource;
    return n;
}
// The fresh layers of this scene depth that the list is not writing now. Returns how many; sets
// *written when a fresh layer is among the bound targets.
uint32_t vpj_fresh_layers(const ListState& ls, uint32_t frame, na_object_id depth, na_object_id out[4], bool* written)
{
    uint32_t n = 0;
    std::lock_guard<std::mutex> lock(g_vpj_layer_m);
    for (const auto& e : g_vpj_layers) {
        if (!e.resource || e.depth != depth || !vpj_layer_fresh(frame, e.frame)) continue;
        bool target = false;
        for (uint32_t i = 0; i < ls.cur_nrt && i < 8; ++i) target = target || ls.cur_rts[i] == e.resource;
        if (target) *written = true; else out[n++] = e.resource;
    }
    return n;
}
// Whether a graphics table bound for the coming draw holds a mip-0 R32_FLOAT view of one of
// `layers`. Remembered per recording until a texture table or the registry changes.
// Caller holds g_m and ls.bind_m.
// Whether the draw's graphics root tables hold a shader view of any of `ids` (any format).
bool vpj_reads_any_locked(ListState& ls, const na_object_id* ids, uint32_t count)
{
    const Obj* sig = root_sig_obj_locked(ls, 0);
    if (!sig) return false;
    const auto& params = sig->root_params;
    const auto& ranges = sig->root_ranges;
    for (size_t p = 0; p < ls.args[0].size() && p < params.size(); ++p) {
        const auto& arg = ls.args[0][p];
        if (arg.type != 1 || params[p].param_type != NA_ROOT_TABLE) continue;
        uint32_t slot = 0;
        auto* heap = bound_heap_for_gpu_locked(ls, arg.value, &slot);
        if (!heap) continue;
        for (uint32_t r = 0; r < params[p].count && params[p].first_range + r < ranges.size(); ++r) {
            const auto& range = ranges[params[p].first_range + r];
            if (range.table_offset == NA_UNKNOWN_U32 || range.range_type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV) continue;
            SlotShared stripe;
            for (uint32_t k = 0; k < std::min<uint32_t>(range.num_descriptors, 64); ++k) {
                const uint64_t index = uint64_t(slot) + range.table_offset + k;
                if (index >= heap->count) break;
                stripe.lock(heap, index);
                const auto& info = heap->info[static_cast<size_t>(index)];
                if (info.kind != NA_DESC_SRV) continue;
                for (uint32_t i = 0; i < count; ++i) if (ids[i] && info.resource == ids[i]) return true;
            }
        }
    }
    return false;
}
bool vpj_reads_layer_locked(ListState& ls, uint32_t frame, const na_object_id* layers, uint32_t count, bool use_cache = true)
{
    auto& cached = ls.vpj_layer_read;
    const uint64_t revision_now = g_operation_revision.load();
    if (use_cache && cached.valid && cached.state_revision == ls.read_revision[0] && cached.registry_revision == revision_now && cached.frame == frame &&
        cached.count == count && std::equal(layers, layers + count, cached.layers.begin()))
        return cached.reads;
    bool reads = false;
    if (const Obj* sig = root_sig_obj_locked(ls, 0)) {
        const auto& params = sig->root_params;
        const auto& ranges = sig->root_ranges;
        for (size_t p = 0; !reads && p < ls.args[0].size() && p < params.size(); ++p) {
            const auto& arg = ls.args[0][p];
            if (arg.type != 1 || params[p].param_type != NA_ROOT_TABLE) continue;
            uint32_t slot = 0;
            auto* heap = bound_heap_for_gpu_locked(ls, arg.value, &slot);
            if (!heap) continue;
            for (uint32_t r = 0; !reads && r < params[p].count && params[p].first_range + r < ranges.size(); ++r) {
                const auto& range = ranges[params[p].first_range + r];
                if (range.table_offset == NA_UNKNOWN_U32 || range.range_type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV) continue;
                SlotShared stripe;
                for (uint32_t k = 0; !reads && k < std::min<uint32_t>(range.num_descriptors, 64); ++k) {
                    const uint64_t index = uint64_t(slot) + range.table_offset + k;
                    if (index >= heap->count) break;
                    stripe.lock(heap, index);
                    const auto& info = heap->info[static_cast<size_t>(index)];
                    // A view made without a description takes the layer's own format and all its mips.
                    if (info.kind != NA_DESC_SRV || (info.format != DXGI_FORMAT_R32_FLOAT && info.format != NA_UNKNOWN_U32) ||
                        (info.first_sub != 0 && info.first_sub != NA_UNKNOWN_U32)) continue;
                    for (uint32_t i = 0; i < count; ++i) reads = reads || info.resource == layers[i];
                }
            }
        }
    }
    if (!use_cache) return reads; // another set of layers: the cached answer is the shader-depth rule's
    cached.state_revision = ls.read_revision[0];
    cached.registry_revision = revision_now;
    cached.frame = frame;
    cached.count = count;
    std::copy_n(layers, count, cached.layers.begin());
    cached.reads = reads;
    cached.valid = true;
    return reads;
}
// The game (or host work restoring the game's state) set viewports, or the list restarted:
// our offset copies are no longer bound.
void vpj_viewports_replaced(GL* l, bool reset)
{
    const bool vpj = g_vpj_ever.load(std::memory_order_relaxed) && !t_vpj_self;
    const bool coarse = reset && g_coarse_ever.load(std::memory_order_relaxed);
    if (!vpj && !coarse) return;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* ls = list_state_locked(l, &id);
    if (!ls) return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (coarse) ls->coarse_rate = 0; // Reset puts the shading rate back to one per pixel
    if (!vpj) return;
    ls->vpj_applied = false;
    if (reset) {
        if (ls->vpj_scene) g_vpj_recordings.fetch_sub(1, std::memory_order_release);
        ls->vpj_scene = 0; ls->vpj_depth = 0; ls->vpj_scene_draws = 0; ls->vpj_scene_border = 0.f; ls->vpj_scene_mixed = false;
    }
}
// The shading rate the draw that follows gets. Called under the recording's bind lock; the call to the
// driver happens after the locks are released (coarse_apply). *set stays -1 when nothing changes.
void coarse_decide(ListState& ls, uint32_t rate, int* set)
{
    if (rate) {
        g_coarse_draws.fetch_add(1, std::memory_order_relaxed);
        ls.comparison_epoch.store(0, std::memory_order_relaxed);
    }
    if (ls.coarse_rate == rate) return;
    ls.coarse_rate = rate;
    *set = static_cast<int>(rate);
}
void coarse_apply(GL* l, uint32_t rate)
{
    ID3D12GraphicsCommandList5* l5 = nullptr;
    if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l5))) || !l5) { g_coarse_unavailable.fetch_add(1, std::memory_order_relaxed); return; }
    {
        HostWorkScope own;
        l5->RSSetShadingRate(static_cast<D3D12_SHADING_RATE>(rate), nullptr);
    }
    l5->Release();
    (rate ? g_coarse_sets : g_coarse_restores).fetch_add(1, std::memory_order_relaxed);
}
std::atomic<bool> g_scene_corner_wanted{false}; // SetSceneCornerWanted
void vpj_before_draw_body(GL* l, uint64_t vertices, int* coarse_set);
void vpj_before_draw(GL* l, uint64_t vertices = 0)
{
    int coarse_set = -1;
    vpj_before_draw_body(l, vertices, &coarse_set);
    if (coarse_set >= 0) coarse_apply(l, static_cast<uint32_t>(coarse_set));
}
void vpj_before_draw_body(GL* l, uint64_t vertices, int* coarse_set)
{
    // Two readers of the same per-draw facts: viewport jitter, and (only while asked for) the depth
    // direction evidence. With the evidence off this is the viewport jitter's own early return.
    const bool evidence = g_de_on.load(std::memory_order_relaxed);
    const bool vpj = g_vpj_ever.load(std::memory_order_relaxed);
    const uint64_t cur = vpj ? g_vpj.load(std::memory_order_acquire) : 0;
    const bool moving = vpj && (cur || g_vpj_recordings.load(std::memory_order_acquire));
    const bool coarse_ever = g_coarse_ever.load(std::memory_order_relaxed);
    const uint32_t coarse_rate = coarse_ever ? g_coarse.load(std::memory_order_relaxed) : 0;
    const bool corner = g_scene_corner_wanted.load(std::memory_order_relaxed);
    if (!moving && !evidence && !coarse_ever && !corner) { t_run_note.viewport = true; return; }
    D3D12_VIEWPORT v[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT n = 0;
    {
        uint64_t sel_depth = 0, sel_color = 0;
        GetLiveSelection(&sel_depth, &sel_color);
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        auto* ls = list_state_locked(l, &id);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        // A Present on another thread must not change half a scene recording's
        // sample. The first eligible draw owns it until this list is Reset.
        const na_ev_pipeline_created* pc = sel_depth && ls->cur_ds == sel_depth ? pso_created_locked(*ls) : nullptr;
        if (corner && pc && pc->depth_enable == 1 && ls->raster_viewports_known && ls->raster_viewport_count == 1) {
            // A draw written down after this one (referee/dx12-draw-runs) has the same viewport: the note stands for it.
            ls->scene_corner[0] = ls->raster_viewports[0].TopLeftX;
            ls->scene_corner[1] = ls->raster_viewports[0].TopLeftY;
            ls->scene_corner_of = ls->generation.load() + 1;
        }
        if (evidence && pc && pc->depth_enable == 1 && pc->depth_write == 1) {
            ls->de.write(sel_depth, pc->depth_func);
            t_run_note.depth_write = true;
            t_run_note.depth_func = pc->depth_func;
        }
        if (!moving) { // counted only: no viewport of the game's is touched
            // Coarse shading without viewport jitter (the sample rides in the camera): the same draws,
            // the selected scene depth bound and tested.
            if (coarse_ever) coarse_decide(*ls, coarse_rate && pc && pc->depth_enable == 1 ? coarse_rate : 0, coarse_set);
            t_run_note.viewport = !coarse_rate && !ls->coarse_rate; // no level shades in blocks now, and nothing is left to hand back
            return;
        }
        const uint64_t sample=ls->vpj_scene&&ls->vpj_depth==sel_depth?ls->vpj_scene:cur;
        bool tests_depth = pc && pc->depth_enable == 1;
        // referee/dx12-draw-runs: only a draw none of the special rules below looked at repeats.
        // A draw of two triangles or fewer that tests the scene depth (a sprite, a leaf, a decal) is one of them too, as
        // long as it cannot be the pass that copies a side picture back: none was painted this frame, or it draws elsewhere.
        const bool small_is_plain = tests_depth && (!sel_color || ls->cur_rt != sel_color ||
                                                    g_side_added_frame.load(std::memory_order_acquire) != vpj_frame(sample));
        // VARIANT: jitter/screen-pass-on-the-game-grid (the rule and its reason: native11/provider.cpp): a pass of two
        // triangles or fewer that tests the scene depth without writing it, and reads that depth in its shader, reads the
        // scene's pictures pixel for pixel. The read is what tells it from a small mesh such as a pane of glass.
        const bool may_be_screen_pass = sample && tests_depth && pc->depth_write == 0 && g_vpj_screen_pass_rule.load(std::memory_order_relaxed);
        const bool screen_pass = may_be_screen_pass && vertices && vertices <= kVpjFullScreenVertices && vpj_reads_any_locked(*ls, &sel_depth, 1);
        if (screen_pass) g_vpj_screen_pass_still.fetch_add(1, std::memory_order_relaxed);
        // (Once a level had shaded in blocks, no draw repeated for the rest of the run, also back at DLAA.)
        const bool plain = !coarse_rate && !ls->coarse_rate && !screen_pass &&
                           (!pc || !sample || (tests_depth && (small_is_plain || vertices > kVpjFullScreenVertices)));
        // What a mesh found says nothing about a small draw that this rule asks about; what such a draw found holds for both.
        t_run_note.mesh_only = pc && sample && (!small_is_plain || (may_be_screen_pass && !(vertices && vertices <= kVpjFullScreenVertices)));
        // VARIANT: jitter/shader-depth-readers
        // A mesh with the hardware test off that compares against a sampled depth layer in its
        // shader is scene geometry on that layer's grid. Looked at only once a layer exists.
        const bool untested_mesh = sample && pc && !tests_depth && vertices > kVpjFullScreenVertices;
        const auto scene_viewport = [&] {
            uint32_t dw = 0, dh = 0, dfmt = 0;
            return ls->raster_viewports_known && ls->raster_viewport_count == 1 &&
                ls->raster_viewports[0].TopLeftX == 0.f && ls->raster_viewports[0].TopLeftY == 0.f &&
                resource_dims_locked(sel_depth, &dw, &dh, &dfmt) &&
                ls->raster_viewports[0].Width == static_cast<float>(dw) && ls->raster_viewports[0].Height == static_cast<float>(dh);
        };
        if (untested_mesh && vpj_layer_fresh(vpj_frame(sample), g_vpj_layer_frame.load(std::memory_order_acquire))) {
            neural_alias::ShaderDepthReader reader;
            reader.active = reader.scene_depth_bound = reader.mesh = true;
            reader.several_targets = ls->cur_nrt > 1;
            reader.scene_viewport = scene_viewport();
            na_object_id layers[4] = {};
            const uint32_t fresh = vpj_fresh_layers(*ls, vpj_frame(sample), sel_depth, layers, &reader.writes_layer);
            reader.layer_took_sample = fresh != 0 || reader.writes_layer;
            reader.reads_layer = fresh && reader.several_targets && reader.scene_viewport && !reader.writes_layer &&
                                 vpj_reads_layer_locked(*ls, vpj_frame(sample), layers, fresh);
            if (neural_alias::ShaderDepthReaderTakesJitter(reader)) {
                tests_depth = true; // from here on it is a scene draw like the ones that wrote the layer
                g_vpj_shader_depth.fetch_add(1, std::memory_order_relaxed);
            } else {
                g_vpj_shader_depth_refused[static_cast<size_t>(neural_alias::ShaderDepthReaderRefusal(reader))].fetch_add(1, std::memory_order_relaxed);
            }
        }
        // VARIANT: referee/sample-locked-dropout
        // The Referee saw pixels drop out on some samples: while it asks, a scene mesh no fixed rule
        // moved takes the full sample as well. The resolve proof below still stops it after the scene.
        bool still_mesh = false;
        if (untested_mesh && !tests_depth && g_vpj_still_meshes.load(std::memory_order_relaxed)) {
            neural_alias::StillMesh mesh;
            mesh.asked = mesh.active = mesh.scene_depth_bound = mesh.mesh = true;
            mesh.scene_viewport = scene_viewport();
            still_mesh = neural_alias::StillMeshTakesJitter(mesh);
            if (still_mesh) tests_depth = true;
        }
        // VARIANT: jitter/scene-overlays: An untested mesh drawn into the scene's own colour picture through the
        // scene viewport, while the sample is in force, is scene content over the terrain: it takes the sample.
        // The hand-over proof below (after_resolve) still keeps anything composited after the scene on its grid.
        bool overlay = false;
        if (untested_mesh && !tests_depth) {
            neural_alias::SceneOverlay o;
            o.enabled = g_vpj_overlays.load(std::memory_order_relaxed);
            o.active = o.scene_depth_bound = o.mesh = true;
            o.scene_colour = sel_color && ls->cur_rt == sel_color;
            o.scene_viewport = scene_viewport();
            // VARIANT: jitter/stationary-source-readers: a reader of a layer drawn on the game's grid stays on it.
            if (o.scene_colour && o.scene_viewport) {
                na_object_id still[4] = {};
                const uint32_t sn = vpj_still_fresh_layers(vpj_frame(sample), sel_depth, still);
                o.reads_stationary_layer = sn && vpj_reads_layer_locked(*ls, vpj_frame(sample), still, sn, false);
            }
            overlay = neural_alias::SceneOverlayTakesJitter(o);
            if (!overlay) {
                // VARIANT: referee/coverage-trial: a class the Referee moves onto the sample, pipeline by pipeline.
                using L = na::referee::LeftClass;
                const L cls = !o.scene_colour ? L::OtherTarget : !o.scene_viewport ? L::OwnViewport
                            : o.reads_stationary_layer ? L::StationarySource : L::RuleOff;
                if ((g_cov_mask.load(std::memory_order_acquire) >> unsigned(cls)) & 1u) {
                    const uint64_t sig = (reinterpret_cast<uintptr_t>(pso_obj_locked(*ls)) * 1099511628211ull) ^ unsigned(cls);
                    std::lock_guard<std::mutex> cov_lock(g_cov_m);
                    if (g_cov_still_sigs.count(sig)) g_cov_kept_still.fetch_add(1, std::memory_order_relaxed);
                    else {
                        if (g_cov_trial.load(std::memory_order_relaxed) == int(cls)) g_cov_trial_sigs.insert(sig);
                        g_cov_moved.fetch_add(1, std::memory_order_relaxed);
                        overlay = true;
                    }
                }
            }
            if (overlay) tests_depth = true;
            else {
                g_vpj_left_total.fetch_add(1, std::memory_order_relaxed);
                (!o.scene_colour ? g_vpj_left_other_target : !o.scene_viewport ? g_vpj_left_own_viewport
                 : o.reads_stationary_layer ? g_vpj_left_stationary : g_vpj_left_rule_off).fetch_add(1, std::memory_order_relaxed);
            }
        }
        // VARIANT: referee/depth-reading-screen-pass (core/screen_depth_reader.hpp; DX11: native11/provider.cpp): a
        // full-screen pass with no scene depth tested that reads the scene depth onto a side picture, and the pass that
        // copies that picture back into the scene colour. The Referee's two classes: the game's real depth, or the sample.
        bool side_on_sample = false;
        if (sample && pc && vertices && vertices <= kVpjFullScreenVertices && ls->cur_rt && ls->cur_nrt == 1) {
            const uint32_t frame = vpj_frame(sample);
            na_object_id side[4] = {};
            {
                std::lock_guard<std::mutex> sl(g_side_m);
                if (g_side_pictures_frame != frame) { g_side_pictures_frame = frame; for (auto& p : g_side_pictures) p = 0; }
                std::copy_n(g_side_pictures, 4, side);
            }
            uint32_t dw = 0, dh = 0, df = 0, tw = 0, th = 0, tf = 0;
            na::referee::ScreenDepthReader r;
            r.sample_live = r.screen_pass = r.has_target = true;
            r.tests_scene_depth = sel_depth && ls->cur_ds == sel_depth && pc->depth_enable == 1;
            r.writes_scene_colour = sel_color && ls->cur_rt == sel_color;
            r.scene_size = resource_dims_locked(sel_depth, &dw, &dh, &df) && resource_dims_locked(ls->cur_rt, &tw, &th, &tf) && dw == tw && dh == th;
            r.reads_scene_depth = !r.tests_scene_depth && !r.writes_scene_colour && r.scene_size && vpj_reads_any_locked(*ls, &sel_depth, 1);
            const bool reader = na::referee::IsSideDepthReader(r);
            bool copy_back = false;
            if (!reader && r.writes_scene_colour && side[0]) {
                na::referee::SideCopyBack cb;
                cb.sample_live = cb.screen_pass = cb.writes_scene_colour = true;
                cb.reads_side_picture = vpj_reads_any_locked(*ls, side, 4);
                copy_back = na::referee::IsSideCopyBack(cb);
            }
            if (reader) {
                std::lock_guard<std::mutex> sl(g_side_m);
                bool known = false;
                for (const auto p : g_side_pictures) known = known || p == ls->cur_rt;
                for (auto& p : g_side_pictures) if (!known && !p) {
                    p = ls->cur_rt;
                    known = true;
                    g_side_added_frame.store(frame, std::memory_order_release);
                }
            }
            if (reader || copy_back) {
                using L = na::referee::LeftClass;
                const uint32_t mask = g_cov_mask.load(std::memory_order_acquire);
                const int trial = g_cov_trial.load(std::memory_order_relaxed);
                bool real = (mask >> unsigned(L::DepthReaderRealDepth)) & 1u, on = (mask >> unsigned(L::DepthReaderOnSample)) & 1u;
                const auto still = [&](L cls) {
                    const uint64_t sig = (reinterpret_cast<uintptr_t>(pso_obj_locked(*ls)) * 1099511628211ull) ^ (0x40u + unsigned(cls));
                    std::lock_guard<std::mutex> cov_lock(g_cov_m);
                    if (g_cov_still_sigs.count(sig)) { g_cov_kept_still.fetch_add(1, std::memory_order_relaxed); return true; }
                    if (trial == int(cls)) g_cov_trial_sigs.insert(sig);
                    return false;
                };
                if (real && still(L::DepthReaderRealDepth)) real = false;
                if (on && still(L::DepthReaderOnSample)) on = false;
                const auto act = na::referee::SideReaderActs(real, on, copy_back);
                side_on_sample = act.on_sample;
                if (act.on_sample) {
                    g_cov_moved.fetch_add(1, std::memory_order_relaxed);
                    g_side_on_sample.fetch_add(1, std::memory_order_relaxed);
                } else if (reader) {
                    g_side_left.fetch_add(1, std::memory_order_relaxed);
                }
                if (act.real_depth) { t_side_real_depth = l; g_side_real_depth.fetch_add(1, std::memory_order_relaxed); }
                (reader ? g_side_readers : g_side_copy_backs).fetch_add(1, std::memory_order_relaxed);
            }
        }
        bool after_resolve = false;
        bool want = neural_alias::SceneDrawTakesJitter(sample != 0, ls->cur_ds, sel_depth, tests_depth, false);
        // A pipeline with the test off writes no depth, whatever its write mask says.
        if (want && ls->cur_nrt == 1 && (pc->depth_write == 0 || pc->depth_enable != 1)) {
            // A depth test also belongs to glass, particles and other compositing draws.
            // Once the scene is reconstructed, their colour is on the display pixel grid.
            const auto matches = [&](const ResolvedRaster& r) {
                return r.sample == sample && r.color == sel_color && r.depth == sel_depth &&
                       r.depth_sub == ls->cur_ds_sub;
            };
            const auto destination = [&](const ResolvedRaster& r) {
                return r.destination && ls->cur_rt == r.destination && ls->cur_rt_sub == r.destination_sub;
            };
            const auto& local = ls->vpj_resolved;
            if (matches(local) && ((ls->cur_rt == local.color && ls->cur_rt_sub == local.color_sub) || destination(local))) {
                after_resolve = true;
                if (!ls->vpj_counted_local) {
                    ls->vpj_counted_local = true;
                    g_vpj_local_layers.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (sample == cur && matches(g_vpj_submitted) && destination(g_vpj_submitted) &&
                       !ls->vpj_discarded && ls->vpj_cleared_depth != sel_depth && ls->cleared.size() < 64 &&
                       pso_obj_locked(*ls)->blend_class == 2 &&
                       std::find(ls->cleared.begin(), ls->cleared.end(), ls->cur_rt) == ls->cleared.end()) {
                // A separate list loading/blending into the submitted consumer's exact view.
                // A different phase, a replacement blend or a cleared target has no such proof.
                after_resolve = true;
                if (!ls->vpj_counted_submitted) {
                    ls->vpj_counted_submitted = true;
                    g_vpj_submitted_layers.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        want = neural_alias::SceneDrawTakesJitter(sample != 0, ls->cur_ds, sel_depth, tests_depth, after_resolve) || side_on_sample;
        if (screen_pass && !side_on_sample) want = false; // stays on the game's own viewport, shaded per pixel
        // The draws that take the scene's sample are the draws shaded coarse: one rule for both. (Build
        // fb0d69cd also shaded the full-screen passes of the scene's list in blocks: it found about five
        // draws a frame, changed no frame rate, and the tester's picture broke. Removed.)
        if (coarse_ever) coarse_decide(*ls, want ? coarse_rate : 0, coarse_set);
        const bool unknown_viewport = want && !(ls->raster_viewports_known && ls->raster_viewport_count);
        if (unknown_viewport) { g_vpj_unknown.fetch_add(1, std::memory_order_relaxed); want = false; }
        if (overlay && !want) { g_vpj_left_total.fetch_add(1, std::memory_order_relaxed); g_vpj_left_after_handover.fetch_add(1, std::memory_order_relaxed); }
        if (sample) vpj_note_still_layer_locked(*ls, sample, sel_depth, want); // VARIANT: jitter/stationary-source-readers
        if (want) {
            if (still_mesh) g_vpj_still_moved.fetch_add(1, std::memory_order_relaxed);
            if (overlay) g_vpj_overlay_moved.fetch_add(1, std::memory_order_relaxed);
            if (pc && pc->depth_enable == 1) vpj_note_depth_layer_locked(*ls, sample, sel_depth);
            const bool first_pin = !ls->vpj_scene || ls->vpj_depth != sel_depth;
            if (!ls->vpj_scene) g_vpj_recordings.fetch_add(1, std::memory_order_release);
            if (first_pin) { ls->vpj_scene_draws = 0; ls->vpj_scene_border = 0.f; ls->vpj_scene_mixed = false; }
            ++ls->vpj_scene_draws;
            ls->vpj_scene = sample;
            ls->vpj_depth=sel_depth;
            g_vpj_draws.fetch_add(1, std::memory_order_relaxed);
            if (!first_pin && ls->vpj_applied && ls->vpj_value == sample) { t_run_note.viewport = t_run_note.scene = plain; return; }
            const float dx = vpj_axis(sample, 16), dy = vpj_axis(sample, 0);
            n = ls->raster_viewport_count;
            std::copy_n(ls->raster_viewports, n, v);
            // A translation can truncate the hardware viewport's coverage, leaving a
            // row or column of clear pixels. Give a full-depth scene viewport a border
            // on each side as wide as the largest offset the sample can have: half a
            // pixel for DLAA, more when the sample spans a shading block (with half a
            // pixel there, the first column and row had no scene on a quarter of the
            // frames). A recording keeps the border of its first scene draw.
            // The depth attachment and original scissor still clip writes,
            // and the centred expansion keeps the declared jitter unchanged.
            uint32_t width = 0, height = 0, format = 0;
            float border = 0.f;
            if (n == 1 && v[0].TopLeftX == 0.f && v[0].TopLeftY == 0.f &&
                ls->cur_ds_sub == 0 && resource_dims_locked(sel_depth, &width, &height, &format) &&
                v[0].Width == static_cast<float>(width) && v[0].Height == static_cast<float>(height)) {
                border = !first_pin && ls->vpj_scene_border > 0.f ? ls->vpj_scene_border : g_vpj_border.load(std::memory_order_relaxed);
                v[0].TopLeftX -= border;
                v[0].TopLeftY -= border;
                v[0].Width += 2.f * border;
                v[0].Height += 2.f * border;
            }
            if (!first_pin && ls->vpj_scene_border != border) ls->vpj_scene_mixed = true;
            ls->vpj_scene_border = (std::max)(border, ls->vpj_scene_border);
            {
                std::lock_guard<std::mutex> pin(g_vpj_pinned_m);
                if (g_vpj_pinned.depth != sel_depth || g_vpj_pinned.viewport.packed != sample)
                    g_vpj_pinned = {sel_depth, {}};
                g_vpj_pinned.viewport.packed = sample;
                g_vpj_pinned.viewport.border = (std::max)(ls->vpj_scene_border, g_vpj_pinned.viewport.border);
            }
            for (UINT i = 0; i < n; ++i) {
                v[i].TopLeftX += dx;
                v[i].TopLeftY += dy;
            }
            ls->vpj_applied = true; ls->vpj_value = sample;
            ++ls->viewport_serial; // actual driver viewport changed outside the game shadow
            g_vpj_sets.fetch_add(1, std::memory_order_relaxed);
        } else {
            if (!ls->vpj_applied) { t_run_note.viewport = plain && !unknown_viewport; return; }
            ls->vpj_applied = false;
            if (!ls->raster_viewports_known) return; // nothing known to hand back (the game sets its own before relying on them)
            ++ls->viewport_serial;
            n = ls->raster_viewport_count;
            std::copy_n(ls->raster_viewports, n, v);
            g_vpj_restores.fetch_add(1, std::memory_order_relaxed);
        }
    }
    HostWorkScope own;
    t_vpj_self = true;
    l->RSSetViewports(n, n ? v : nullptr);
    t_vpj_self = false;
}
uint64_t rp_mix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); return h; }
// ---- Draw replay (2026-11-06, SE5 sweatshirt smear; the TOX2-recomp idea in DX12): right after a
// scene draw (live scene depth, depth test and write, triangle list, vertex shader only), the same
// draw runs again with a stream-output twin of its pipeline (no pixel shader, nothing rasterised)
// that writes every expanded vertex's clip position (SV_Position) into this frame's slot. J2 matches
// each draw to its twin of the frame before and rasterises the difference: exact per-object motion
// (skinned characters too), the data a game with DLSS built in hands NVIDIA. Generic: no game data.
// Slot layout: kRpCounters filled-size counters (16 bytes each), then float4 positions.
constexpr uint32_t kRpSlots = 3, kRpCounters = 8192, kRpBlock = 256; // counters zeroed per list, a block at a time
// The team: a writer list that is closed but not reset can execute
// again and rewrite a reused slot's positions (any range, not only its own
// stamp). A slot is reused only once every writer list is reset (Retired) AND
// done on the GPU. SE5 keeps lists for several frames, so slots are added on
// demand up to kRpMaxSlots (48 MB each) instead of waiting (3 fixed slots
// waiting on retirement gave not_ready 39.6M on 4c5b2d9).
constexpr uint32_t kRpMaxSlots = 8;
constexpr uint64_t kRpCounterBytes = uint64_t(kRpCounters) * 16, kRpBytes = 48ull << 20;
// 2026-11-07 (98d13f1 run: segments 6724, pending 6723, fed 0): J2 records its
// list before SE5 submits the geometry lists, so "already submitted" is never
// true at record time. What matters is GPU order. Each writer segment stamps a
// unique token into g_rp_stamps at the end of its list (WriteBufferImmediate,
// MARKER_OUT: after all its stream-output writes). J2 may then use a segment
// that is not submitted yet: the replay shader checks the stamp per draw and
// draws nothing for a segment whose list has not run before it on the GPU.
constexpr uint32_t kRpMaxSegs = 64;
struct SoTwin {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs, replay_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    uint8_t state = 0; // 0 queued, 1 built, 2 failed, 3 the shader may write (SoEntry::may_write): never run twice
};
struct SoEntry {
    std::shared_ptr<const VariantRecipe> recipe;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs; // the game's root signature of the pipeline
    uint64_t vs_hash = 0;
    bool may_write = false; // its root signature shows the vertex shader something to write to: the shader itself is read before a twin is made
    std::vector<SoTwin> twins; // by the root signature bound with it (the game's or a sampler twin)
};
std::mutex g_so_m;
std::condition_variable g_so_cv;
std::unordered_map<const void*, std::shared_ptr<SoEntry>>& g_so = *new std::unordered_map<const void*, std::shared_ptr<SoEntry>>();
std::deque<std::pair<std::shared_ptr<SoEntry>, ID3D12RootSignature*>>& g_so_queue = *new std::deque<std::pair<std::shared_ptr<SoEntry>, ID3D12RootSignature*>>();
bool g_so_worker = false;
Microsoft::WRL::ComPtr<ID3D12Device>& g_rp_device = *new Microsoft::WRL::ComPtr<ID3D12Device>();
Microsoft::WRL::ComPtr<ID3D12Resource>& g_rp_zeros = *new Microsoft::WRL::ComPtr<ID3D12Resource>();
Microsoft::WRL::ComPtr<ID3D12Resource>& g_rp_stamps = *new Microsoft::WRL::ComPtr<ID3D12Resource>(); // uint per (slot, segment), COMMON between uses
std::atomic<uint32_t> g_rp_token{0};
std::atomic<bool> g_rp_bufs_ok{false};
std::atomic<uint64_t> g_rp_frame{0};
std::atomic<ReplayRetain> g_rp_retain{nullptr};
std::mutex g_replay_slots_m;
struct RpSlot {
    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    // 2026-11-07 (f905099 run: take_other_list=12792): SE5 draws its geometry on
    // other command lists than the one J2 records on. A frame's slot therefore
    // holds one segment per writing list recording, each with its own counter
    // blocks (zeroed inside that list) and its own lease.
    struct Seg {
        std::shared_ptr<ReplayUse> writer;
        uint64_t list_id = 0, recording = 0;
        uint32_t block_end = 0, next_counter = 0;
        bool stream_out = false; // the buffer is in STREAM_OUT in this list (leaves to COMMON at Close)
        uint32_t stamp_index = 0, token = 0; // token written to g_rp_stamps[stamp_index] at this list's Close
        bool stampable = false, stamped = false;
        std::vector<ReplayRecord> draws;
    };
    std::shared_ptr<ReplayUse> reader;
    uint64_t frame = 0, verts = 0;
    uint32_t counters = 0;
    bool sealed = false;
    float border = 0.f;
    float held[2] = {0.f, 0.f}; // the game's own sample shift inside the positions (ReplayFrame::cur_held)
    std::vector<Seg> segs;
    bool Free() const {
        if (reader && !reader->Completed()) return false;
        for (const auto& x : segs) if (x.writer && !x.writer->Completed()) return false;
        return true;
    }
    bool Unretired() const {
        for (const auto& x : segs) if (x.writer && !x.writer->Retired()) return true;
        return false;
    }
};
RpSlot& rp_slot(uint32_t i) { static RpSlot* s = new RpSlot[kRpMaxSlots]; return s[i]; }
uint32_t g_rp_slots = 0; // slots with a buffer (under g_replay_slots_m)
RpSlot* rp_find(uint64_t frame)
{
    for (uint32_t i = 0; i < g_rp_slots; ++i) if (rp_slot(i).frame == frame && rp_slot(i).buf) return &rp_slot(i);
    return nullptr;
}
std::atomic<uint64_t> g_rp_stat[40]; // see DrawReplayStats
enum : uint32_t { kRpReplayed, kRpVerts, kRpNoTwin, kRpBuilding, kRpFailedTwin, kRpOverflow, kRpTopology, kRpStages, kRpUntwinned,
                  kRpNoRecipe, kRpNotReady, kRpBuilt, kRpBuildFailed, kRpNoted, kRpHashMismatch, kRpOtherList,
                  kRpTakeUnclaimed, kRpTakeOtherList, kRpTakeSealed, kRpTaken, kRpSegments, kRpPendingSegs,
                  kRpPendingStamped, kRpStamps, kRpReuseUnretired, kRpSlotsMade,
                  kRpNotSampled, kRpDrawTooLarge, kRpFrameFull, kRpMoverDraws, kRpMoverVerts, kRpMoverLeftOut, kRpProbeVerts, kRpCopies, kRpStatCount };
static_assert(kRpStatCount <= 40, "g_rp_stat size");
void rp_count(uint32_t k, uint64_t n = 1) { g_rp_stat[k].fetch_add(n, std::memory_order_relaxed); }
// The vertex budget (core/replay_budget.hpp): which draws of a frame are replayed. The frame state
// is under g_replay_slots_m; g_rp_full_frame lets every later draw of a full frame leave at the door.
std::atomic<uint64_t> g_rp_budget{0}, g_rp_full_frame{0};
std::atomic<uint32_t> g_rp_threshold_seen{na::replay_budget::kFull};
constexpr uint32_t kRpRotateFrames = 240;
// VARIANT: replay/movers-first (core/replay_movers.hpp). Known movers are replayed first, up to the
// whole budget; every other draw is tried in turn on budget / kRpProbeShare vertices a frame, the
// same draws for kRpProbeFrames frames (a draw needs three moving frames in a row of pairs to be
// learned), then the next slice. The table and the frame state are under g_replay_slots_m.
constexpr uint32_t kRpProbeShare = 4, kRpProbeFrames = 24;
std::atomic<bool> g_rp_movers_on{false};
na::replay_movers::Table g_rp_table;
na::replay_copies::Table g_rp_copies; // under g_replay_slots_m
na::replay_copies::Settled g_rp_settled; // written under it
std::atomic<uint64_t> g_rp_movers{0}, g_rp_suspects{0}, g_rp_promoted{0}, g_rp_let_go{0}, g_rp_reports{0};
uint64_t g_rp_learn_clock = 0; // reports are dated by their order (under g_replay_slots_m)
na::replay_budget::FrameBudget g_rpb; // core/replay_budget.hpp Choose (the native DX11 producer keeps its own)
// 83b0749/8cc8cb6 runs: noted=240 built=0 twin_queued=0 no_recipe=0, so every draw
// stopped at a gate before the recipe lookup without a count. Each gate is counted.
enum : uint32_t { kGateNotDirect, kGateNoRetain, kGateNoDepth, kGateNoList, kGateOtherDepth, kGateRenderPass, kGateState, kGateBundle, kGatePredicate, kGateStreamOut,
                  kGateRecording, kGateNoPipeline, kGateNoDepthWrite, kGateMsaa, kGateViewport, kGateRootMismatch,
                  kGateRootUnknown, kGateDirectHeap, kGateVsUav, kGateNoVertexBuffer, kGateDepthMatched,
                  kGateViewportNone, kGateViewportOffset, kGateViewportDepthRange, kGateViewportSize, // the four in ViewportUse's order
                  kGateStrip, kGatePatches, kGateCount };
std::atomic<uint64_t> g_rp_gate[kGateCount];
void rp_gate(uint32_t k) { g_rp_gate[k].fetch_add(1, std::memory_order_relaxed); }
std::atomic<uint64_t> g_rp_left_vertices{0}; // of the draws left out without the lock: they were offered, and go to g_rpb with the next draw put to it
// ---- What a draw written down (RecordedRun) needs to know of object motion, without a lock
// What the budget chooses a draw by: the pipeline and how much of what is drawn (its buffers are asked beside this).
uint64_t replay_pick(const void* pso, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4)
{
    uint64_t h = rp_mix(0, reinterpret_cast<uintptr_t>(pso));
    h = rp_mix(h, count | uint64_t(instances) << 32);
    h = rp_mix(h, a2 | uint64_t(static_cast<uint32_t>(a3)) << 32);
    return rp_mix(h, a4 | uint64_t(indexed) << 32);
}
uint64_t replay_buffers(const ReadBuffers& r)
{
    uint64_t vb = 0;
    for (uint32_t left = r.vertex_mask, i = 0; left; ++i, left >>= 1) if (left & 1) vb = rp_mix(vb, r.vertex[i]);
    return r.index_known ? rp_mix(vb, r.index) : vb;
}
// The draw before it was looked at in full: would replay_after_draw do nothing for this one either?
enum class PassOver : uint8_t { No, Yes, Copy }; // Copy: as one of several of its kind
PassOver replay_passes_over(const RecordedRun& run, uint64_t frame, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4)
{
    const RunNote& note = run.note;
    if (note.replay == ReplayRun::Refused || note.replay == ReplayRun::FrameFull) return PassOver::Yes;
    if (note.replay != ReplayRun::Budget && !note.replay_kinds) return PassOver::No;
    const uint64_t verts = uint64_t(count / 3) * 3 * instances, vb = replay_buffers(run.reads);
    // No buffer at all: its shader fetches the vertices itself. One we do not know is for the full look.
    if (!verts || (!vb && (indexed || run.reads.vertex_mask))) return PassOver::No;
    const uint64_t pick = replay_pick(note.replay_pso, indexed, count, instances, a2, a3, a4);
    if (note.replay == ReplayRun::Budget && !g_rp_table.MayMove(vb) && note.replay_rule.LeavesOut(pick, vb, verts)) return PassOver::Yes;
    return note.replay_kinds && g_rp_settled.Has(na::replay_copies::Settled::Name(rp_mix(pick, note.replay_vs), vb, note.replay_width,
                                                                                  note.replay_height, frame)) ? PassOver::Copy : PassOver::No;
}
// `copies`: how many of the run's draws were left out as one of several; `vertices`: of the others.
void replay_note_run(const RunNote& note, uint32_t draws, uint32_t copies, uint64_t vertices)
{
    if (copies) rp_count(kRpCopies, copies);
    draws -= copies;
    if (!draws) return;
    switch (note.replay) {
    case ReplayRun::Refused: if (note.replay_refusal) note.replay_refusal->fetch_add(draws, std::memory_order_relaxed); break;
    case ReplayRun::FrameFull: rp_count(kRpFrameFull, draws); break;
    case ReplayRun::Budget:
        rp_count(kRpNotSampled, draws);
        g_rp_left_vertices.fetch_add(vertices, std::memory_order_relaxed);
        break;
    default: break;
    }
}

HRESULT make_replay_root(ID3D12Device* dev, UINT node, ID3D12RootSignature* game,
                         ID3D12RootSignature** result)
{
    UINT size = 0;
    if (FAILED(game->GetPrivateData(kReplayRootBlob, &size, nullptr)) || !size) return E_INVALIDARG;
    std::vector<uint8_t> blob(size);
    HRESULT hr = game->GetPrivateData(kReplayRootBlob, &size, blob.data());
    if (FAILED(hr)) return hr;
    Microsoft::WRL::ComPtr<ID3D12VersionedRootSignatureDeserializer> decoder;
    hr = D3D12CreateVersionedRootSignatureDeserializer(blob.data(), size, IID_PPV_ARGS(&decoder));
    if (FAILED(hr)) return hr;
    auto desc = *decoder->GetUnconvertedRootSignatureDesc();
    const auto allow = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    switch (desc.Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: desc.Desc_1_0.Flags |= allow; break;
    case D3D_ROOT_SIGNATURE_VERSION_1_1: desc.Desc_1_1.Flags |= allow; break;
    case D3D_ROOT_SIGNATURE_VERSION_1_2: desc.Desc_1_2.Flags |= allow; break;
    default: return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> bytes;
    hr = D3D12SerializeVersionedRootSignature(&desc, &bytes, nullptr);
    if (FAILED(hr)) return hr;
    return o_CreateRootSignature(dev, node, bytes->GetBufferPointer(), bytes->GetBufferSize(), IID_PPV_ARGS(result));
}

void so_worker()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    for (;;) {
        std::pair<std::shared_ptr<SoEntry>, ID3D12RootSignature*> job;
        bool may_write = false;
        {
            std::unique_lock<std::mutex> lk(g_so_m);
            g_so_cv.wait(lk, [] { return !g_so_queue.empty(); });
            job = std::move(g_so_queue.front());
            g_so_queue.pop_front();
            may_write = job.first->may_write;
        }
        const HostWorkScope host;
        if (may_write && !ExecutableReadOnly(job.first->recipe->g.VS)) {
            std::lock_guard<std::mutex> lk(g_so_m);
            for (auto& tw : job.first->twins) if (tw.rs.Get() == job.second) tw.state = 3;
            continue;
        }
        const VariantRecipe& r = *job.first->recipe;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = r.g;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        HRESULT hr = make_replay_root(r.dev.Get(), d.NodeMask, job.second, &root);
        d.pRootSignature = root.Get();
        d.PS = {};
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.StencilEnable = FALSE;
        d.DSVFormat = DXGI_FORMAT_UNKNOWN;
        d.NumRenderTargets = 0;
        for (auto& format : d.RTVFormats) format = DXGI_FORMAT_UNKNOWN;
        d.BlendState = {};
        d.SampleDesc = {1, 0};
        d.SampleMask = UINT_MAX;
        d.RasterizerState.ForcedSampleCount = 0;
        static const D3D12_SO_DECLARATION_ENTRY decl{0, "SV_Position", 0, 0, 4, 0};
        static const UINT stride = 16;
        d.StreamOutput = {&decl, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
        d.CachedPSO = {};
        ID3D12PipelineState* t = nullptr;
        if (SUCCEEDED(hr)) hr = o_CreateGraphicsPipelineState(r.dev.Get(), &d, IID_PPV_ARGS(&t));
        const bool ok = SUCCEEDED(hr);
        rp_count(ok ? kRpBuilt : kRpBuildFailed);
        if (!ok) na::eventlog::Emit("draw_replay_pipeline_failed", "hr=0x%08x vs=0x%llx",
            static_cast<unsigned>(hr), static_cast<unsigned long long>(job.first->vs_hash));
        std::lock_guard<std::mutex> lk(g_so_m);
        for (auto& tw : job.first->twins) {
            if (tw.rs.Get() != job.second) continue;
            tw.state = ok ? 1 : 2;
            if (ok) {
                tw.replay_root = std::move(root);
                tw.pso.Attach(t);
            }
            break;
        }
    }
}
// Called from the pipeline-creation hooks for every graphics pipeline (description and stream): keeps a
// creation copy of the ones a scene draw could replay (no hull/domain/geometry stage, no stream output of
// its own), by the same depth rule as the per-draw gate (core/replay_depth.hpp), from the same facts.
void replay_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, const na_ev_pipeline_created& facts)
{
    if (t_host_work || !pso || !d.pRootSignature || !d.VS.pShaderBytecode || d.HS.pShaderBytecode || d.DS.pShaderBytecode ||
        d.GS.pShaderBytecode || d.StreamOutput.NumEntries ||
        na::replay::DepthUseOf(facts.depth_enable == 1, facts.depth_write == 1, facts.blend_enable_mask != 0, facts.depth_func) == na::replay::DepthUse::No ||
        d.PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) return;
    auto e = std::make_shared<SoEntry>();
    e->recipe = recipe_of(dev, d);
    e->rs = d.pRootSignature;
    e->vs_hash = fnv1a(static_cast<const uint8_t*>(d.VS.pShaderBytecode), d.VS.BytecodeLength);
    rp_count(kRpNoted);
    std::lock_guard<std::mutex> lk(g_so_m);
    g_so[canon(pso)] = std::move(e); // a new pipeline at a reused address replaces the old copy
    if (!g_rp_device) g_rp_device = dev;
}
std::atomic<bool> g_rp_tried{false}; // one attempt at the buffers (again after ReleaseDrawReplayBuffers)
void rp_note_vram(const char* why)
{
    uint64_t bytes = na::vram::SizeOf(g_rp_zeros.Get()) + na::vram::SizeOf(g_rp_stamps.Get());
    for (uint32_t i = 0; i < kRpMaxSlots; ++i) bytes += na::vram::SizeOf(rp_slot(i).buf.Get());
    na::vram::Set("draw_replay_dx12", bytes, why);
}
bool rp_ensure_buffers()
{
    if (g_rp_bufs_ok.load(std::memory_order_acquire)) return true;
    std::atomic<bool>& tried = g_rp_tried;
    if (tried.exchange(true)) return false;
    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    { std::lock_guard<std::mutex> lk(g_so_m); dev = g_rp_device; if (!g_so_worker) { g_so_worker = true; std::thread(so_worker).detach(); } }
    if (!dev) { tried = false; return false; }
    const HostWorkScope host;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kRpBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (uint32_t i = 0; i < kRpSlots; ++i)
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&rp_slot(i).buf)))) return false;
    { std::lock_guard<std::mutex> lk(g_replay_slots_m); g_rp_slots = kRpSlots; }
    rp_count(kRpSlotsMade, kRpSlots);
    rd.Width = kRpCounterBytes;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_rp_zeros)))) return false;
    rd.Width = uint64_t(kRpMaxSlots) * kRpMaxSegs * 4;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_rp_stamps)))) return false;
    g_rp_bufs_ok.store(true, std::memory_order_release);
    rp_note_vram("draw replay is on: the frames' replayed positions");
    return true;
}
// Close of any list that wrote replay positions: leave the slot buffer in COMMON
// so the next list (in this or a later ExecuteCommandLists) starts from a known state.
void replay_on_close(GL* l)
{
    if (!g_rp_bufs_ok.load(std::memory_order_acquire)) return;
    const uint64_t recording = ListRecording(l);
    if (!recording) return;
    const uint64_t list_id = IdOf(l);
    std::lock_guard<std::mutex> lock(g_replay_slots_m);
    for (uint32_t i = 0; i < g_rp_slots; ++i) {
        auto& slot = rp_slot(i);
        for (auto& x : slot.segs) {
            if (x.list_id != list_id || x.recording != recording) continue;
            const HostWorkScope own;
            if (x.stream_out) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {slot.buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COMMON};
                l->ResourceBarrier(1, &barrier);
                x.stream_out = false;
            }
            if (x.stampable && !x.stamped) {
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> l2;
                if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l2)))) continue;
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {g_rp_stamps.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
                l->ResourceBarrier(1, &barrier);
                const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER stamp{g_rp_stamps->GetGPUVirtualAddress() + uint64_t(x.stamp_index) * 4, x.token};
                const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
                l2->WriteBufferImmediate(1, &stamp, &mode);
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
                l->ResourceBarrier(1, &barrier);
                x.stamped = true;
                rp_count(kRpStamps);
            }
        }
    }
}
// After a game draw (outermost, not host work): replay it into this frame's slot when it qualifies.
// What the full look found about a pipeline and root signature, for the draws that use them again on this thread.
struct ReplayPrograms {
    const void* pso = nullptr;
    const void* root = nullptr;
    uint64_t gen = 0;
    bool replayable = false;                  // nothing about them stands against it
    std::atomic<uint64_t>* refusal = nullptr; // they never can be; counted here
};
ReplayPrograms* replay_programs(const void* pso, const void* root) // under the shared g_m
{
    thread_local std::array<ReplayPrograms, 64> known;
    auto& p = known[(reinterpret_cast<uintptr_t>(pso) >> 5 ^ reinterpret_cast<uintptr_t>(root) >> 7) % known.size()];
    const uint64_t gen = g_retire_gen.load(std::memory_order_acquire); // an address may be another object's after a release
    if (p.pso != pso || p.root != root || p.gen != gen) p = {pso, root, gen};
    return &p;
}
void replay_after_draw(GL* l, bool indexed, UINT count, UINT instances, UINT a2, INT a3, UINT a4)
{
    const uint64_t frame = g_rp_frame.load(std::memory_order_acquire);
    if (!frame) return;
    // Refused for what is set on the list: so are the draws after it, until that changes (ReplayRun).
    const auto refuse = [](std::atomic<uint64_t>& why) {
        why.fetch_add(1, std::memory_order_relaxed);
        t_run_note.replay = ReplayRun::Refused;
        t_run_note.replay_refusal = &why;
    };
    // This frame has replayed its budget: nothing more to decide for the rest of its draws.
    if (g_rp_full_frame.load(std::memory_order_relaxed) == frame) { rp_count(kRpFrameFull); t_run_note.replay = ReplayRun::FrameFull; return; }
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) { refuse(g_rp_gate[kGateNotDirect]); return; }
    const auto retain = g_rp_retain.load(std::memory_order_acquire);
    if (!retain) { rp_gate(kGateNoRetain); return; }
    uint64_t sel_depth = 0, sel_color = 0;
    GetLiveSelection(&sel_depth, &sel_color);
    if (!sel_depth) { rp_gate(kGateNoDepth); return; }
    ID3D12PipelineState* game_pso = nullptr;
    ID3D12RootSignature* bound_rs = nullptr;
    std::shared_ptr<SoEntry> entry;
    std::vector<ListState::RootArg> arguments;
    uint64_t recording = 0;
    na_object_id list_id = 0;
    ReplayRecord rec{};
    const uint64_t verts = uint64_t(count / 3) * 3 * instances;
    if (!verts) return;
    ReplayPrograms* programs = nullptr;
    uint64_t pick = 0, vs_hash = 0; // pick: what the budget chooses the draw by
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto* ls = list_state_locked(l, &list_id);
        if (!ls) { rp_gate(kGateNoList); return; }
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (ls->cur_ds != sel_depth) { refuse(g_rp_gate[kGateOtherDepth]); return; }
        if (ls->in_render_pass) { refuse(g_rp_gate[kGateRenderPass]); return; }
        if (!ls->pso) { rp_gate(kGateState); return; }
        programs = replay_programs(ls->pso, ls->root_sig[0]);
        if (programs->refusal) { refuse(*programs->refusal); return; }
        if (!ls->restorable) { refuse(g_rp_gate[kGateBundle]); return; }
        if (ls->predicate) { refuse(g_rp_gate[kGatePredicate]); return; }
        if (ls->game_stream_output) { refuse(g_rp_gate[kGateStreamOut]); return; }
        if (!ls->recording_observed.load() || !ls->generation_known.load() || !ls->coverage_complete.load()) { refuse(g_rp_gate[kGateRecording]); return; }
        recording = ls->generation.load() + 1;
        const auto pipeline = g_objs.find(canon(ls->pso));
        if (pipeline == g_objs.end() || pipeline->second.created.size() < sizeof(na_ev_pipeline_created)) { rp_gate(kGateNoPipeline); return; }
        const auto* pc = reinterpret_cast<const na_ev_pipeline_created*>(pipeline->second.created.data());
        // Opaque geometry whose depth is already in the scene depth also qualifies: engines with a
        // depth pre-pass draw their G-buffer pass with depth writes off and an EQUAL / LESS_EQUAL
        // (GREATER_EQUAL when reversed) test. Blended or other-test draws stay out.
        // The same rule as the recipe kept at creation (core/replay_depth.hpp), from the same facts.
        const auto depth_use = na::replay::DepthUseOf(pc->depth_enable == 1, pc->depth_write == 1, pc->blend_enable_mask != 0, pc->depth_func);
        if (depth_use == na::replay::DepthUse::No) { refuse(g_rp_gate[kGateNoDepthWrite]); return; }
        if (depth_use == na::replay::DepthUse::Matched) rp_gate(kGateDepthMatched);
        if (pc->stage_hash[NA_STAGE_GS] || pc->stage_hash[NA_STAGE_HS] || pc->stage_hash[NA_STAGE_DS] || pc->stage_hash[NA_STAGE_MS]) { refuse(g_rp_stat[kRpStages]); return; }
        if (!ls->raster_topology_known || ls->raster_topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
            const bool strip = ls->raster_topology_known && ls->raster_topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
            const bool patches = ls->raster_topology_known && ls->raster_topology >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
            refuse(strip ? g_rp_gate[kGateStrip] : patches ? g_rp_gate[kGatePatches] : g_rp_stat[kRpTopology]);
            return;
        }
        if (pc->sample_count != 1) { refuse(g_rp_gate[kGateMsaa]); return; }
        if (!ls->raster_viewports_known || !ls->raster_scissors_known || !ls->raster_scissor_count) { refuse(g_rp_gate[kGateViewport]); return; }
        const auto& viewport = ls->raster_viewports[0];
        const auto use = na::replay::ViewportUseOf(ls->raster_viewport_count, viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
                                                   viewport.Height, viewport.MinDepth, viewport.MaxDepth);
        if (use != na::replay::ViewportUse::Whole) { refuse(g_rp_gate[kGateViewportNone + uint32_t(use) - 1]); return; }
        rec.width = static_cast<uint32_t>(viewport.Width);
        rec.height = static_cast<uint32_t>(viewport.Height);
        rec.near_z = viewport.MinDepth; rec.far_z = viewport.MaxDepth;
        const auto& scissor = ls->raster_scissors[0];
        rec.scissor[0] = scissor.left; rec.scissor[1] = scissor.top;
        rec.scissor[2] = scissor.right; rec.scissor[3] = scissor.bottom;
        vs_hash = pc->stage_hash[NA_STAGE_VS];
        pick = replay_pick(ls->pso, indexed, count, instances, a2, a3, a4);
        ReadBuffers& reads = ls->run.reads; // written by the thread that records the list, this one
        reads.vertex_mask = 0;
        reads.index_known = false;
        if (ls->raster_tracking) {
            for (UINT i = 0; i < 32; ++i) if (ls->vertex_mask & (1u << i)) reads.vertex[i] = ls->vertex_buffers[i].BufferLocation;
            reads.vertex_mask = ls->vertex_mask;
            reads.index = ls->index_buffer.BufferLocation;
            reads.index_known = ls->index_known;
            t_run_note.replay_pso = ls->pso;
        }
        const uint64_t vb = replay_buffers(reads);
        if (!vb && (indexed || ls->vertex_mask)) { rp_gate(kGateNoVertexBuffer); return; }
        rec.sig = rp_mix(pick, vs_hash); rec.vb = vb;
        if (na::replay_unmatched::Kept(frame))
            rec.pieces = {rp_mix(reinterpret_cast<uintptr_t>(ls->pso), vs_hash) | 1, vb, 0, count, instances, a2, a4, a3};
    }
    const uint64_t budget = g_rp_budget.load(std::memory_order_relaxed);
    const bool movers = g_rp_movers_on.load(std::memory_order_relaxed);
    // Known from here on: what the budget would say of the draws after this one.
    const auto note_rule = [&] {
        if (programs->replayable && t_run_note.replay_pso && na::replay_budget::RuleOf(g_rpb, frame, budget, movers, t_run_note.replay_rule)) t_run_note.replay = ReplayRun::Budget;
    };
    // One of several that cannot be told apart is left out, with what was kept of the first. Under g_replay_slots_m, once a draw.
    bool looked = false;
    const auto one_of_several = [&] {
        if (std::exchange(looked, true)) return false;
        if (programs->replayable && t_run_note.replay_pso) {
            t_run_note.replay_kinds = true;
            t_run_note.replay_vs = vs_hash;
            t_run_note.replay_width = rec.width;
            t_run_note.replay_height = rec.height;
        }
        const auto say = g_rp_copies.Look(rec.sig, rec.vb, rec.width, rec.height, frame);
        if (say == na::replay_copies::Say::Alone) return false;
        if (RpSlot* const slot = say == na::replay_copies::Say::Again ? rp_find(frame) : nullptr; slot && !slot->sealed)
            for (auto& x : slot->segs) if (na::replay_copies::Drop(x.draws, rec)) break;
        if (say != na::replay_copies::Say::Known) // a second one came: the others of this picture need no look
            g_rp_settled.Add(na::replay_copies::Settled::Name(rec.sig, rec.vb, rec.width, rec.height, frame));
        rp_count(kRpCopies);
        return true;
    };
    std::atomic<uint64_t>* may_write = nullptr; // what the root signature shows the vertex shader that could be written to; counted here if the shader does
    // A draw the budget leaves out needs none of what follows. Only once these programs are known to be replayable: what can
    // never be replayed was not offered.
    if (budget && movers && programs->replayable) {
        std::lock_guard<std::mutex> replay_lock(g_replay_slots_m);
        note_rule();
        if (!g_rp_table.MayMove(rec.vb) && na::replay_budget::LeftOut(g_rpb, frame, budget, movers, pick, rec.vb, verts)) {
            rp_count(kRpNotSampled);
            return;
        }
        if (frame == g_rp_frame.load(std::memory_order_acquire) && one_of_several()) return;
    }
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto* ls = list_state_locked(l, &list_id);
        if (!ls || !ls->pso) { rp_gate(kGateNoList); return; }
        std::lock_guard<std::mutex> bl(ls->bind_m);
        const auto never = [&](std::atomic<uint64_t>& why) { programs->refusal = &why; refuse(why); };
        {
            std::lock_guard<std::mutex> lk(g_so_m);
            const auto it = g_so.find(canon(ls->pso));
            if (it == g_so.end()) { never(g_rp_stat[kRpNoRecipe]); return; }
            entry = it->second;
        }
        if (entry->vs_hash != vs_hash) { never(g_rp_stat[kRpHashMismatch]); return; } // a pipeline we never saw created
        const void* root_key = canon(entry->rs.Get());
        if (canon(ls->root_sig[0]) != root_key) { never(g_rp_gate[kGateRootMismatch]); return; }
        const auto root = g_objs.find(root_key);
        if (root == g_objs.end() || root->second.created.size() < sizeof(na_ev_root_signature_created)) { never(g_rp_gate[kGateRootUnknown]); return; }
        const auto* metadata = reinterpret_cast<const na_ev_root_signature_created*>(root->second.created.data());
        // Executing a shader twice must not duplicate writes through a vertex-visible
        // UAV or through a directly indexed descriptor heap. Games share one root signature between
        // many shaders, so showing one is not using it: the shader itself is asked (so_worker).
        if (metadata->hdr.flags & (NA_EVF_TRUNCATED | NA_EVF_METHOD_UNOBSERVED)) { never(g_rp_gate[kGateRootUnknown]); return; }
        if (metadata->flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) may_write = &g_rp_gate[kGateDirectHeap];
        for (const auto& param : root->second.root_params) {
            if (param.visibility != D3D12_SHADER_VISIBILITY_ALL && param.visibility != D3D12_SHADER_VISIBILITY_VERTEX) continue;
            if (param.param_type == NA_ROOT_UAV) may_write = &g_rp_gate[kGateVsUav];
            if (param.param_type != NA_ROOT_TABLE) continue;
            const auto& ranges = root->second.root_ranges;
            if (param.first_range > ranges.size() || param.count > ranges.size() - param.first_range) { never(g_rp_gate[kGateRootUnknown]); return; }
            for (uint32_t i = 0; i < param.count; ++i)
                if (ranges[param.first_range + i].range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV) may_write = &g_rp_gate[kGateVsUav];
        }
        if (!may_write) programs->replayable = true;
        bound_rs = entry->rs.Get();
        game_pso = ls->pso;
        if (g_mip_switched.load(std::memory_order_relaxed) && ls->mip_level >= 0) {
            bool untwinned = false;
            bound_rs = mip_swap_locked(ls->mip_level, ls->af_latched, bound_rs, false, &untwinned);
            game_pso = mip_swap_locked(ls->mip_level, ls->af_latched, game_pso, true, &untwinned);
            if (untwinned) { rp_count(kRpUntwinned); return; }
        }
    }
    if (!rp_ensure_buffers() || g_rp_device.Get() != entry->recipe->dev.Get()) return;
    ID3D12PipelineState* so = nullptr;
    ID3D12RootSignature* replay_root = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_so_m);
        SoTwin* tw = nullptr;
        for (auto& t : entry->twins) if (t.rs.Get() == bound_rs) { tw = &t; break; }
        if (!tw) {
            entry->twins.push_back(SoTwin{bound_rs, nullptr, nullptr, 0});
            entry->may_write = may_write != nullptr;
            g_so_queue.emplace_back(entry, bound_rs);
            g_so_cv.notify_one();
            rp_count(kRpNoTwin);
            return;
        }
        if (tw->state == 0) { rp_count(kRpBuilding); return; }
        if (tw->state == 2) { rp_count(kRpFailedTwin); return; }
        if (tw->state == 3) { programs->refusal = may_write ? may_write : &g_rp_gate[kGateVsUav]; refuse(*programs->refusal); return; }
        programs->replayable = true;
        so = tw->pso.Get();
        replay_root = tw->replay_root.Get();
    }
    if (replay_root != bound_rs) {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        auto* ls = list_state_locked(l, &id);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        arguments = ls->args[0];
    }
    const auto bind = [&](ID3D12RootSignature* root) {
        l->SetGraphicsRootSignature(root);
        for (UINT i = 0; i < arguments.size(); ++i) {
            const auto& arg = arguments[i];
            switch (arg.type) {
            case 1: l->SetGraphicsRootDescriptorTable(i, {arg.value}); break;
            case 2: l->SetGraphicsRootConstantBufferView(i, arg.value); break;
            case 3: l->SetGraphicsRootShaderResourceView(i, arg.value); break;
            case 4: l->SetGraphicsRootUnorderedAccessView(i, arg.value); break;
            case 5:
                if (!arg.consts.empty())
                    l->SetGraphicsRoot32BitConstants(i, static_cast<UINT>(arg.consts.size()), arg.consts.data(), 0);
                break;
            default: break;
            }
        }
    };
    std::lock_guard<std::mutex> replay_lock(g_replay_slots_m);
    if (frame != g_rp_frame.load(std::memory_order_acquire) || one_of_several()) return;
    if (budget) {
        namespace rb = na::replay_budget;
        bool closed = false;
        g_rpb.offered += g_rp_left_vertices.exchange(0, std::memory_order_relaxed);
        const rb::Choice choice = rb::Choose(g_rpb, frame, budget, movers, movers && g_rp_table.IsMover(rec.sig, rec.vb), pick, rec.vb, verts,
                                             {kRpRotateFrames, kRpProbeShare, kRpProbeFrames}, &closed);
        g_rp_threshold_seen.store(g_rpb.threshold, std::memory_order_relaxed);
        note_rule();
        switch (choice) {
        case rb::Choice::MoverLeftOut: rp_count(kRpMoverLeftOut); return;
        case rb::Choice::MoverAdmit: rp_count(kRpMoverDraws); rp_count(kRpMoverVerts, verts); break;
        case rb::Choice::DrawTooLarge: rp_count(kRpDrawTooLarge); return;
        case rb::Choice::NotSampled: rp_count(kRpNotSampled); return;
        case rb::Choice::FrameFull:
            // Without movers nothing later in the frame can be admitted: leave at the door from here on.
            if (closed) g_rp_full_frame.store(frame, std::memory_order_relaxed);
            rp_count(kRpFrameFull);
            return;
        case rb::Choice::Admit:
            if (movers) rp_count(kRpProbeVerts, verts);
            break;
        }
    }
    const HostWorkScope own;
    RpSlot* found = rp_find(frame);
    uint32_t slot_index = found ? static_cast<uint32_t>(found - &rp_slot(0)) : 0;
    if (!found) {
        // A free slot that is not the previous frame's (J2 reads it as history).
        bool waited = false;
        for (uint32_t i = 0; i < g_rp_slots && !found; ++i) {
            RpSlot& c = rp_slot(i);
            if (c.frame + 1 == frame || !c.Free()) continue;
            if (c.Unretired()) { waited = true; continue; }
            found = &c; slot_index = i;
        }
        if (!found && g_rp_slots < kRpMaxSlots) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kRpBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            RpSlot& c = rp_slot(g_rp_slots);
            if (SUCCEEDED(g_rp_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.buf)))) {
                found = &c; slot_index = g_rp_slots++;
                rp_count(kRpSlotsMade);
                rp_note_vram("draw replay needed one more frame's positions");
            }
        }
        if (!found) {
            if (waited) rp_count(kRpReuseUnretired);
            rp_count(kRpNotReady);
            return;
        }
        RpSlot& slot = *found;
        slot.reader.reset();
        slot.segs.clear();
        slot.frame = frame;
        slot.sealed = false;
        slot.verts = 0;
        slot.counters = 0;
    }
    RpSlot& slot = *found;
    if (slot.sealed) { rp_count(kRpOtherList); return; }
    RpSlot::Seg* seg = nullptr;
    for (auto& x : slot.segs) if (x.list_id == list_id && x.recording == recording) { seg = &x; break; }
    if (!seg) {
        if (slot.segs.size() >= kRpMaxSegs) { rp_count(kRpOverflow); return; }
        auto use = retain(l);
        if (!use) return;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> l2;
        const bool stampable = SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l2)));
        const uint32_t index = slot_index * kRpMaxSegs + static_cast<uint32_t>(slot.segs.size());
        uint32_t token = 0;
        while (!token) token = g_rp_token.fetch_add(1, std::memory_order_relaxed) + 1;
        slot.segs.push_back({});
        seg = &slot.segs.back();
        seg->writer = std::move(use);
        seg->list_id = list_id;
        seg->recording = recording;
        seg->stamp_index = index;
        seg->token = token;
        seg->stampable = stampable;
        rp_count(kRpSegments);
    }
    if (seg->next_counter == seg->block_end) { // a fresh block of filled-size counters, zeroed in THIS list
        if (slot.counters + kRpBlock > kRpCounters) { rp_count(kRpOverflow); return; }
        const uint32_t block = slot.counters;
        slot.counters += kRpBlock;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {slot.buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_DEST};
        if (seg->stream_out) l->ResourceBarrier(1, &barrier); // else COMMON, promoted by the copy
        l->CopyBufferRegion(slot.buf.Get(), uint64_t(block) * 16, g_rp_zeros.Get(), 0, uint64_t(kRpBlock) * 16);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        l->ResourceBarrier(1, &barrier);
        seg->stream_out = true;
        seg->next_counter = block;
        seg->block_end = block + kRpBlock;
    }
    const uint64_t first = slot.verts;
    const uint32_t ci = seg->next_counter;
    if (verts > (kRpBytes - kRpCounterBytes) / 16 - first) {
        rp_count(kRpOverflow);
        return;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS base = slot.buf->GetGPUVirtualAddress();
    D3D12_STREAM_OUTPUT_BUFFER_VIEW view{base + kRpCounterBytes + first * 16, verts * 16, base + uint64_t(ci) * 16};
    if (replay_root != bound_rs) bind(replay_root);
    l->SetPipelineState(so);
    l->SOSetTargets(0, 1, &view);
    if (indexed) l->DrawIndexedInstanced(count, instances, a2, a3, a4);
    else l->DrawInstanced(count, instances, a2, a4);
    const D3D12_STREAM_OUTPUT_BUFFER_VIEW unbound{};
    l->SOSetTargets(0, 1, &unbound);
    if (replay_root != bound_rs) bind(bound_rs);
    l->SetPipelineState(game_pso);
    rec.first = static_cast<uint32_t>(first);
    rec.verts = static_cast<uint32_t>(verts);
    rp_count(kRpReplayed);
    rp_count(kRpVerts, verts);
    slot.verts += verts;
    ++seg->next_counter;
    seg->draws.push_back(rec);
}
// VARIANT: referee/centred-samples (host_dx12/game_msaa.hpp says why). The rules this follows are Direct3D 12's own:
// the count given to SetSamplePositions is the count of the targets drawn to (none for plain targets), and a depth
// picture leaves its depth state, is cleared, copied and resolved under the positions it was drawn with.
UINT centred_wanted_locked(na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64) return 0;
    const auto key = g_res_keys.find(id);
    if (key == g_res_keys.end()) return 0;
    const auto o = g_objs.find(key->second);
    if (o == g_objs.end() || o->second.created.size() < sizeof(na_ev_resource_created)) return 0;
    const auto* e = reinterpret_cast<const na_ev_resource_created*>(o->second.created.data());
    if (e->hdr.kind != NA_EV_RESOURCE_CREATED || e->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return 0;
    if (e->sample_count < 2 || e->sample_count > 16 || !na::game_msaa::Wanted(static_cast<uint32_t>(e->width), e->height)) return 0;
    return e->sample_count;
}
// The positions a call on this picture has to run under: its samples (all at the centre) for a multisampled depth of the
// scene's size, 0 (the standard ones) for any other multisampled depth, -1 for a picture that positions mean nothing to.
int centred_need_locked(na_object_id id)
{
    if (!id || id == NA_UNKNOWN_U64) return -1;
    const auto key = g_res_keys.find(id);
    if (key == g_res_keys.end()) return -1;
    const auto o = g_objs.find(key->second);
    if (o == g_objs.end() || o->second.created.size() < sizeof(na_ev_resource_created)) return -1;
    const auto* e = reinterpret_cast<const na_ev_resource_created*>(o->second.created.data());
    if (e->hdr.kind != NA_EV_RESOURCE_CREATED || e->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || e->sample_count < 2 ||
        !(e->resource_flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return -1;
    return e->sample_count <= 16 && na::game_msaa::Wanted(static_cast<uint32_t>(e->width), e->height) ? static_cast<int>(e->sample_count) : 0;
}
int centred_need(ID3D12Resource* resource)
{
    if (!resource || !na::game_msaa::Working()) return -1;
    const na_object_id id = lookup(resource);
    std::shared_lock<RegistryLock> lock(g_m);
    return centred_need_locked(id);
}
int centred_need(const D3D12_CPU_DESCRIPTOR_HANDLE* view)
{
    if (!view || !na::game_msaa::Working()) return -1;
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* heap = heap_for_cpu_locked(view->ptr, &slot);
    return centred_need_locked(view_ref_locked(heap, slot).resource);
}
UINT centred_wanted(const D3D12_CPU_DESCRIPTOR_HANDLE* view)
{
    if (!view || !na::game_msaa::Working()) return 0;
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* heap = heap_for_cpu_locked(view->ptr, &slot);
    return centred_wanted_locked(view_ref_locked(heap, slot).resource);
}
// Which counts this card can place: asked once, of the first list that needs it.
bool centred_possible(GL* l, UINT samples)
{
    static std::atomic<int> tier{-1};
    int have = tier.load(std::memory_order_relaxed);
    if (have < 0) {
        have = 0;
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(l->GetDevice(IID_PPV_ARGS(&device))) && device) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS2 o{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o, sizeof o)))
                have = static_cast<int>(o.ProgrammableSamplePositionsTier);
            device->Release();
        }
        tier.store(have, std::memory_order_relaxed);
        na::eventlog::Emit("game_msaa", "api=dx12 sample_positions_tier=%d samples=%u %s", have, samples,
                           have ? "the game's MSAA can be turned off" : "this graphics card or driver cannot place samples: the game's MSAA stays on");
    }
    const bool ok = have >= 2 || (have == 1 && samples < 16);
    if (!ok) na::game_msaa::Impossible();
    return ok;
}
// A depth picture drawn under placed samples has to leave its depth state under those same positions before the list
// goes on to other positions: only then does the card write it out as it was drawn. A game knows nothing of the
// positions we place, so it clears or draws another depth picture first and reads the scene's afterwards, and the
// scene's depth then came back wrong in about a fifth of its pixels (RTX 5070 Ti, 2, 4 and 8 samples). So, before a
// recording leaves the centred positions and before it closes, the scene depth it drew makes that step here: out of
// its depth-write state and back, 0.03 ms. A depth the game moved itself needs nothing.
std::atomic<bool> g_centred_layouts{false}; // the game moves its depth pictures with the newer call (Barrier)
void centred_settle(GL* l)
{
    na_object_id id = 0;
    ID3D12Resource* depth = nullptr;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id list_id = 0;
        ListState* ls = list_state_locked(l, &list_id);
        if (!ls) return;
        id = ls->centred_unsettled.exchange(0, std::memory_order_relaxed);
        if (!id || centred_need_locked(id) <= 0) return;
        ls->centred_resume.store(id, std::memory_order_relaxed);
        const auto key = g_res_keys.find(id);
        if (key == g_res_keys.end() || !key->second) return;
        auto* object = static_cast<IUnknown*>(const_cast<void*>(key->second));
        if (FAILED(object->QueryInterface(IID_PPV_ARGS(&depth)))) depth = nullptr;
    }
    if (!depth) return;
    const HostWorkScope own;
    ID3D12GraphicsCommandList7* l7 = nullptr;
    if (g_centred_layouts.load(std::memory_order_relaxed) && SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l7))) && l7) {
        D3D12_TEXTURE_BARRIER out{};
        out.SyncBefore = D3D12_BARRIER_SYNC_DEPTH_STENCIL;
        out.SyncAfter = D3D12_BARRIER_SYNC_PIXEL_SHADING;
        out.AccessBefore = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
        out.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        out.LayoutBefore = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
        out.LayoutAfter = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
        out.pResource = depth;
        out.Subresources.IndexOrFirstMipLevel = 0xffffffffu;
        D3D12_TEXTURE_BARRIER back = out;
        back.SyncBefore = out.SyncAfter; back.SyncAfter = out.SyncBefore;
        back.AccessBefore = out.AccessAfter; back.AccessAfter = out.AccessBefore;
        back.LayoutBefore = out.LayoutAfter; back.LayoutAfter = out.LayoutBefore;
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &out;
        l7->Barrier(1, &group);
        group.pTextureBarriers = &back;
        l7->Barrier(1, &group);
    } else {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = depth;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        l->ResourceBarrier(1, &b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
    }
    if (l7) l7->Release();
    depth->Release();
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed))
        na::eventlog::Emit("game_msaa", "api=dx12 the scene depth is settled under its own sample positions before a recording leaves them");
}
// The game's own transitions of a scene depth: into its depth-write state (there is something to settle from here on),
// or out of it (the game made the step itself).
void centred_moved(GL* l, na_object_id id, bool into_write)
{
    if (!id || t_host_work) return;
    with_list_state(l, [&](ListState& ls) {
        if (into_write) {
            ls.centred_moved_out.store(0, std::memory_order_relaxed);
            if (ls.centred_samples.load(std::memory_order_relaxed)) ls.centred_unsettled.store(id, std::memory_order_relaxed);
        } else {
            ls.centred_unsettled.store(0, std::memory_order_relaxed);
            ls.centred_resume.store(0, std::memory_order_relaxed);
            ls.centred_moved_out.store(id, std::memory_order_relaxed);
        }
    });
}
// The game binds or clears the scene depth through a view that writes depth: from here on it is drawn under the
// centred positions this recording holds.
void centred_drawn(GL* l, const D3D12_CPU_DESCRIPTOR_HANDLE* view, bool cleared)
{
    if (!view || t_host_work || !na::game_msaa::Working()) return;
    {
        const std::lock_guard<std::mutex> lock(g_depth_read_only_m);
        if (g_depth_read_only.count(view->ptr)) return;
    }
    std::shared_lock<RegistryLock> lock(g_m);
    uint32_t slot = 0;
    DescHeap* heap = heap_for_cpu_locked(view->ptr, &slot);
    const na_object_id id = view_ref_locked(heap, slot).resource;
    if (centred_need_locked(id) <= 0) return;
    na_object_id list_id = 0;
    ListState* ls = list_state_locked(l, &list_id);
    if (!ls || !ls->centred_samples.load(std::memory_order_relaxed)) return;
    if (cleared) ls->centred_moved_out.store(0, std::memory_order_relaxed); // a clear proves the depth-write state
    else if (ls->centred_moved_out.load(std::memory_order_relaxed) == id) return;
    ls->centred_unsettled.store(id, std::memory_order_relaxed);
}
// The positions the list holds from here on: all `samples` at the pixel centre, or (0) the standard ones.
// Returns what it held before.
thread_local const GL* t_centred_unlisted = nullptr; // a list the registry does not know (our own)
thread_local UINT t_centred_unlisted_samples = 0;
UINT centred_hold(GL* l, UINT samples)
{
    UINT before = 0;
    bool listed = false;
    with_list_state(l, [&](ListState& ls) { listed = true; before = ls.centred_samples.load(std::memory_order_relaxed); });
    if (!listed) before = t_centred_unlisted == l ? t_centred_unlisted_samples : 0;
    if (before == samples || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return before;
    if (before && listed) centred_settle(l);
    if (samples && !centred_possible(l, samples)) return before;
    ID3D12GraphicsCommandList1* l1 = nullptr;
    if (FAILED(l->QueryInterface(IID_PPV_ARGS(&l1))) || !l1) {
        if (samples) na::game_msaa::Impossible();
        return before;
    }
    {
        const HostWorkScope own;
        D3D12_SAMPLE_POSITION centre[16]{}; // {0, 0} is the pixel centre
        if (samples) l1->SetSamplePositions(samples, 1, centre);
        else l1->SetSamplePositions(0, 0, nullptr);
    }
    l1->Release();
    if (listed) with_list_state(l, [&](ListState& ls) {
        ls.centred_samples.store(static_cast<uint8_t>(samples), std::memory_order_relaxed);
        // Back on the positions after a moment away (a clear or a transition of another depth): the scene depth is
        // still the one drawn to.
        if (const uint64_t resume = ls.centred_resume.exchange(0, std::memory_order_relaxed); resume && samples)
            ls.centred_unsettled.store(resume, std::memory_order_relaxed);
    });
    else { t_centred_unlisted = l; t_centred_unlisted_samples = samples; }
    return before;
}
// A new recording, or ClearState: the runtime is back on the standard positions.
void centred_forget(GL* l)
{
    if (!na::game_msaa::Ever()) return;
    with_list_state(l, [](ListState& ls) {
        ls.centred_samples.store(0, std::memory_order_relaxed);
        ls.centred_unsettled.store(0, std::memory_order_relaxed);
        ls.centred_resume.store(0, std::memory_order_relaxed);
        ls.centred_moved_out.store(0, std::memory_order_relaxed);
    });
    if (t_centred_unlisted == l) t_centred_unlisted = nullptr;
}
// Targets bound from here on.
void centred_targets(GL* l, const D3D12_CPU_DESCRIPTOR_HANDLE* color, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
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
// The same for the newer call (ID3D12GraphicsCommandList7::Barrier, layouts in place of states): its texture barriers
// on depth pictures run under those pictures' positions, in parts where one call holds pictures of different kinds.
void centred_enhanced(ID3D12GraphicsCommandList7* l, UINT count, const D3D12_BARRIER_GROUP* groups, na::nr::states::EnhancedNative native)
{
    // A game that moves its pictures by layout: from its first such call on, also before the MSAA is turned off, so
    // that the first settle already speaks the game's language.
    if (groups && !t_host_work && !g_centred_layouts.load(std::memory_order_relaxed))
        for (UINT g = 0; g < count; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].NumBarriers) { g_centred_layouts.store(true, std::memory_order_relaxed); break; }
    if (!groups || !count || !na::game_msaa::Ever() || !na::game_msaa::Working()) { native(l, count, groups); return; }
    std::vector<int> need; // one for each texture barrier, in the call's order
    int first = -1;
    bool mixed = false;
    na_object_id moved = 0;
    bool moved_into_write = false;
    {
        std::vector<na_object_id> ids;
        std::vector<bool> into_write;
        for (UINT g = 0; g < count; ++g)
            if (groups[g].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[g].pTextureBarriers)
                for (UINT i = 0; i < groups[g].NumBarriers; ++i) {
                    ID3D12Resource* const r = groups[g].pTextureBarriers[i].pResource;
                    ids.push_back(r ? lookup(r) : na_object_id{0});
                    into_write.push_back(groups[g].pTextureBarriers[i].LayoutAfter == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE);
                }
        if (ids.empty()) { native(l, count, groups); return; }
        need.resize(ids.size());
        std::shared_lock<RegistryLock> lock(g_m);
        for (size_t i = 0; i < ids.size(); ++i) {
            need[i] = ids[i] ? centred_need_locked(ids[i]) : -1;
            if (need[i] < 0) continue;
            if (need[i] > 0) { moved = ids[i]; moved_into_write = into_write[i]; }
            if (first < 0) first = need[i];
            else if (need[i] != first) mixed = true;
        }
    }
    if (first < 0) { native(l, count, groups); return; }
    const UINT before = centred_hold(l, static_cast<UINT>(first));
    centred_moved(l, moved, moved_into_write);
    if (!mixed) native(l, count, groups);
    else {
        int now = first;
        size_t at = 0;
        for (UINT g = 0; g < count; ++g) {
            if (groups[g].Type != D3D12_BARRIER_TYPE_TEXTURE || !groups[g].pTextureBarriers) { native(l, 1, &groups[g]); continue; }
            D3D12_BARRIER_GROUP part = groups[g];
            UINT start = 0;
            for (UINT i = 0; i < groups[g].NumBarriers; ++i, ++at) {
                if (need[at] < 0 || need[at] == now) continue;
                if (i > start) {
                    part.NumBarriers = i - start;
                    part.pTextureBarriers = groups[g].pTextureBarriers + start;
                    native(l, 1, &part);
                }
                start = i;
                now = need[at];
                centred_hold(l, static_cast<UINT>(now));
            }
            if (groups[g].NumBarriers > start) {
                part.NumBarriers = groups[g].NumBarriers - start;
                part.pTextureBarriers = groups[g].pTextureBarriers + start;
                native(l, 1, &part);
            }
        }
    }
    centred_hold(l, before);
}
template <uint32_t Slot, typename Sig>
struct ListHook;
std::atomic<BeginSceneBlend> g_scene_blend_begin{nullptr};
std::atomic<EndSceneBlend> g_scene_blend_end{nullptr};

// ---- VARIANT: referee/dx12-draw-runs (see RecordedRun)
std::atomic<bool> g_runs_on{true};
std::atomic<uint64_t> g_run_draws{0}, g_run_binds{0}, g_run_files{0};
// Draws looked at in full, by why the next one must be too (Ready: it need not).
enum class RunStop : uint32_t { Ready, Outside, Viewport, Reads, Lanes, Count };
std::atomic<uint64_t> g_run_full[size_t(RunStop::Count)]{};
// A draw that could have been written down (Ready before it, nothing set since) and was not, by what stood in the way.
enum class RunMoved : uint32_t { Object, FullScreen, Busy, Selection, Sample, Descriptors, Copies, Resolve, Setup, Lanes, Replay, Count };
std::atomic<uint64_t> g_run_moved[size_t(RunMoved::Count)]{};
bool run_refused(RunMoved why) { g_run_moved[size_t(why)].fetch_add(1, std::memory_order_relaxed); return false; }
RunMoved run_moved(const RunGlobals& was, const RunGlobals& now)
{
    return was.depth != now.depth || was.color != now.color ? RunMoved::Selection : was.sample != now.sample ? RunMoved::Sample :
           was.revision != now.revision ? RunMoved::Descriptors : was.derived != now.derived ? RunMoved::Copies :
           was.submitted != now.submitted ? RunMoved::Resolve : RunMoved::Setup;
}

// Everything outside the recording that a draw's answers depend on. False: this draw has work of its own.
bool run_globals(GL* l, RunGlobals& g)
{
    if (!g_runs_on.load(std::memory_order_relaxed) || g_scene_blend_begin.load(std::memory_order_relaxed) || t_dr_pending == l ||
        g_dw_pending.load(std::memory_order_acquire)) return false; // a descriptor written but not applied yet may be one it reads
    g.replay = g_rp_frame.load(std::memory_order_acquire);
    g.revision = g_operation_revision.load(std::memory_order_acquire);
    GetLiveSelection(&g.depth, &g.color);
    const bool vpj = g_vpj_ever.load(std::memory_order_relaxed);
    g.sample = vpj ? g_vpj.load(std::memory_order_acquire) : 0;
    g.hooks = g_shader_hooks_plain.load(std::memory_order_acquire);
    g.derived = g_derived_n.load(std::memory_order_acquire);
    g.submitted = g_vpj_submitted_rev.load(std::memory_order_acquire);
    g.rate = g_coarse.load(std::memory_order_relaxed);
    g.side = g_side_added_frame.load(std::memory_order_acquire);
    g.flags = (vpj && (g.sample || g_vpj_recordings.load(std::memory_order_acquire)) ? 1u : 0u) |
              (g_de_on.load(std::memory_order_relaxed) ? 2u : 0u) | (g_coarse_ever.load(std::memory_order_relaxed) ? 4u : 0u) |
              (g_scene_corner_wanted.load(std::memory_order_relaxed) ? 8u : 0u);
    return true;
}
bool run_lanes_idle(const void* set, uint64_t pipeline)
{
    if (!set) return true;
    for (const auto& lane : static_cast<const ShaderHooks*>(set)->lane)
        if (lane && !lane->IdleForDraw(pipeline)) return false;
    return true;
}
// The recording's state for the thread that records it, without the registry lock: the list is being used by this very
// call, so its entry cannot go away, and any entry replaced elsewhere empties the cache first.
const ListCacheEntry* run_list(const void* l)
{
    if (g_retire_gen.load(std::memory_order_acquire) != t_list_cache_gen) return nullptr;
    for (const auto& e : t_list_cache) if (e.key == l) return e.ls ? &e : nullptr;
    return nullptr;
}
void file_run_locked(ListState& ls, na_object_id id)
{
    auto& run = ls.run;
    const uint32_t n = run.n;
    run.n = 0;
    uint32_t draws = 0, copies = 0, ops = 0;
    uint64_t vertices = 0, replay_vertices = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto kind = run.calls[i].kind;
        if (kind == RecordedRun::Draw || kind == RecordedRun::DrawIndexed) {
            ++draws;
            vertices += run.calls[i].a * (run.calls[i].b ? run.calls[i].b : 1);
            if (run.calls[i].count) ++copies;
            else replay_vertices += run.calls[i].a / 3 * 3 * run.calls[i].b;
        }
        if (kind != RecordedRun::IndexBuffer && kind != RecordedRun::VertexBuffer) ++ops;
    }
    Rec r;
    r.list = id;
    r.gen = ls.generation_known.load() ? ls.generation.load() : NA_UNKNOWN_U64;
    if (!ls.recording_observed.load() || !ls.coverage_complete.load() || r.gen == NA_UNKNOWN_U64) r.flags |= NA_EVF_METHOD_UNOBSERVED;
    uint64_t op = ops ? ls.op_index.fetch_add(ops) : 0;
    const uint64_t first_op = op;
    if (ops) ls.NoteWork();
    struct Place { na_object_id resource = 0; uint64_t offset = 0; bool known = false; } places[RecordedRun::kMax];
    {
        std::lock_guard<std::mutex> bind(ls.bind_m);
        for (uint32_t i = 0; i < n; ++i) {
            const auto& c = run.calls[i];
            switch (c.kind) {
            case RecordedRun::Draw:
            case RecordedRun::DrawIndexed: ++op; break;
            case RecordedRun::ConstantView: {
                ++op;
                auto& p = places[i];
                shadow_arg_locked(ls, 0, c.param, 2, c.a);
                p.known = resolve_va_locked(c.a, &p.resource, &p.offset);
                note_root_cbv_locked(ls, 0, c.param, op, p.known, p.resource, p.offset);
                break;
            }
            case RecordedRun::Constants: ++op; shadow_arg_locked(ls, 0, c.param, 5, 0, c.data, c.count, c.dest); break;
            case RecordedRun::IndexBuffer:
                if (ls.raster_tracking) {
                    ls.index_buffer = {c.a, static_cast<UINT>(c.b), static_cast<DXGI_FORMAT>(c.b >> 32)};
                    ls.index_known = true;
                }
                break;
            case RecordedRun::VertexBuffer:
                if (ls.raster_tracking) {
                    ls.vertex_buffers[c.param] = {c.a, static_cast<UINT>(c.b), static_cast<UINT>(c.b >> 32)};
                    ls.vertex_mask |= 1u << c.param;
                }
                break;
            }
        }
        if (draws) {
            note_draw_locked(&ls, draws);
            if (run.note.scene) ls.vpj_scene_draws += draws;
            if (run.note.depth_write) ls.de.write(run.globals.depth, run.note.depth_func, draws);
        }
    }
    if (draws) {
        if (run.note.scene) g_vpj_draws.fetch_add(draws, std::memory_order_relaxed);
        if (run.note.filter_skip) g_hot_skipped.fetch_add(draws, std::memory_order_relaxed);
        if (run.globals.replay) replay_note_run(run.note, draws, copies, replay_vertices);
        g_run_draws.fetch_add(draws, std::memory_order_relaxed);
    }
    g_run_binds.fetch_add(n - draws, std::memory_order_relaxed);
    g_run_files.fetch_add(1, std::memory_order_relaxed);
    if (na::observe_internal::OpSkipped(NA_OP_SET_ROOT_VIEW)) { // nothing read stands between the draws: one event says them all
        r.op_index = op;
        if (draws) emit_op(r, NA_OP_DRAW, {vertices, 1, draws});
        return;
    }
    r.op_index = first_op;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& c = run.calls[i];
        switch (c.kind) {
        case RecordedRun::Draw: ++r.op_index; emit_op(r, NA_OP_DRAW, {c.a, c.b}); break;
        case RecordedRun::DrawIndexed: ++r.op_index; emit_op(r, NA_OP_DRAW_INDEXED, {c.a, c.b}); break;
        case RecordedRun::ConstantView: ++r.op_index; emit_root_view(r, places[i].known, places[i].resource, places[i].offset, c.param, NA_DESC_CBV, 0); break;
        case RecordedRun::Constants:
            ++r.op_index;
            emit_op(r, NA_OP_SET_ROOT_CONSTANTS, {c.param, c.dest, c.count, 0}, c.data, c.count * 4u, 4u, 0, NA_GROUP_CPU_CONSTANTS);
            break;
        default: break;
        }
    }
}
// The place for one more call of this thread on this list (or `room` of them), or nullptr: it takes the full path.
RecordedRun::Call* run_place(const ListCacheEntry& e, bool draw, uint32_t room = 1)
{
    auto& run = e.ls->run;
    if (run.owner.load(std::memory_order_relaxed) != &t_run_self) {
        if (draw || run.n) return nullptr; // another thread recorded here last: the full path files its calls
        run.owner.store(&t_run_self, std::memory_order_relaxed);
        run.same_draw = false;
    }
    if (run.n + room > RecordedRun::kMax) {
        std::shared_lock<RegistryLock> lock(g_m);
        file_run_locked(*e.ls, e.id);
    }
    auto* const c = &run.calls[run.n];
    for (uint32_t i = 0; i < room; ++i) c[i] = {};
    return c;
}
// Writes the call down when it needs nothing else from us. The caller then only passes it to the driver.
template <uint32_t Slot, typename... A>
bool run_takes(GL* l, A... a)
{
    using K = RecordedRun;
    if (!g_runs_on.load(std::memory_order_relaxed) || !na::observe_internal::Started()) return false;
    constexpr bool draw = Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced;
    const ListCacheEntry* const e = run_list(l);
    if (!e) return draw ? run_refused(RunMoved::Object) : false; // some object retired since: every cached entry is looked up again
    const auto args = std::make_tuple(a...);
    uint32_t written = 1;
    if constexpr (draw) {
        [[maybe_unused]] bool copy = false;
        const auto& run = e->ls->run;
        if (run.owner.load(std::memory_order_relaxed) != &t_run_self || !run.same_draw) return false;
        if (run.note.mesh_only && drawn_vertices(std::get<0>(args), std::get<1>(args)) <= kVpjFullScreenVertices) return run_refused(RunMoved::FullScreen);
        RunGlobals now;
        if (!run_globals(l, now)) return run_refused(RunMoved::Busy);
        if (!now.Same(run.globals)) return run_refused(run_moved(run.globals, now));
        if (!run_lanes_idle(now.hooks, run.note.pipeline)) return run_refused(RunMoved::Lanes);
        if (now.replay) {
            PassOver over;
            if constexpr (Slot == sl::list::DrawIndexedInstanced)
                over = replay_passes_over(run, now.replay, true, std::get<0>(args), std::get<1>(args), std::get<2>(args), std::get<3>(args), std::get<4>(args));
            else over = replay_passes_over(run, now.replay, false, std::get<0>(args), std::get<1>(args), std::get<2>(args), 0, std::get<3>(args));
            if (over == PassOver::No) return run_refused(RunMoved::Replay);
            copy = over == PassOver::Copy;
        }
        auto* const c = run_place(*e, true);
        if (!c) return false;
        c->kind = Slot == sl::list::DrawInstanced ? K::Draw : K::DrawIndexed;
        c->count = copy ? 1 : 0;
        c->a = std::get<0>(args);
        c->b = std::get<1>(args);
    } else if constexpr (Slot == sl::list::SetGraphicsRootConstantBufferView) {
        auto* const c = run_place(*e, false);
        if (!c) return false;
        c->kind = K::ConstantView;
        c->param = std::get<0>(args);
        c->a = std::get<1>(args);
    } else if constexpr (Slot == sl::list::SetGraphicsRoot32BitConstant || Slot == sl::list::SetGraphicsRoot32BitConstants) {
        const UINT count = Slot == sl::list::SetGraphicsRoot32BitConstant ? 1u : static_cast<UINT>(std::get<1>(args));
        if (!count || count > 4) return false;
        const void* data = nullptr;
        UINT dest = 0;
        if constexpr (Slot == sl::list::SetGraphicsRoot32BitConstant) { data = &std::get<1>(args); dest = std::get<2>(args); }
        else { data = std::get<2>(args); dest = std::get<3>(args); }
        if (!data) return false;
        auto* const c = run_place(*e, false);
        if (!c) return false;
        c->kind = K::Constants;
        c->param = std::get<0>(args);
        c->count = static_cast<uint8_t>(count);
        c->dest = dest;
        std::memcpy(c->data, data, count * 4u);
    } else if constexpr (Slot == sl::list::IASetIndexBuffer) {
        const D3D12_INDEX_BUFFER_VIEW* const view = std::get<0>(args);
        if (!view) return false;
        auto* const c = run_place(*e, false);
        if (!c) return false;
        e->ls->run.reads.index = view->BufferLocation;
        e->ls->run.reads.index_known = true;
        c->kind = K::IndexBuffer;
        c->a = view->BufferLocation;
        c->b = view->SizeInBytes | (static_cast<uint64_t>(view->Format) << 32);
    } else {
        static_assert(Slot == sl::list::IASetVertexBuffers, "a slot with no written-down form");
        const D3D12_VERTEX_BUFFER_VIEW* const views = std::get<2>(args);
        const UINT first = std::get<0>(args), count = std::get<1>(args); // one written-down call a slot
        if (!views || !count || count > 8 || first > 32 - count) return false;
        auto* const c = run_place(*e, false, count);
        if (!c) return false;
        for (UINT i = 0; i < count; ++i) {
            e->ls->run.reads.vertex[first + i] = views[i].BufferLocation;
            e->ls->run.reads.vertex_mask |= 1u << (first + i);
            c[i].kind = K::VertexBuffer;
            c[i].param = first + i;
            c[i].a = views[i].BufferLocation;
            c[i].b = views[i].SizeInBytes | (static_cast<uint64_t>(views[i].StrideInBytes) << 32);
        }
        written = count;
    }
    e->ls->run.n += written;
    return true;
}
// Around a draw looked at in full: what lies outside is read before it, so that a change during it is seen by the next.
struct RunLook {
    GL* list;
    RunGlobals before;
    bool open;
    RunLook(GL* l, bool look) : list(look ? l : nullptr), open(look && run_globals(l, before)) { if (look) t_run_note = {}; }
    ~RunLook()
    {
        if (!list || !g_runs_on.load(std::memory_order_relaxed)) return;
        const RunNote note = t_run_note;
        const ListCacheEntry* const e = run_list(list);
        const RunStop stop = !open || !e ? RunStop::Outside : !note.viewport ? RunStop::Viewport : !note.reads ? RunStop::Reads :
                             !run_lanes_idle(before.hooks, note.pipeline) ? RunStop::Lanes : RunStop::Ready;
        g_run_full[size_t(stop)].fetch_add(1, std::memory_order_relaxed);
        if (stop != RunStop::Ready || e->ls->run.n) return;
        auto& run = e->ls->run;
        run.owner.store(&t_run_self, std::memory_order_relaxed);
        run.globals = before;
        run.note = note;
        run.same_draw = true;
    }
    RunLook(const RunLook&) = delete;
    RunLook& operator=(const RunLook&) = delete;
};

template <uint32_t Slot, typename R, typename... A>
struct ListHook<Slot, R(A...)> {
    using Pfn = R(STDMETHODCALLTYPE*)(GL*, A...);
    static inline void* orig[kThunks] = {};
    template <uint32_t I>
    static R STDMETHODCALLTYPE thunk(GL* l, A... a)
    {
        na::hooking::variants::CallScope scope(l, Slot);
        const CostScope cost(Slot, scope.outermost && !t_host_work);
        const auto native_fn = reinterpret_cast<Pfn>(orig[I]);
        constexpr bool kRunDraw = Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced;
        // VARIANT: referee/dx12-draw-runs: no locked instruction of ours behind the driver's.
        if constexpr (kRunDraw || Slot == sl::list::SetGraphicsRootConstantBufferView || Slot == sl::list::SetGraphicsRoot32BitConstant ||
                      Slot == sl::list::SetGraphicsRoot32BitConstants || Slot == sl::list::IASetIndexBuffer || Slot == sl::list::IASetVertexBuffers)
            if (scope.outermost && !scope.ambiguous && !t_host_work && run_takes<Slot>(l, a...)) {
                if constexpr (kRunDraw) { const HostWorkScope runtime; native_fn(l, a...); }
                else native_fn(l, a...);
                return;
            }
        [[maybe_unused]] const RunLook look(l, kRunDraw && scope.outermost && !scope.ambiguous && !t_host_work);
        const bool centred_look = scope.outermost && !scope.ambiguous && na::game_msaa::Ever();
        const auto fn = [native_fn, centred_look](GL* forwarded_list,auto... arguments)->R {
            (void)centred_look;
            if constexpr(Slot==sl::list::DrawInstanced||Slot==sl::list::DrawIndexedInstanced||
                         Slot==sl::list::Dispatch||Slot==sl::list::ExecuteIndirect||Slot==sl::list::ExecuteBundle) {
                // Runtime/debug/wrapping layers can forward this call through
                // another command-list identity. It is still ONE game command.
                // Do not jitter/rebind/reconstruct that internal forwarding a
                // second time; observe the outer call after it returns.
                const HostWorkScope runtime;
                return native_fn(forwarded_list,arguments...);
            }else if constexpr(Slot==sl::list::ResourceBarrier){
                struct Nest{Nest(){++t_barrier_nest;}~Nest(){--t_barrier_nest;}}nest;
                return centred_barriers(centred_look, native_fn, forwarded_list, arguments...); // VARIANT: referee/centred-samples
            }else return native_fn(forwarded_list,arguments...);
        };
        // VARIANT: referee/centred-samples. Ahead of every early way out below, and for our own recordings too: the
        // rule belongs to the picture, whoever moves it.
        [[maybe_unused]] CentredCall centred;
        if (scope.outermost && !scope.ambiguous && na::game_msaa::Ever()) {
            [[maybe_unused]] const auto args = std::forward_as_tuple(a...);
            if constexpr (Slot == sl::list::OMSetRenderTargets)
                centred_targets(l, std::get<0>(args) ? std::get<1>(args) : nullptr, std::get<3>(args));
            else if constexpr (Slot == sl::list::BeginRenderPass)
                centred_targets(l, std::get<0>(args) && std::get<1>(args) ? &std::get<1>(args)->cpuDescriptor : nullptr,
                                std::get<2>(args) ? &std::get<2>(args)->cpuDescriptor : nullptr);
            else if constexpr (Slot == sl::list::ClearDepthStencilView) {
                centred.Begin(l, centred_need(&std::get<0>(args)));
                centred_drawn(l, &std::get<0>(args), true);
            } else if constexpr (Slot == sl::list::Close)
                centred_settle(l); // the next recording starts on the standard positions
            else if constexpr (Slot == sl::list::CopyResource)
                centred.Begin(l, centred_need(std::get<1>(args)));
            else if constexpr (Slot == sl::list::ResolveSubresource)
                centred.Begin(l, centred_need(std::get<2>(args)));
            else if constexpr (Slot == sl::list::ResolveSubresourceRegion)
                centred.Begin(l, centred_need(std::get<4>(args)));
            else if constexpr (Slot == sl::list::CopyTextureRegion) {
                if (std::get<4>(args)) centred.Begin(l, centred_need(std::get<4>(args)->pResource));
            } // ResourceBarrier: centred_barriers, where the call is passed on
        }
        const auto draw_with_capture = [&]([[maybe_unused]] bool stable_bindings, auto... arguments)->R {
            if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced) {
                if (stable_bindings && !t_host_work && scope.outermost && !scope.ambiguous) {
                    if (const auto begin = g_scene_blend_begin.load(std::memory_order_acquire)) {
                        const auto end = g_scene_blend_end.load(std::memory_order_relaxed);
                        void* sample = nullptr;
                        { const HostWorkScope own; sample = begin(l); }
                        fn(l, arguments...);
                        if (sample) { const HostWorkScope own; end(l, sample); }
                        return;
                    }
                }
            }
            return fn(l, arguments...);
        };
        if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced || Slot == sl::list::Dispatch ||
                      Slot == sl::list::ExecuteIndirect || Slot == sl::list::ExecuteBundle)
            if (t_dr_pending == l && !t_host_work && scope.outermost && !scope.ambiguous) depth_pending_before(l);
        if constexpr (Slot == sl::list::RSSetViewports || Slot == sl::list::Reset)
            if (scope.outermost && !scope.ambiguous) vpj_viewports_replaced(l, Slot == sl::list::Reset);
        if constexpr (Slot == sl::list::ResourceBarrier) {
            if(scope.outermost && !scope.ambiguous)if(auto listener=g_barrier_listener.load())listener(l,a...);
            if(!g_full_list_tracking.load()){fn(l,a...);return;}
        }
        if constexpr (Slot == sl::list::Reset || Slot == sl::list::ClearState)
            if (scope.outermost && !scope.ambiguous) centred_forget(l);
        if constexpr (Slot == sl::list::Reset) {
            if (!g_full_list_tracking.load(std::memory_order_acquire)) {
                const R r = fn(l, a...);
                if (SUCCEEDED(r) && scope.outermost && !scope.ambiguous)
                    if (auto listener = g_reset_listener.load(std::memory_order_acquire)) listener(l);
                return r;
            }
        }
        // Live mip bias: the DRIVER gets the twin of the latched level; the OBSERVER always
        // gets the game's own object. Twins are not in the registry (no root layout, no
        // pipeline identity), so observing them blinded colour-read detection, producer
        // pipelines and the learned profile at every level except the game's own.
        constexpr bool kMipSlot = Slot == sl::list::SetPipelineState || Slot == sl::list::SetGraphicsRootSignature ||
                                  Slot == sl::list::SetComputeRootSignature || Slot == sl::list::Reset;
        uint8_t pure_indirect=0;
        if constexpr (Slot == sl::list::ExecuteIndirect) {
            if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                const auto hooks=std::atomic_load_explicit(&g_shader_hooks,std::memory_order_acquire);
                if(hooks&&hooks->lane[1])pure_indirect=indirect_draw_kind(std::get<0>(std::forward_as_tuple(a...)));
            }
        }
        if constexpr (Slot == sl::list::ExecuteBundle || Slot == sl::list::ExecuteIndirect || Slot == sl::list::BeginRenderPass) {
            if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                const auto hooks = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
                if (hooks) for (unsigned i=0;i<2;++i) if (hooks->lane[i]) {
                    // A draw-only signature inherits all resource/root/IA
                    // bindings. Other indirect signatures retain the existing
                    // native boundary, as do reconstruction/replay owners.
                    if constexpr (Slot == sl::list::ExecuteIndirect) if(i==1&&pure_indirect)continue;
                    HostWorkScope own; hooks->lane[i]->NativeBoundary(l);
                }
            }
        }
        // The render pass's own attachments, before it begins: a hook may record its work ahead of the pass, and may
        // ask that a colour attachment discarded at the start keep its contents instead (its work is in it).
        [[maybe_unused]] std::conditional_t<Slot == sl::list::BeginRenderPass, D3D12_RENDER_PASS_RENDER_TARGET_DESC[8], char> kept_rts;
        if constexpr (Slot == sl::list::BeginRenderPass) {
            if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                const auto hooks = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
                if (hooks && (hooks->lane[0] || hooks->lane[1])) {
                    auto&& args = std::forward_as_tuple(a...);
                    const UINT n = std::get<0>(args);
                    const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts = std::get<1>(args);
                    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds = std::get<2>(args);
                    ShaderOperationHook::RenderPassStart start;
                    start.continues = (std::get<3>(args) & (D3D12_RENDER_PASS_FLAG_SUSPENDING_PASS | D3D12_RENDER_PASS_FLAG_RESUMING_PASS)) != 0;
                    {
                        std::shared_lock<RegistryLock> lock(g_m);
                        na_object_id lid = 0;
                        if (ListState* ls = list_state_locked(l, &lid)) {
                            std::lock_guard<std::mutex> bl(ls->bind_m);
                            ls->pass_continues = start.continues;
                        }
                        for (UINT i = 0; rts && i < n && i < 8; ++i) {
                            uint32_t slot = 0;
                            auto* heap = heap_for_cpu_locked(rts[i].cpuDescriptor.ptr, &slot);
                            start.rt[i] = uint64_t(view_ref_locked(heap, slot).resource);
                            start.access[i] = uint32_t(rts[i].BeginningAccess.Type);
                            start.n = i + 1;
                        }
                        if (ds) {
                            uint32_t slot = 0;
                            auto* heap = heap_for_cpu_locked(ds->cpuDescriptor.ptr, &slot);
                            start.ds = uint64_t(view_ref_locked(heap, slot).resource);
                        }
                    }
                    for (unsigned i = 0; i < 2; ++i) if (hooks->lane[i]) { HostWorkScope own; hooks->lane[i]->BeforeRenderPass(l, start); }
                    bool kept = false;
                    for (uint32_t i = 0; i < start.n; ++i)
                        kept = kept || (start.preserve[i] && rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD);
                    if (kept) {
                        for (uint32_t i = 0; i < start.n; ++i) {
                            kept_rts[i] = rts[i];
                            if (start.preserve[i] && rts[i].BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD)
                                kept_rts[i].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
                        }
                        std::get<1>(args) = kept_rts; // passed on (and observed) with the kept attachments
                    }
                }
            }
        }
        if constexpr (Slot == sl::list::Close) {
            if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                const auto hooks = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
                if (hooks && g_runs_on.load(std::memory_order_relaxed)) {
                    // The hooks read what the list holds. Calls another thread wrote down last are filed first
                    // (list_state_locked leaves them alone, and a list may be closed on another thread).
                    std::shared_lock<RegistryLock> lock(g_m);
                    na_object_id id = 0;
                    recording_state_locked(l, &id);
                }
                if (hooks) for (const auto& hook : hooks->lane) if (hook) {
                    HostWorkScope own; hook->Closing(l);
                }
            }
            // After every Closing hook (one may still read this list's positions).
            if (!t_host_work && scope.outermost && !scope.ambiguous) replay_on_close(l);
        }
        if constexpr (kMipSlot) {
            const std::tuple<std::decay_t<A>...> game{a...}; // what the game passed
            {
                auto&& t = std::forward_as_tuple(a...);
                if constexpr (Slot == sl::list::SetPipelineState) mip_on_pso(l, std::get<0>(t));
                else if constexpr (Slot == sl::list::Reset) mip_on_reset(l, std::get<1>(t));
                else mip_on_rs(l, std::get<0>(t));
            }
            if constexpr (std::is_void_v<R>) {
                fn(l, a...);
                if (scope.outermost && !scope.ambiguous) std::apply([&](auto... g) { On<Slot>::run(l, g...); }, game);
                return;
            } else {
                const R r = fn(l, a...);
                if constexpr (Slot == sl::list::Reset)
                    if (SUCCEEDED(r) && scope.outermost && !scope.ambiguous)
                        if (auto listener = g_reset_listener.load(std::memory_order_acquire)) listener(l);
                if (scope.outermost && !scope.ambiguous) std::apply([&](auto... g) { On<Slot>::run(l, r, g...); }, game);
                return r;
            }
        } else
        if constexpr (std::is_void_v<R>) {
            if constexpr (Slot == sl::list::OMSetRenderTargets)
                if (scope.outermost && !scope.ambiguous) capture_raster_targets(l, a...);
            if constexpr (Slot == sl::list::ResourceBarrier)
                if (scope.outermost && !scope.ambiguous) before_read_transition(l, a...);
            if constexpr (Slot == sl::list::CopyResource || Slot == sl::list::ResolveSubresource || Slot == sl::list::CopyTextureRegion) {
                if (scope.outermost && !scope.ambiguous) {
                    auto args = std::forward_as_tuple(a...);
                    if constexpr (Slot == sl::list::CopyResource) before_texture_copy(l, std::get<0>(args), std::get<1>(args));
                    else if constexpr (Slot == sl::list::ResolveSubresource) before_texture_copy(l, std::get<0>(args), std::get<2>(args));
                    else if (std::get<0>(args) && std::get<4>(args)) before_texture_copy(l, std::get<0>(args)->pResource, std::get<4>(args)->pResource);
                }
            }
            if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced || Slot == sl::list::Dispatch)
                if (scope.outermost && !scope.ambiguous) { const CostScope c(kCostShaderUse); before_shader_use(l, Slot == sl::list::Dispatch); }
            if constexpr(Slot==sl::list::ExecuteIndirect)
                if(scope.outermost && !scope.ambiguous){ const CostScope c(kCostShaderUse); before_shader_use(l,false,true); }
            // Depth refresh and scene reconstruction can both restore the
            // original viewports. Choose the raster for the draw that follows.
            if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced ||
                          Slot == sl::list::ExecuteIndirect || Slot == sl::list::ExecuteBundle)
                if (!t_host_work && scope.outermost && !scope.ambiguous) {
                    const CostScope c(kCostVpj);
                    uint64_t vertices = 0; // an indirect draw or a bundle does not say: never taken for a mesh reader
                    if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced)
                        vertices = drawn_vertices(std::get<0>(std::forward_as_tuple(a...)), std::get<1>(std::forward_as_tuple(a...)));
                    vpj_before_draw(l, vertices);
                    // VARIANT: referee/depth-reading-screen-pass: this draw reads the game's own depth, not the twin.
                    if (t_side_real_depth == l) {
                        t_side_real_depth = nullptr;
                        if (const auto listen = g_dr_real_depth_listener.load(std::memory_order_acquire)) { HostWorkScope own; listen(l); }
                    }
                }
            if constexpr(Slot==sl::list::ExecuteIndirect) {
                if(pure_indirect) {
                    const auto hooks=std::atomic_load_explicit(&g_shader_hooks,std::memory_order_acquire);
                    if(hooks&&hooks->lane[1]) {
                        ShaderCall call;call.kind=pure_indirect==1?ShaderKind::Draw:ShaderKind::DrawIndexed;call.indirect=true;
                        ShaderScope saved;
                        {HostWorkScope own;saved=hooks->lane[1]->Before(l,call);}
                        if(saved.action!=ShaderAction::Replaced){fn(l,a...);On<Slot>::run(l,a...);}
                        {HostWorkScope own;hooks->lane[1]->After(l,call,saved);}
                        return;
                    }
                }
            }
            if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced || Slot == sl::list::Dispatch) {
                if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                    const auto hooks = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
                    if (hooks) {
                        ShaderCall call;
                        if constexpr (Slot == sl::list::Dispatch) call.kind = ShaderKind::Dispatch;
                        else if constexpr (Slot == sl::list::DrawInstanced) call.kind = ShaderKind::Draw;
                        else call.kind = ShaderKind::DrawIndexed;
                        size_t arg_index = 0;
                        ((call.args[arg_index++] = static_cast<int64_t>(a)), ...);
                        ShaderScope saved[2];
                        unsigned entered = 0;
                        bool replaced = false;
                        for (unsigned i = 0; i < 2; ++i) {
                            entered = i + 1;
                            if (!hooks->lane[i]) continue;
                            { const CostScope c(kCostLaneBefore); HostWorkScope own; saved[i] = hooks->lane[i]->Before(l, call); }
                            if (saved[i].action == ShaderAction::Replaced) { replaced = true; break; }
                        }
                        if (!replaced) {
                            [[maybe_unused]] const bool stable = !saved[0].state && !saved[1].state;
                            if constexpr (Slot == sl::list::Dispatch) {
                                { const CostScope c(kCostDriver); fn(l, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2])); }
                                { const CostScope c(kCostRun); On<Slot>::run(l, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2])); }
                            } else if constexpr (Slot == sl::list::DrawInstanced) {
                                { const CostScope c(kCostDriver); draw_with_capture(stable, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), UINT(call.args[3])); }
                                { const CostScope c(kCostRun); On<Slot>::run(l, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), UINT(call.args[3])); }
                            } else {
                                { const CostScope c(kCostDriver); draw_with_capture(stable, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), INT(call.args[3]), UINT(call.args[4])); }
                                { const CostScope c(kCostRun); On<Slot>::run(l, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), INT(call.args[3]), UINT(call.args[4])); }
                            }
                        } // A skipped native command is NOT emitted as an executed game draw/write.
                        bool native_bindings = !replaced;
                        for (unsigned i = entered; i > 0; --i) if (hooks->lane[i - 1]) {
                            native_bindings = native_bindings && !saved[i - 1].state;
                            const CostScope c(kCostLaneAfter); HostWorkScope own; hooks->lane[i - 1]->After(l, call, saved[i - 1]);
                        }
                        if constexpr (Slot == sl::list::DrawInstanced)
                            if (native_bindings) replay_after_draw(l, false, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), 0, UINT(call.args[3]));
                        if constexpr (Slot == sl::list::DrawIndexedInstanced)
                            if (native_bindings) replay_after_draw(l, true, UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), INT(call.args[3]), UINT(call.args[4]));
                        return;
                    }
                }
            }
            if constexpr (Slot == sl::list::ClearRenderTargetView || Slot == sl::list::ClearDepthStencilView ||
                          Slot == sl::list::CopyResource || Slot == sl::list::CopyTextureRegion || Slot == sl::list::ResolveSubresource) {
                if constexpr (Slot == sl::list::ClearDepthStencilView) {
                    if (!t_host_work && scope.outermost && !scope.ambiguous) {
                        const auto listen = g_depth_clear_listener.load(std::memory_order_acquire);
                        const auto args = std::forward_as_tuple(a...);
                        if (listen && (std::get<1>(args) & D3D12_CLEAR_FLAG_DEPTH)) listen(l, cpu_ref(std::get<0>(args)).resource);
                    }
                }
                if (!t_host_work && scope.outermost && !scope.ambiguous) {
                    const auto hooks = std::atomic_load_explicit(&g_texture_hooks, std::memory_order_acquire);
                    const auto trace = g_texture_trace_listener.load(std::memory_order_relaxed);
                    if (trace || (hooks && (hooks->lane[0] || hooks->lane[1]))) {
                        TextureCall call;
                        const auto args = std::forward_as_tuple(a...);
                        if constexpr (Slot == sl::list::ClearRenderTargetView) {
                            call.kind = TextureKind::ClearColor; call.target = std::get<0>(args);
                            call.target_id = cpu_ref(call.target).resource;
                            if (std::get<1>(args)) std::memcpy(call.color, std::get<1>(args), sizeof call.color);
                            call.rect_count = std::get<2>(args); call.rects = std::get<3>(args);
                        } else if constexpr (Slot == sl::list::ClearDepthStencilView) {
                            call.kind = TextureKind::ClearDepth; call.target = std::get<0>(args);
                            call.target_id = cpu_ref(call.target).resource; call.flags = std::get<1>(args);
                            call.depth = std::get<2>(args); call.stencil = std::get<3>(args);
                            call.rect_count = std::get<4>(args); call.rects = std::get<5>(args);
                        } else if constexpr (Slot == sl::list::CopyResource) {
                            call.kind = TextureKind::Copy; call.destination = std::get<0>(args); call.source = std::get<1>(args);
                        } else if constexpr (Slot == sl::list::CopyTextureRegion) {
                            call.kind = TextureKind::CopyRegion;
                            if (std::get<0>(args)) call.destination_location = *std::get<0>(args);
                            if (std::get<4>(args)) call.source_location = *std::get<4>(args);
                            call.destination = call.destination_location.pResource; call.source = call.source_location.pResource;
                            call.x = std::get<1>(args); call.y = std::get<2>(args); call.z = std::get<3>(args); call.box = std::get<5>(args);
                        } else {
                            call.kind = TextureKind::Resolve; call.destination = std::get<0>(args); call.destination_sub = std::get<1>(args);
                            call.source = std::get<2>(args); call.source_sub = std::get<3>(args); call.format = std::get<4>(args);
                        }
                        ShaderScope saved[2];
                        unsigned entered = 0;
                        bool replaced = false;
                        for (unsigned i = 0; i < 2; ++i) {
                            entered = i + 1;
                            if (!hooks || !hooks->lane[i]) continue;
                            { HostWorkScope own; saved[i] = hooks->lane[i]->Before(l, call); }
                            if (saved[i].action == ShaderAction::Replaced) { replaced = true; break; }
                        }
                        if (!replaced) {
                            fn(l, a...);
                            if constexpr (Slot == sl::list::CopyResource || Slot == sl::list::CopyTextureRegion || Slot == sl::list::ResolveSubresource)
                                after_texture_copy(l, call.destination);
                            On<Slot>::run(l, a...);
                            if (trace) { const HostWorkScope own; trace(l, call); }
                        }
                        for (unsigned i = entered; i > 0; --i) if (hooks && hooks->lane[i - 1]) {
                            HostWorkScope own; hooks->lane[i - 1]->After(l, call, saved[i - 1]);
                        }
                        return;
                    }
                }
            }
            { const CostScope c(kCostDriver); draw_with_capture(true, a...); }
            if constexpr (Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced)
                if (!t_host_work && scope.outermost && !scope.ambiguous) {
                    const auto args = std::forward_as_tuple(a...);
                    if constexpr (Slot == sl::list::DrawIndexedInstanced)
                        replay_after_draw(l, true, std::get<0>(args), std::get<1>(args), std::get<2>(args), std::get<3>(args), std::get<4>(args));
                    else
                        replay_after_draw(l, false, std::get<0>(args), std::get<1>(args), std::get<2>(args), 0, std::get<3>(args));
                }
            if constexpr (Slot == sl::list::CopyResource || Slot == sl::list::ResolveSubresource || Slot == sl::list::CopyTextureRegion) {
                if (scope.outermost && !scope.ambiguous) {
                    auto args = std::forward_as_tuple(a...);
                    if constexpr (Slot == sl::list::CopyTextureRegion) { if (std::get<0>(args)) after_texture_copy(l, std::get<0>(args)->pResource); }
                    else after_texture_copy(l, std::get<0>(args));
                }
            }
            if (scope.outermost && !scope.ambiguous) On<Slot>::run(l, a...);
            if constexpr (Slot == sl::list::EndRenderPass)
                if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                    bool continues = false;
                    with_list_state(l, [&](ListState& ls) {
                        std::lock_guard<std::mutex> bl(ls.bind_m);
                        continues = std::exchange(ls.pass_continues, false);
                    });
                    const auto hooks = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
                    if (hooks && !continues) for (unsigned i = 0; i < 2; ++i) if (hooks->lane[i]) { HostWorkScope own; hooks->lane[i]->AfterRenderPass(l); }
                }
            if constexpr (Slot == sl::list::ResourceBarrier)
                if (scope.outermost && !scope.ambiguous && !t_barrier_nest) after_depth_readable(l, a...);
        } else {
            const R r = fn(l, a...);
            if (scope.outermost && !scope.ambiguous) On<Slot>::run(l, r, a...);
            return r;
        }
    }
    static inline void* thunks[kThunks] = {reinterpret_cast<void*>(&thunk<0>), reinterpret_cast<void*>(&thunk<1>),
                                           reinterpret_cast<void*>(&thunk<2>), reinterpret_cast<void*>(&thunk<3>)};
    static na::hooking::variants::SlotSpec spec() { return {Slot, kThunks, thunks, orig}; }
};

bool register_list_slots()
{
    namespace L = sl::list;
    const na::hooking::variants::SlotSpec specs[] = {
        ListHook<L::Close, HRESULT()>::spec(),
        ListHook<L::Reset, HRESULT(ID3D12CommandAllocator*, ID3D12PipelineState*)>::spec(),
        ListHook<L::DrawInstanced, void(UINT, UINT, UINT, UINT)>::spec(),
        ListHook<L::BeginQuery,void(ID3D12QueryHeap*,D3D12_QUERY_TYPE,UINT)>::spec(),
        ListHook<L::EndQuery,void(ID3D12QueryHeap*,D3D12_QUERY_TYPE,UINT)>::spec(),
        ListHook<L::DrawIndexedInstanced, void(UINT, UINT, UINT, INT, UINT)>::spec(),
        ListHook<L::Dispatch, void(UINT, UINT, UINT)>::spec(),
        ListHook<L::CopyBufferRegion, void(ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64)>::spec(),
        ListHook<L::CopyTextureRegion, void(const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>::spec(),
        ListHook<L::CopyResource, void(ID3D12Resource*, ID3D12Resource*)>::spec(),
        ListHook<L::ResolveSubresource, void(ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT)>::spec(),
        ListHook<L::IASetPrimitiveTopology, void(D3D12_PRIMITIVE_TOPOLOGY)>::spec(),
        ListHook<L::ClearState,void(ID3D12PipelineState*)>::spec(),
        ListHook<L::SOSetTargets, void(UINT, UINT, const D3D12_STREAM_OUTPUT_BUFFER_VIEW*)>::spec(),
        ListHook<L::SetPredication,void(ID3D12Resource*,UINT64,D3D12_PREDICATION_OP)>::spec(),
        ListHook<L::IASetVertexBuffers,void(UINT,UINT,const D3D12_VERTEX_BUFFER_VIEW*)>::spec(),
        ListHook<L::IASetIndexBuffer,void(const D3D12_INDEX_BUFFER_VIEW*)>::spec(),
        ListHook<L::OMSetBlendFactor,void(const FLOAT*)>::spec(),
        ListHook<L::OMSetStencilRef,void(UINT)>::spec(),
        ListHook<L::RSSetViewports, void(UINT, const D3D12_VIEWPORT*)>::spec(),
        ListHook<L::RSSetScissorRects, void(UINT, const D3D12_RECT*)>::spec(),
        ListHook<L::SetPipelineState, void(ID3D12PipelineState*)>::spec(),
        ListHook<L::ResourceBarrier, void(UINT, const D3D12_RESOURCE_BARRIER*)>::spec(),
        ListHook<L::ExecuteBundle, void(ID3D12GraphicsCommandList*)>::spec(),
        ListHook<L::SetDescriptorHeaps, void(UINT, ID3D12DescriptorHeap* const*)>::spec(),
        ListHook<L::SetComputeRootSignature, void(ID3D12RootSignature*)>::spec(),
        ListHook<L::SetGraphicsRootSignature, void(ID3D12RootSignature*)>::spec(),
        ListHook<L::SetComputeRootDescriptorTable, void(UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>::spec(),
        ListHook<L::SetGraphicsRootDescriptorTable, void(UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>::spec(),
        ListHook<L::SetComputeRoot32BitConstant, void(UINT, UINT, UINT)>::spec(),
        ListHook<L::SetGraphicsRoot32BitConstant, void(UINT, UINT, UINT)>::spec(),
        ListHook<L::SetComputeRoot32BitConstants, void(UINT, UINT, const void*, UINT)>::spec(),
        ListHook<L::SetGraphicsRoot32BitConstants, void(UINT, UINT, const void*, UINT)>::spec(),
        ListHook<L::SetComputeRootConstantBufferView, void(UINT, D3D12_GPU_VIRTUAL_ADDRESS)>::spec(),
        ListHook<L::SetGraphicsRootConstantBufferView, void(UINT, D3D12_GPU_VIRTUAL_ADDRESS)>::spec(),
        ListHook<L::SetComputeRootShaderResourceView, void(UINT, D3D12_GPU_VIRTUAL_ADDRESS)>::spec(),
        ListHook<L::SetGraphicsRootShaderResourceView, void(UINT, D3D12_GPU_VIRTUAL_ADDRESS)>::spec(),
        ListHook<L::SetComputeRootUnorderedAccessView, void(UINT, D3D12_GPU_VIRTUAL_ADDRESS)>::spec(),
        ListHook<L::SetGraphicsRootUnorderedAccessView, void(UINT, D3D12_GPU_VIRTUAL_ADDRESS)>::spec(),
        ListHook<L::OMSetRenderTargets, void(UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>::spec(),
        ListHook<L::ClearDepthStencilView, void(D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*)>::spec(),
        ListHook<L::ClearRenderTargetView, void(D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*)>::spec(),
        ListHook<L::ClearUnorderedAccessViewUint, void(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const UINT*, UINT, const D3D12_RECT*)>::spec(),
        ListHook<L::ClearUnorderedAccessViewFloat, void(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource*, const FLOAT*, UINT, const D3D12_RECT*)>::spec(),
        ListHook<L::DiscardResource, void(ID3D12Resource*, const D3D12_DISCARD_REGION*)>::spec(),
        ListHook<L::ExecuteIndirect, void(ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64)>::spec(),
    };
    std::vector<na::hooking::variants::SlotSpec> remaining;
    for (const auto& spec : specs) if ((spec.slot != L::Reset || !g_reset_registered) &&
        (spec.slot!=L::ResourceBarrier || !g_barriers_registered)) remaining.push_back(spec);
    const bool ok = na::hooking::variants::Register(na::hooking::variants::Kind::CommandList, remaining.data(),
                                                    static_cast<uint32_t>(remaining.size()));
    if (ok) { g_reset_registered = true; g_barriers_registered=true;g_full_list_tracking.store(true, std::memory_order_release); }
    return ok;
}
// Render passes: optional, own kind (snapshotted only through a List4 pointer).
bool register_list4_slots()
{
    namespace L = sl::list;
    const na::hooking::variants::SlotSpec specs[] = {
        ListHook<L::BeginRenderPass, void(UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*,
                                          D3D12_RENDER_PASS_FLAGS)>::spec(),
        ListHook<L::EndRenderPass, void()>::spec(),
        // ID3D12GraphicsCommandList1, in the same table: a depth resolved from a part of the picture (referee/centred-samples).
        ListHook<L::ResolveSubresourceRegion, void(ID3D12Resource*, UINT, UINT, UINT, ID3D12Resource*, UINT, D3D12_RECT*, DXGI_FORMAT,
                                                   D3D12_RESOLVE_MODE)>::spec(),
    };
    return na::hooking::variants::Register(na::hooking::variants::Kind::CommandList4, specs,
                                           static_cast<uint32_t>(sizeof(specs) / sizeof(specs[0])));
}
// The List4 interface of a submitted list, noted for render-pass coverage.
void note_list4(ID3D12CommandList* list)
{
    if (!na::hooking::variants::Active(na::hooking::variants::Kind::CommandList4)) return;
    ID3D12GraphicsCommandList4* l4 = nullptr;
    if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l4))) && l4) {
        na::hooking::variants::NoteObject(na::hooking::variants::Kind::CommandList4, l4);
        l4->Release();
    }
}

// ---------------------------------------------------- C9: CPU mappings
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*);
MapFn o_Map[2] = {};
UnmapFn o_Unmap[2] = {};

void note_map(ID3D12Resource* r, void* cpu)
{
    const na_object_id id = lookup(r);
    if (!id) return;
    std::unique_lock<RegistryLock> lock(g_m);
    auto it = g_buffers.find(id);
    if (it == g_buffers.end()) return;
    it->second.cpu = static_cast<uint8_t*>(cpu);
    it->second.ever_mapped = true;
    ++it->second.maps;
}
std::atomic<void (*)(void*)> g_unmap_probe{nullptr}; // tests: Unmap reached the contested lock
std::atomic<void*> g_unmap_probe_user{nullptr};
void note_unmap(ID3D12Resource* r)
{
    const na_object_id id = lookup(r);
    if (!id) return;
    if (auto probe = g_unmap_probe.load(std::memory_order_acquire)) probe(g_unmap_probe_user.load());
    std::unique_lock<RegistryLock> lock(g_m);
    auto it = g_buffers.find(id);
    if (it == g_buffers.end() || !it->second.maps) return;
    if (--it->second.maps == 0) it->second.cpu = nullptr;
}
template <int I>
HRESULT STDMETHODCALLTYPE D_Map(ID3D12Resource* r, UINT sub, const D3D12_RANGE* range, void** out)
{
    const HRESULT hr = o_Map[I](r, sub, range, out);
    if (!t_host_work && SUCCEEDED(hr) && sub == 0 && out && *out) note_map(r, *out); // host reads are not the app's mapping
    return hr;
}
// C9-H3-REVIEW-1 #1: the mapping is forgotten BEFORE the runtime unmaps it.
// note_unmap takes g_m exclusively, which waits for any snapshot copy holding
// g_m shared, so no copy can be reading the pointer when the original runs.
template <int I>
void STDMETHODCALLTYPE D_Unmap(ID3D12Resource* r, UINT sub, const D3D12_RANGE* range)
{
    if (sub == 0 && !t_host_work) note_unmap(r);
    o_Unmap[I](r, sub, range);
}

// Destruction of a still-mapped buffer is the one path whose ordering (the
// runtime frees the mapping vs. releases our sentinel) we cannot see. The copy
// is therefore guarded: a fault yields an UNRESOLVED snapshot, never a crash.
bool guarded_copy(void* dst, const void* src, size_t n)
{
#if defined(_MSC_VER)
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    std::memcpy(dst, src, n);
    return true;
#endif
}

std::atomic<uint64_t> g_snapshot_id{0};
std::atomic<void (*)(void*)> g_copy_probe{nullptr}; // tests: runs while a copy holds the mapping
std::atomic<void*> g_copy_probe_user{nullptr};

// Bounded copies of every constant-data binding of the submitted recordings,
// at the submission boundary. APP_SYNC_UNKNOWN always.
void snapshot_submission(na_object_id qid, uint64_t ticket, uint32_t count, ID3D12CommandList* const* lists)
{
    if (!na::observe_internal::Started() || !lists || na::observe_internal::KindSkipped(NA_EV_SNAPSHOT)) return;
    constexpr uint32_t kMaxSnaps = 64, kMaxBytes = 4096, kBudget = 64 * 1024;
    struct Out {
        na_ev_snapshot e;
        uint8_t bytes[kMaxBytes];
    };
    static thread_local Out o; // 4 KiB: kept off the game's stack
    uint32_t snaps = 0, total = 0;
    bool budget_reported = false;
    for (uint32_t li = 0; li < count; ++li) {
        if (budget_reported) return;
        std::vector<ListState::Binding> binds;
        na_object_id lid = 0;
        uint64_t gen = NA_UNKNOWN_U64;
        {
            std::shared_lock<RegistryLock> lock(g_m);
            ListState* ls = lists[li] ? list_state_locked(lists[li], &lid) : nullptr;
            if (!ls) continue;
            gen = ls->generation_known.load() ? ls->generation.load() : NA_UNKNOWN_U64;
            std::lock_guard<std::mutex> bl(ls->bind_m);
            // At most the remaining count budget plus its one overflow receipt
            // can be visited. Do not allocate/copy the other thousands of
            // historical bindings while holding the game's recording lock.
            const size_t needed=std::min<size_t>(ls->bindings.size(),kMaxSnaps-snaps+1);
            binds.assign(ls->bindings.begin(),ls->bindings.begin()+needed);
        }
        for (const ListState::Binding& b : binds) {
            // C9-H3-REVIEW-1 #3: no de-duplication. Every binding keeps its own
            // list/generation/op/param association and requested size; the
            // count/byte budget is what bounds the cost.
            const bool over = snaps >= kMaxSnaps || total >= kBudget;
            if (over && budget_reported) return;
            std::memset(&o.e, 0, sizeof(o.e));
            o.e.hdr.kind = NA_EV_SNAPSHOT;
            o.e.hdr.thread_seq = ++t_seq;
            o.e.hdr.producer_thread = GetCurrentThreadId();
            o.e.snapshot_id = g_snapshot_id.fetch_add(1) + 1;
            o.e.queue = qid;
            o.e.queue_ticket = ticket;
            o.e.list = lid;
            o.e.recording_generation = gen;
            o.e.op_index = b.op_index;
            o.e.resource = b.resource;
            o.e.offset = b.offset;
            o.e.binding = b.kind;
            o.e.param = b.param;
            o.e.compute = b.compute;
            o.e.sync = NA_SNAP_SYNC_APP_UNKNOWN;
            o.e.requested_bytes = b.size;
            uint32_t n = 0;
            if (over) {
                o.e.status = NA_SNAP_BUDGET;
                budget_reported = true;
            } else if (!b.resource) {
                o.e.status = NA_SNAP_UNRESOLVED;
            } else {
                ID3D12Resource* reread = nullptr; // G3-02: host read of an app-unmapped buffer
                {
                    std::shared_lock<RegistryLock> lock(g_m); // Unmap waits for the copy
                    auto it = g_buffers.find(b.resource);
                    if (it == g_buffers.end()) o.e.status = NA_SNAP_UNRESOLVED;
                    else if (!it->second.cpu_visible) o.e.status = NA_SNAP_GPU_WRITTEN;
                    else if (b.offset >= it->second.width) o.e.status = NA_SNAP_UNRESOLVED;
                    else if (!it->second.cpu && !it->second.ever_mapped) o.e.status = NA_SNAP_NOT_MAPPED; // never written by the CPU
                    else {
                        const uint64_t avail = it->second.width - b.offset;
                        n = static_cast<uint32_t>(std::min<uint64_t>({b.size, kMaxBytes, avail, kBudget - total}));
                        if (it->second.cpu) {
                            if (auto probe = g_copy_probe.load(std::memory_order_acquire)) probe(g_copy_probe_user.load());
                            if (guarded_copy(o.bytes, it->second.cpu + b.offset, n)) {
                                o.e.status = NA_SNAP_CAPTURED;
                            } else {
                                n = 0;
                                o.e.status = NA_SNAP_UNRESOLVED;
                            }
                        } else {
                            // The app mapped, wrote and unmapped it before this
                            // submission (or mapped it before observation began).
                            // The resource is bound by a list being submitted, so
                            // it is alive: take a reference and map it read-only
                            // ourselves, outside g_m (Map/Unmap are free-threaded
                            // and reference counted by the runtime).
                            auto key = g_res_keys.find(b.resource);
                            if (key != g_res_keys.end())
                                static_cast<IUnknown*>(const_cast<void*>(key->second))->QueryInterface(IID_PPV_ARGS(&reread));
                            if (!reread) {
                                n = 0;
                                o.e.status = NA_SNAP_NOT_MAPPED;
                            }
                        }
                    }
                }
                if (reread) {
                    bool ok = false;
                    t_host_work = true; // not the application's mapping: no Map/Unmap bookkeeping
                    const D3D12_RANGE rr{static_cast<SIZE_T>(b.offset), static_cast<SIZE_T>(b.offset + n)};
                    void* p = nullptr;
                    if (SUCCEEDED(reread->Map(0, &rr, &p)) && p) {
                        ok = guarded_copy(o.bytes, static_cast<const uint8_t*>(p) + b.offset, n);
                        const D3D12_RANGE none{0, 0}; // nothing written by the CPU
                        reread->Unmap(0, &none);
                    }
                    t_host_work = false;
                    reread->Release();
                    if (ok) {
                        o.e.status = NA_SNAP_CAPTURED;
                        g_c.snap_reread.fetch_add(1);
                    } else {
                        n = 0;
                        o.e.status = NA_SNAP_NOT_MAPPED;
                    }
                }
            }
            o.e.captured_bytes = n;
            if (n < b.size && o.e.status == NA_SNAP_CAPTURED) o.e.hdr.flags |= NA_EVF_TRUNCATED;
            if (b.range_truncated) o.e.hdr.flags |= NA_EVF_TRUNCATED; // the table's later descriptors were not expanded
            o.e.payload_offset = n ? static_cast<uint32_t>(offsetof(Out, bytes)) : 0u;
            const uint32_t padded = (n + 7u) & ~7u;
            if (padded > n) std::memset(o.bytes + n, 0, padded - n);
            o.e.hdr.size_bytes = static_cast<uint32_t>(offsetof(Out, bytes) + padded);
            ++snaps;
            total += n;
            na::observe_internal::Emit(&o, NA_GROUP_SNAPSHOT);
        }
    }
}

void install_map_hooks(ID3D12Device* device)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 65536;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* committed = nullptr;
    ID3D12Resource* placed = nullptr;
    ID3D12Heap* heap = nullptr;
    device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&committed));
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = 65536;
    hd.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    if (SUCCEEDED(device->CreateHeap(&hd, IID_PPV_ARGS(&heap))))
        device->CreatePlacedResource(heap, 0, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&placed));
    void* first_map = nullptr;
    int used = 0;
    for (ID3D12Resource* r : {committed, placed}) {
        if (!r || used >= 2) continue;
        void* target = (*reinterpret_cast<void***>(r))[sl::resource::Map];
        if (target == first_map) continue; // same implementation: already covered
        bool ok = false;
        if (used == 0)
            ok = na::hooking::HookVTableSlot(r, sl::resource::Map, reinterpret_cast<void*>(&D_Map<0>), reinterpret_cast<void**>(&o_Map[0])) &&
                 na::hooking::HookVTableSlot(r, sl::resource::Unmap, reinterpret_cast<void*>(&D_Unmap<0>), reinterpret_cast<void**>(&o_Unmap[0]));
        else
            ok = na::hooking::HookVTableSlot(r, sl::resource::Map, reinterpret_cast<void*>(&D_Map<1>), reinterpret_cast<void**>(&o_Map[1])) &&
                 na::hooking::HookVTableSlot(r, sl::resource::Unmap, reinterpret_cast<void*>(&D_Unmap<1>), reinterpret_cast<void**>(&o_Unmap[1]));
        if (ok) {
            if (!first_map) first_map = target;
            ++used;
            g_c.hooks.fetch_add(2);
        } else {
            g_c.missing.fetch_add(2);
        }
    }
    if (placed) placed->Release();
    if (heap) heap->Release();
    if (committed) committed->Release();
}

// ---------------------------------------------------------- C9b: samples
using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
std::atomic<ExecFn> g_exec_forward{nullptr}; // the game host's original ExecuteCommandLists

uint64_t now_ms() { return GetTickCount64(); }
constexpr uint32_t kStateUnknown = 0xFFFFFFFFu; // pending split barrier / invalidated evidence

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
// C9B-REVIEW-2 #1: the sample store is immortal (never destroyed), so the
// detached worker can never touch a destroyed mutex/vector during CRT
// teardown; entries still holding D3D objects at exit are deliberately leaked.
std::mutex& g_samples_m = *new std::mutex;
std::condition_variable& g_samples_cv = *new std::condition_variable;
std::vector<std::unique_ptr<Sample>>& g_samples = *new std::vector<std::unique_ptr<Sample>>;
std::atomic<uint64_t> g_next_token{1};
std::atomic<uint32_t> g_armed{0}; // armed requests: submissions on observed queues serialize while > 0
bool g_worker_started = false;               // under g_samples_m: exactly one worker per process
std::atomic<uint32_t> g_workers_started{0};  // stats
std::atomic<bool> g_samples_quit{false};     // set at teardown: the worker stops before any static it reads is destroyed
std::atomic<bool> g_worker_paused{false};    // test seam: no maintenance ticks
std::atomic<bool> g_fail_worker_start{false}; // test seam: thread creation fails
std::atomic<bool> g_fail_sample_signal{false}; // test seam: the host fence signal is refused after the copy was submitted
std::thread* g_worker = nullptr;             // immortal, never detached: teardown waits on its own handle
void (*g_acquire_probe)() = nullptr;         // test seam: after the game's submission returned, before servicing
constexpr size_t kMaxSamples = 8;     // active leases (released-in-flight included, quarantined excluded)
constexpr size_t kMaxSampleEntries = 64; // hard ceiling including quarantined entries (G3-07)
constexpr uint64_t kMaxSampleBytes = 64ull << 20;

void recount_armed_locked()
{
    uint32_t n = 0;
    for (auto& s : g_samples) n += s->status == NA_SAMPLE_ARMED ? 1u : 0u;
    g_armed.store(n, std::memory_order_release);
}

void free_gpu_objects(Sample& s)
{
    if (s.readback) s.readback->Release();
    if (s.list) s.list->Release();
    if (s.alloc) s.alloc->Release();
    if (s.fence) s.fence->Release();
    if (s.source) s.source->Release();
    s.readback = nullptr;
    s.list = nullptr;
    s.alloc = nullptr;
    s.fence = nullptr;
    s.source = nullptr;
}

void fail(Sample& s, uint32_t status, uint32_t reason)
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
bool scope_check_locked(Sample& s, na_session_id session, na_epoch epoch)
{
    const bool in_scope = session && session == s.session && epoch == s.epoch;
    if (!in_scope && (s.status == NA_SAMPLE_ARMED || s.status == NA_SAMPLE_READY || s.status == NA_SAMPLE_IN_FLIGHT))
        fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_SESSION_ENDED);
    return in_scope;
}
bool scope_check_locked(Sample& s)
{
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    return scope_check_locked(s, session, epoch);
}

// Host-owned worker (C9B review): completion, readback, expiry, scope and
// freeing happen here, never inside a game submission callback.
void worker_tick_locked()
{
    const uint64_t now = now_ms();
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    for (auto it = g_samples.begin(); it != g_samples.end();) {
        Sample& s = **it;
        const bool in_scope = session && session == s.session && epoch == s.epoch;
        if (s.fence) {
            const uint64_t done = s.fence->GetCompletedValue();
            if (done == UINT64_MAX) { // device removed: nothing can still run
                free_gpu_objects(s);
                if (s.status == NA_SAMPLE_IN_FLIGHT || s.status == NA_SAMPLE_FAILED) fail(s, NA_SAMPLE_DEVICE_LOST, NA_SAMPLE_OK);
            } else if (s.signaled && done >= s.fence_value) {
                if (s.status == NA_SAMPLE_IN_FLIGHT && !s.released && in_scope) {
                    void* p = nullptr;
                    const D3D12_RANGE rr{0, static_cast<SIZE_T>(s.bytes)};
                    if (SUCCEEDED(s.readback->Map(0, &rr, &p)) && p) {
                        s.data.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + s.bytes);
                        const D3D12_RANGE none{0, 0};
                        s.readback->Unmap(0, &none);
                        s.status = NA_SAMPLE_READY;
                        s.ready_at = now;
                    } else {
                        fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS);
                    }
                }
                free_gpu_objects(s);
            }
            // !signaled: quarantined (SUBMIT_FAILED) until the device is removed.
        }
        scope_check_locked(s, session, epoch);
        const uint32_t expiry = s.req.expiry_ms ? s.req.expiry_ms : 2000;
        if (s.status == NA_SAMPLE_READY && now - s.ready_at > expiry) fail(s, NA_SAMPLE_EXPIRED, NA_SAMPLE_OK);
        const uint32_t arm = s.req.arm_timeout_ms ? s.req.arm_timeout_ms : 5000;
        if (s.status == NA_SAMPLE_ARMED && now - s.armed_at > arm) fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_TIMEOUT);
        if (s.released && !s.gpu_objects()) {
            it = g_samples.erase(it);
            continue;
        }
        ++it;
    }
    recount_armed_locked();
}

// Teardown quiescence (C9B-REVIEW-2 #1, C9B-REVIEW-3 #2). A function-local
// static constructed when the worker starts, i.e. after every namespace-scope
// static the worker reads, so it is destroyed before them. Its destructor
// returns only once the worker THREAD HAS EXITED, which is the proof that no
// tick is in progress or can start:
//  - worker already gone (the OS terminates every other thread before DLL
//    static destruction at process exit, possibly while it held the lock):
//    the handle is signaled, nothing to do, the lock is never touched;
//  - worker alive (EXE exit(), static destruction before ExitProcess): it is
//    not holding the lock forever, so we take it, set quit under it (no lost
//    wakeup against the predicate wait), and wait for the thread to exit.
struct WorkerQuiesce {
    ~WorkerQuiesce()
    {
        if (!g_worker) return;
        // The thread object is immortal and never detached, so its handle is
        // valid for the whole process: there is no failure path without one.
        const HANDLE h = static_cast<HANDLE>(g_worker->native_handle());
        if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0) {
            {
                std::lock_guard<std::mutex> lock(g_samples_m);
                g_samples_quit.store(true, std::memory_order_release);
            }
            g_samples_cv.notify_all();
            WaitForSingleObject(h, INFINITE);
        }
    }
};

// False when the worker could not be started (the request is then refused).
bool ensure_worker_locked()
{
    if (g_worker_started) return true; // exactly once, whatever the thread object's state
    static WorkerQuiesce quiesce;      // constructed before the thread can exist
    (void)quiesce;
    auto body = [] {
        na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
        std::unique_lock<std::mutex> lock(g_samples_m);
        for (;;) {
            if (g_samples_quit.load(std::memory_order_acquire)) return;
            if (g_samples.empty()) g_samples_cv.wait(lock, [] { return !g_samples.empty() || g_samples_quit.load(); });
            else g_samples_cv.wait_for(lock, std::chrono::milliseconds(2));
            if (g_samples_quit.load(std::memory_order_acquire)) return;
            if (!g_worker_paused.load(std::memory_order_acquire)) worker_tick_locked();
        }
    };
    try {
        if (g_fail_worker_start.load()) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        g_worker = new std::thread(body); // immortal: never joined, detached or destroyed
    } catch (...) {
        g_worker = nullptr;
        return false; // not started: a later request retries
    }
    g_worker_started = true;
    g_workers_started.fetch_add(1);
    return true;
}

bool state_ok_for_queue(uint32_t state, D3D12_COMMAND_LIST_TYPE type)
{
    if (state == kStateUnknown || state == D3D12_RESOURCE_STATE_COMMON) return false; // pending split / implicit promotion
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) return true;
    // Compute queues cannot transition graphics-only states.
    const uint32_t graphics_only = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                   D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_RESOLVE_DEST |
                                   D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    return type == D3D12_COMMAND_LIST_TYPE_COMPUTE && !(state & graphics_only);
}

bool block_compressed(DXGI_FORMAT f)
{
    return (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) || (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB);
}
bool depth_format(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D16_UNORM || f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}
// C9B-REVIEW-2 #4: a depth-stencil resource is recognised by its flag, not its
// format: R32_TYPELESS / R16_TYPELESS with ALLOW_DEPTH_STENCIL carry the same
// whole-subresource copy restriction as the typed D formats.
bool depth_resource(const D3D12_RESOURCE_DESC& d)
{
    return depth_format(d.Format) || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
}

// The copyable footprint of plane 0 is R32_TYPELESS for BOTH packed families,
// but the bits differ (24-bit UNORM in the low bits vs a 32-bit float), so the
// sample reports an unambiguous format describing the copied bytes.
DXGI_FORMAT depth_plane_format(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Validates the request against the resource (C9B-R6). Fills the region.
uint32_t validate_locked(Sample& s, ID3D12Device* dev, const D3D12_RESOURCE_DESC& d)
{
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1) return NA_SAMPLE_E_UNSUPPORTED;
    if (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) return NA_SAMPLE_E_UNSUPPORTED; // implicit decay
    D3D12_FEATURE_DATA_FORMAT_INFO fi{d.Format, 0};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &fi, sizeof(fi)))) return NA_SAMPLE_E_UNSUPPORTED;
    // Packed depth-stencil (D24S8, D32S8X24 and their typeless families): the
    // request names a plane-0 (depth) subresource; the stencil plane is never
    // copied or transitioned. Any other multi-plane format is refused.
    if (fi.PlaneCount != 1 && !(fi.PlaneCount == 2 && depth_resource(d))) return NA_SAMPLE_E_UNSUPPORTED;
    s.planar = fi.PlaneCount == 2;
    const uint32_t mips = d.MipLevels ? d.MipLevels : 1;
    if (s.req.subresource >= mips * static_cast<uint32_t>(d.DepthOrArraySize)) return NA_SAMPLE_E_UNSUPPORTED;
    const uint32_t mip = s.req.subresource % mips;
    const uint32_t sub_w = static_cast<uint32_t>(std::max<uint64_t>(1, d.Width >> mip)), sub_h = std::max<uint32_t>(1, d.Height >> mip);
    const bool whole = s.req.width == 0;
    if (!whole && (s.req.x >= sub_w || s.req.y >= sub_h || !s.req.height)) return NA_SAMPLE_E_UNSUPPORTED;
    s.x = whole ? 0 : s.req.x;
    s.y = whole ? 0 : s.req.y;
    s.w = whole ? sub_w : std::min(s.req.width, sub_w - s.x);
    s.h = whole ? sub_h : std::min(s.req.height, sub_h - s.y);
    const bool partial = s.x || s.y || s.w != sub_w || s.h != sub_h;
    if (depth_resource(d) && partial) return NA_SAMPLE_E_UNSUPPORTED; // depth/stencil: whole subresource only
    if (block_compressed(d.Format)) { // 4x4 blocks: origin aligned, extent aligned unless it ends at the edge
        const auto aligned = [](uint32_t v) { return (v & 3u) == 0; };
        if (!aligned(s.x) || !aligned(s.y) || (!aligned(s.w) && s.x + s.w != sub_w) || (!aligned(s.h) && s.y + s.h != sub_h))
            return NA_SAMPLE_E_UNSUPPORTED;
    }
    return NA_SAMPLE_OK;
}

// Records and submits the host's copy for one armed sample (caller holds the
// queue's submission lock and g_samples_m). `state` is established evidence.
// `res` is the reference acquired BEFORE the game's submission (see
// acquire_sample_sources); ownership passes to the sample.
// C10: execution-time constant data. Upload-heap buffers are permanently
// GENERIC_READ (no transition) and cannot be written by the GPU. The copy is
// queued right after the game's submission and before the application can
// signal its own fence for that work, so the application may not overwrite
// the range until the copy has run: the bytes are those the game's GPU work
// read, unlike the APP_SYNC_UNKNOWN CPU snapshot taken at submission.
void start_buffer_copy_locked(Sample& s, ID3D12Resource* res, ID3D12Device* dev, ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type,
                              na_object_id qid, uint64_t ticket)
{
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    const uint64_t len = s.req.width;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || FAILED(res->GetHeapProperties(&hp, &hf)) || hp.Type != D3D12_HEAP_TYPE_UPLOAD ||
        s.offset > d.Width || len > d.Width - s.offset) {
        dev->Release();
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_UNSUPPORTED);
    }
    t_host_work = true;
    D3D12_HEAP_PROPERTIES rp{};
    rp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = len;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback))) &&
              SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.alloc))) &&
              SUCCEEDED(dev->CreateCommandList(0, type, s.alloc, nullptr, IID_PPV_ARGS(&s.list))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)));
    bool submitted = false;
    if (ok) {
        s.list->CopyBufferRegion(s.readback, 0, res, s.offset, len);
        ok = SUCCEEDED(s.list->Close());
    }
    if (ok) {
        ID3D12CommandList* ls[] = {s.list};
        ExecFn fwd = g_exec_forward.load(std::memory_order_acquire);
        if (!fwd) fwd = o_ExecuteCommandLists;
        if (fwd) fwd(q, 1, ls);
        else q->ExecuteCommandLists(1, ls);
        submitted = true;
        // An operation that began before this point may precede the copy.
        if (!ordering_window_intact()) s.order_ambiguous = true;
        s.signaled = !g_fail_sample_signal.load() && SUCCEEDED(q->Signal(s.fence, s.fence_value));
    }
    t_host_work = false;
    dev->Release();
    if (!submitted) {
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS);
    }
    s.x = static_cast<uint32_t>(s.offset);
    s.y = static_cast<uint32_t>(s.offset >> 32);
    s.w = static_cast<uint32_t>(len);
    s.h = 1;
    s.row_pitch = static_cast<uint32_t>(len);
    s.bytes = len;
    s.format = DXGI_FORMAT_UNKNOWN;
    s.queue = qid;
    s.ticket = ticket;
    s.state_before = D3D12_RESOURCE_STATE_GENERIC_READ;
    if (!s.signaled) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_SUBMIT_FAILED); // quarantined, see worker
    if (s.order_ambiguous) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_ORDER_AMBIGUOUS); // objects stay until the fence
    s.status = NA_SAMPLE_IN_FLIGHT;
}

void start_copy_locked(Sample& s, ID3D12Resource* res, ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE type, uint32_t state, na_object_id qid,
                       uint64_t ticket)
{
    s.source = res; // held until the host fence completes
    ID3D12Device* dev = nullptr;
    q->GetDevice(IID_PPV_ARGS(&dev));
    if (!dev) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS), free_gpu_objects(s);
    if (s.buffer) return start_buffer_copy_locked(s, res, dev, q, type, qid, ticket);
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    if (const uint32_t why = validate_locked(s, dev, d)) {
        dev->Release();
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, why);
    }
    const bool whole = !(s.x || s.y || s.w != std::max<uint64_t>(1, d.Width >> (s.req.subresource % (d.MipLevels ? d.MipLevels : 1))) ||
                         s.h != std::max<uint32_t>(1, d.Height >> (s.req.subresource % (d.MipLevels ? d.MipLevels : 1))));
    // Exact footprint: the subresource itself when whole, else a region desc.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    if (whole) {
        dev->GetCopyableFootprints(&d, s.req.subresource, 1, 0, &fp, &rows, &row_bytes, &total);
    } else {
        D3D12_RESOURCE_DESC region = d;
        region.Width = s.w;
        region.Height = s.h;
        region.MipLevels = 1;
        region.DepthOrArraySize = 1;
        region.Flags = D3D12_RESOURCE_FLAG_NONE;
        dev->GetCopyableFootprints(&region, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    }
    fp.Offset = 0;
    bool ok = total && total != UINT64_MAX && total <= kMaxSampleBytes;
    t_host_work = true;
    if (ok) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback))) &&
             SUCCEEDED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.alloc))) &&
             SUCCEEDED(dev->CreateCommandList(0, type, s.alloc, nullptr, IID_PPV_ARGS(&s.list))) &&
             SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)));
    }
    bool submitted = false;
    if (ok) {
        const bool transition = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = s.req.subresource;
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(state);
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (transition) s.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = s.readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        src.pResource = res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = s.req.subresource;
        const D3D12_BOX box{s.x, s.y, 0, s.x + s.w, s.y + s.h, 1};
        s.list->CopyTextureRegion(&dst, 0, 0, 0, &src, whole ? nullptr : &box); // null box for whole (depth rule)
        if (transition) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            s.list->ResourceBarrier(1, &b); // the game finds the state it left
        }
        ok = SUCCEEDED(s.list->Close());
    }
    if (ok) {
        ID3D12CommandList* ls[] = {s.list};
        ExecFn fwd = g_exec_forward.load(std::memory_order_acquire);
        if (!fwd) fwd = o_ExecuteCommandLists;
        if (fwd) fwd(q, 1, ls);
        else q->ExecuteCommandLists(1, ls);
        submitted = true;
        // An operation that began before this point may precede the copy.
        if (!ordering_window_intact()) s.order_ambiguous = true;
        s.signaled = !g_fail_sample_signal.load() && SUCCEEDED(q->Signal(s.fence, s.fence_value));
    }
    t_host_work = false;
    dev->Release();
    if (!submitted) { // nothing reached the GPU: safe to free now
        free_gpu_objects(s);
        return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_HOST_OBJECTS);
    }
    s.row_pitch = fp.Footprint.RowPitch;
    s.bytes = total;
    s.format = s.planar ? depth_plane_format(d.Format) : d.Format;
    s.queue = qid;
    s.ticket = ticket;
    s.state_before = state;
    if (!s.signaled) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_SUBMIT_FAILED); // quarantined, see worker
    if (s.order_ambiguous) return fail(s, NA_SAMPLE_FAILED, NA_SAMPLE_E_ORDER_AMBIGUOUS); // objects stay until the fence
    s.status = NA_SAMPLE_IN_FLIGHT;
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
constexpr size_t kMaxSubmissionNotes = 65536, kMaxSubmissionBinds = 16384, kMaxSubmissionUses = 65536;

// `sampling`: a sample request is waiting; only a buffer sample reads the constant bindings (48 bytes each, thousands a submission).
void capture_submission(uint32_t count, ID3D12CommandList* const* lists, SubmissionCapture& c, bool sampling)
{
    if (!lists || !count) return;
    c.lists = true;
    bool notes_ok = true, uses_ok = true;
    const auto reject = [&](uint32_t why) {
        if (notes_ok) c.reject = why;
        notes_ok = uses_ok = false;
    };
    std::shared_lock<RegistryLock> rl(g_m);
    for (uint32_t i = 0; i < count; ++i) {
        na_object_id lid = 0;
        ListState* ls = lists[i] ? list_state_locked(lists[i], &lid) : nullptr;
        if (!ls || !ls->recording_observed.load()) {
            reject(1);
            continue;
        }
        if (!ls->coverage_complete.load()) reject(2);
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (!ls->evidence_complete || c.notes.size() + ls->states.size() > kMaxSubmissionNotes) {
            if (notes_ok) c.reject = 3;
            notes_ok = false;
        } else if (notes_ok) {
            c.notes.insert(c.notes.end(), ls->states.begin(), ls->states.end());
        }
        if (sampling) {
            const size_t room = kMaxSubmissionBinds - std::min(kMaxSubmissionBinds, c.binds.size());
            c.binds.insert(c.binds.end(), ls->bindings.begin(), ls->bindings.begin() + std::min(room, ls->bindings.size()));
        }
        if (!ls->uses_complete || c.uses.size() + ls->uses.size() > kMaxSubmissionUses) uses_ok = false;
        else if (uses_ok) c.uses.insert(c.uses.end(), ls->uses.begin(), ls->uses.end());
    }
    if (!notes_ok) c.notes.clear();
    std::sort(c.uses.begin(), c.uses.end());
    c.uses.erase(std::unique(c.uses.begin(), c.uses.end()), c.uses.end());
    c.notes_ok = notes_ok;
    c.uses_ok = uses_ok;
}

// Begin, before forwarding: mark what this submission may change.
void known_mark(SubmissionCapture& c, bool copy_queue)
{
    if (!c.lists) return; // queue sync operations change no state
    std::lock_guard<std::mutex> lock(g_known_m);
    c.in_store = true;
    c.copy_queue = copy_queue;
    if (!c.notes_ok || (copy_queue && !c.uses_ok)) { // may transition/decay anything
        known_clear_locked();
        ++g_unknown_inflight;
        c.unknown_marked = true;
        return;
    }
    c.epoch = g_known_epoch;
    c.tainted = g_unknown_inflight > 0;
    std::vector<na_object_id> ids;
    ids.reserve(c.notes.size() + (copy_queue ? c.uses.size() : 0));
    for (const auto& n : c.notes) ids.push_back(n.resource);
    if (copy_queue) ids.insert(ids.end(), c.uses.begin(), c.uses.end());
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (na_object_id id : ids) {
        auto it = g_known.find(id);
        if (it == g_known.end()) continue; // not eligible
        ResKnown& k = it->second;
        c.marks.push_back({id, ++k.mark_seq, k.in_flight == 0});
        ++k.in_flight;
    }
}

// End, after forwarding: publish the captured transitions where provably ordered.
void known_publish(SubmissionCapture& c, na_object_id qid, bool ambiguous)
{
    if (!c.in_store) return;
    std::lock_guard<std::mutex> lock(g_known_m);
    if (c.unknown_marked) {
        --g_unknown_inflight;
        return;
    }
    const bool valid = !ambiguous && !c.tainted && c.epoch == g_known_epoch && !c.copy_queue;
    std::vector<na_object_id> good;
    for (const auto& m : c.marks) {
        auto it = g_known.find(m.id);
        if (it == g_known.end()) continue; // retired meanwhile
        if (valid && m.alone && it->second.mark_seq == m.seq) good.push_back(m.id);
        else known_reset_locked(it->second, valid ? kResetOverlap : ambiguous ? kResetAmbiguous : c.tainted ? kResetTainted :
                                             c.epoch != g_known_epoch ? kResetEpoch : kResetCopyQueue); // the exact cause, for the log
    }
    std::sort(good.begin(), good.end());
    std::vector<na_object_id> claimed; // ids whose queue ownership was settled in this publication
    for (const auto& n : c.notes) {
        if (!std::binary_search(good.begin(), good.end(), n.resource)) continue;
        ResKnown& k = g_known[n.resource];
        if (std::find(claimed.begin(), claimed.end(), n.resource) == claimed.end()) {
            claimed.push_back(n.resource);
            if (k.queue && k.queue != qid) known_reset_locked(k, kResetOtherQueue); // another queue's timeline: start over
            k.queue = qid;
        }
        if (n.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
            k.has_all = true;
            k.all = n.state_after;
            k.subs.clear();
        } else if (k.subs.size() >= kMaxKnownSubs && !k.subs.count(n.subresource)) {
            known_reset_locked(k, kResetSubs);
            k.queue = qid;
        } else {
            k.subs[n.subresource] = n.state_after;
        }
        if (n.state_after == kStatePending) k.reset_why = kResetPendingNote;
    }
    for (const auto& m : c.marks) {
        auto it = g_known.find(m.id);
        if (it != g_known.end() && it->second.in_flight) --it->second.in_flight;
    }
}

// A buffer sample is eligible when the submission bound a range containing it.
bool binding_covers(const std::vector<ListState::Binding>& binds, const Sample& s)
{
    for (const auto& b : binds)
        if (b.resource == s.req.resource && b.offset <= s.offset && s.req.width <= b.size && s.offset - b.offset <= b.size - s.req.width) return true;
    return false;
}

bool last_state(const std::vector<ListState::StateNote>& notes, const Sample& s, uint32_t* state)
{
    bool found = false;
    for (const auto& n : notes)
        if (n.resource == s.req.resource && (n.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || n.subresource == s.req.subresource)) {
            found = true;
            *state = n.state_after;
        }
    return found;
}

bool sample_eligible(const Sample& s, const SubmissionCapture& c, D3D12_COMMAND_LIST_TYPE type, na_object_id qid, uint32_t* state,
                     bool* from_known = nullptr)
{
    if (s.buffer) {
        *state = D3D12_RESOURCE_STATE_GENERIC_READ;
        return binding_covers(c.binds, s);
    }
    *state = kStateUnknown;
    if (!c.notes_ok) return false; // unobserved/incomplete recordings may have transitioned it
    if (last_state(c.notes, s, state)) return state_ok_for_queue(*state, type);
    // G3-06: no transition in this (complete) submission. A carried state is
    // used only for a resource this submission references, so the application
    // is obliged to keep it alive while we take our reference (review PR40 #1).
    if (!std::binary_search(c.uses.begin(), c.uses.end(), s.req.resource)) return false;
    if (!known_state(s.req.resource, s.req.subresource, qid, c.SelfMarks(s.req.resource), state) || !state_ok_for_queue(*state, type)) return false;
    if (from_known) *from_known = true;
    return true;
}

// Source references acquired before the game's submission is forwarded
// (C9B-REVIEW-2 #2), owned by the submitting thread until ExecuteEnd.
struct PreRef {
    uint64_t token;
    ID3D12Resource* res;
};
thread_local std::vector<PreRef> t_prerefs;

void drop_prerefs()
{
    for (auto& p : t_prerefs) p.res->Release();
    t_prerefs.clear();
}

// ExecuteBegin, under the queue's submission lock and BEFORE the original
// ExecuteCommandLists runs. Every candidate resource is referenced by a
// recorded barrier in a list being submitted, and that work cannot have run
// yet, so the application is obliged to keep the resource alive right now:
// taking our own reference here is defined. After the forward returns it no
// longer is: the GPU may finish and another thread may observe its fence and
// release the resource before we could acquire it.
void acquire_sample_sources(ID3D12CommandQueue* q, na_object_id qid, D3D12_COMMAND_LIST_TYPE type, const SubmissionCapture& cap)
{
    drop_prerefs();
    if (!q || g_armed.load(std::memory_order_acquire) == 0) return;
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    if (!cap.lists) return;
    if (cap.reject == 1) ++g_c.sample_missing_recording;
    else if (cap.reject == 2) ++g_c.sample_partial_coverage;
    else if (cap.reject == 3) ++g_c.sample_partial_states;
    std::vector<std::pair<uint64_t, na_object_id>> want;
    {
        na_session_id session = 0;
        na_epoch epoch = 0;
        na::observe_internal::CurrentScope(&session, &epoch);
        std::lock_guard<std::mutex> lock(g_samples_m);
        for (auto& sp : g_samples) {
            Sample& s = *sp;
            if (s.status != NA_SAMPLE_ARMED || s.released || !scope_check_locked(s, session, epoch)) continue;
            uint32_t state = kStateUnknown;
            if (sample_eligible(s, cap, type, qid, &state)) want.push_back({s.token, s.req.resource});
            else ++g_c.sample_no_transition;
        }
        recount_armed_locked();
    }
    if (want.empty()) return;
    std::shared_lock<RegistryLock> lock(g_m);
    for (const auto& w : want) {
        auto it = g_res_keys.find(w.second);
        ID3D12Resource* res = nullptr;
        if (it != g_res_keys.end()) static_cast<IUnknown*>(const_cast<void*>(it->second))->QueryInterface(IID_PPV_ARGS(&res));
        if (res) t_prerefs.push_back({w.first, res});
    }
}

// End of a clean (non-ambiguous) game submission, under the queue's
// submission lock: copies for every armed sample whose state this
// submission's evidence establishes (C9B-R4) and whose source was acquired
// before the submission (C9B-REVIEW-2 #2).
void service_samples(ID3D12CommandQueue* q, QueueState* qs, na_object_id qid, uint64_t ticket, D3D12_COMMAND_LIST_TYPE type, const SubmissionCapture& cap)
{
    if (t_prerefs.empty()) return;
    if (g_acquire_probe) g_acquire_probe();
    t_service_qs = qs;
    t_service_ticket = ticket;
    struct Reset { ~Reset() { t_service_qs = nullptr; } } reset;
    if (!ordering_window_intact()) return; // another operation began on this queue: no copy (stays armed)
    // Eligibility uses the evidence captured before the forward (the lists may
    // already be reset); unused prerefs are dropped by the caller.
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    std::lock_guard<std::mutex> lock(g_samples_m);
    for (auto& sp : g_samples) {
        if (!ordering_window_intact()) break;
        Sample& s = *sp;
        if (s.status != NA_SAMPLE_ARMED || s.released || !scope_check_locked(s, session, epoch)) continue;
        auto pre = std::find_if(t_prerefs.begin(), t_prerefs.end(), [&](const PreRef& p) { return p.token == s.token; });
        if (pre == t_prerefs.end()) continue; // armed after the submission began: no safe reference, stays armed
        uint32_t state = kStateUnknown;
        bool from_known = false;
        if (!sample_eligible(s, cap, type, qid, &state, &from_known)) continue;
        if (from_known) g_c.sample_known_state.fetch_add(1);
        ID3D12Resource* res = pre->res;
        t_prerefs.erase(pre);
        start_copy_locked(s, res, q, type, state, qid, ticket);
    }
    recount_armed_locked();
    g_samples_cv.notify_one();
}

std::once_flag g_install_once;
bool g_install_ok = false;

std::vector<void*> g_targets; // install thread only
char g_shared_report[256] = {};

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
std::vector<Patched> g_patched; // install thread only: rollback on a failed installation

bool write_entry(void** entry, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(entry, value);
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(void*), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(void*));
    return true;
}

bool patch_entry(void** entry, void* detour, void** orig)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = *entry;
    g_patched.push_back({entry, *orig});
    InterlockedExchangePointer(entry, detour);
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(void*), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(void*));
    return true;
}

bool hook(void* object, uint32_t slot, void* detour, void** orig, bool required)
{
    if (!object) {
        if (required) return false;
        g_c.missing.fetch_add(1);
        return true;
    }
    void** entry = &(*static_cast<void***>(object))[slot];
    if (*entry == detour) return true; // already ours
    // Two of our slots resolving to ONE function would be fine for entry
    // patching, but means the runtime treats them alike: report it.
    if (std::find(g_targets.begin(), g_targets.end(), *entry) != g_targets.end()) {
        const size_t len = std::strlen(g_shared_report);
        std::snprintf(g_shared_report + len, sizeof(g_shared_report) - len, "%u ", slot);
    }
    g_targets.push_back(*entry);
    if (patch_entry(entry, detour, orig)) {
        g_c.hooks.fetch_add(1);
        return true;
    }
    if (!required) g_c.missing.fetch_add(1);
    return !required;
}

// Review: a failed installation must not leave a partial set of patched
// entries behind (calls would reach detours whose siblings never ran).
void rollback_patches()
{
    for (auto it = g_patched.rbegin(); it != g_patched.rend(); ++it) write_entry(it->entry, it->original);
    g_patched.clear();
    g_c.hooks.store(0);
}

// Review: runtime tables now point into this module, so it must never unload
// while the process lives. Pin it once any entry is patched.
void pin_module()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&pin_module), &self);
}

template <typename F>
void* fn(F f) { return reinterpret_cast<void*>(f); }

} // namespace

namespace {
std::atomic<bool> g_requested{false};
std::atomic<bool> g_active{false};
} // namespace

bool InstallListResetTracking(ID3D12Device* device, void (*listener)(ID3D12GraphicsCommandList*),
    void (*barriers)(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*))
{
    if (!device || !listener) return false;
    g_reset_listener.store(listener, std::memory_order_release);
    if(barriers) {
        g_barrier_listener.store(barriers);
        if(!g_barriers_registered){
            const auto spec=ListHook<sl::list::ResourceBarrier,void(UINT,const D3D12_RESOURCE_BARRIER*)>::spec();
            if(!na::hooking::Initialize() || !na::hooking::variants::Register(na::hooking::variants::Kind::CommandList,&spec,1))return false;
            g_barriers_registered=true;
        }
    }
    if (!g_reset_registered) {
        const auto spec = ListHook<sl::list::Reset, HRESULT(ID3D12CommandAllocator*, ID3D12PipelineState*)>::spec();
        if (!na::hooking::Initialize() ||
            !na::hooking::variants::Register(na::hooking::variants::Kind::CommandList, &spec, 1)) return false;
        g_reset_registered = true;
    }
    // The lightweight NR tracker is warmed only at initialization. Do not
    // suspend game/Streamline threads to install new hooks during playback.
    return na::hooking::variants::WarmUpCommandLists(device) != 0;
}

bool InstallProducers(ID3D12Device* device, ID3D12CommandQueue* queue, bool hook_queue_execute)
{
    std::call_once(g_install_once, [&] {
        if (!device || !queue) return;
        // The observer can be linked into an EXE as well as a proxy DLL.
        // An EXE runs CRT destructors before ExitProcess. Stop sentinel
        // callbacks before those destructors can dismantle the registry.
        if (std::atexit(&SetProcessExiting) != 0) return;
        for (uint32_t ty = 0; ty < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES; ++ty)
            descriptor_increment(device, static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(ty));
        ID3D12Device2* d2 = nullptr;
        device->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(&d2));
        ID3D12Device4* d4 = nullptr;
        ID3D12Device8* d8 = nullptr;
        device->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&d4));
        device->QueryInterface(__uuidof(ID3D12Device8), reinterpret_cast<void**>(&d8));
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
        ID3D12Device11* d11 = nullptr;
        device->QueryInterface(__uuidof(ID3D12Device11), reinterpret_cast<void**>(&d11));
#endif
#define NA_HOOK(obj, ns, name, req) hook(obj, sl::ns::name, fn(&D_##name), reinterpret_cast<void**>(&o_##name), req)
        bool ok = NA_HOOK(device, device, CreateCommandQueue, true) &&
                  NA_HOOK(device, device, CreateCommandList, true) && NA_HOOK(device, device, CreateDescriptorHeap, true) &&
                  NA_HOOK(device, device, CreateConstantBufferView, true) && NA_HOOK(device, device, CreateShaderResourceView, true) &&
                  NA_HOOK(device, device, CreateUnorderedAccessView, true) && NA_HOOK(device, device, CreateRenderTargetView, true) &&
                  NA_HOOK(device, device, CreateDepthStencilView, true) && NA_HOOK(device, device, CreateSampler, true) &&
                  NA_HOOK(device, device, CopyDescriptors, true) && NA_HOOK(device, device, CopyDescriptorsSimple, true) &&
                  NA_HOOK(device, device, CreateCommittedResource, true) && NA_HOOK(device, device, CreateHeap, true) &&
                  NA_HOOK(device, device, CreatePlacedResource, true) && NA_HOOK(device, device, CreateReservedResource, true) &&
                  NA_HOOK(device, device, CreateFence, true) && NA_HOOK(device, device, CreateCommandSignature, false) &&
                  NA_HOOK(device, device, CreateRootSignature, true) && NA_HOOK(device, device, CreateGraphicsPipelineState, true) &&
                  NA_HOOK(device, device, CreateComputePipelineState, true) && NA_HOOK(d2, device, CreatePipelineState, false) &&
                  NA_HOOK(d4, device, CreateCommandList1, false) && NA_HOOK(d4, device, CreateCommittedResource1, false) &&
                  NA_HOOK(d4, device, CreateHeap1, false) && NA_HOOK(d4, device, CreateReservedResource1, false) &&
                  NA_HOOK(d8, device, CreateCommittedResource2, false) && NA_HOOK(d8, device, CreatePlacedResource1, false) &&
                  NA_HOOK(queue, queue, Signal, true) && NA_HOOK(queue, queue, Wait, true);
#if defined(__ID3D12Device11_INTERFACE_DEFINED__)
        if (ok) ok = NA_HOOK(d11, device, CreateSampler2, false);
        if (d11) d11->Release();
#endif
        if (ok && hook_queue_execute) ok = NA_HOOK(queue, queue, ExecuteCommandLists, true);
#undef NA_HOOK
        if (!ok) rollback_patches();
        else pin_module();
        if (ok) {
            // Remember the patched tables: a device or queue whose table differs
            // (another implementation, a wrapping layer) is reported, not hidden.
            g_device_table = *reinterpret_cast<void***>(device);
            g_queue_table = *reinterpret_cast<void***>(queue);
        }
        if (d2) d2->Release();
        if (d4) d4->Release();
        if (d8) d8->Release();
        // C8b: command-list methods live in per-implementation (often per-list)
        // tables; the variant registry hooks their concrete functions.
        if (ok) {
            const bool reg = na::hooking::Initialize() && register_list_slots();
            na::nr::states::g_enhanced_forward.store(&centred_enhanced, std::memory_order_release); // the hook itself is the overlay's (nr/fg_states.cpp)
            if (reg) register_list4_slots(); // optional: render-pass observation
            // G3-07: the device hooks are live; host warm-up/probe objects
            // are not the game's (no ids, sentinels, events or counters).
            t_host_work = true;
            if (reg) {
                na::hooking::variants::WarmUpCommandLists(device);
                na::hooking::variants::StartDiscoveryThread(nullptr, nullptr);
            }
            g_lists_hooked = reg;
            // C9: Map/Unmap of buffers, hooked on the implementations a
            // committed and a placed upload buffer use (variants get own thunks).
            if (reg) install_map_hooks(device);
            t_host_work = false;
        }
        if (ok) na::observe_internal::SetSnapshotProvider(&snapshot);
        g_install_ok = ok;
    });
    if (g_install_ok) g_active.store(true, std::memory_order_release);
    return g_install_ok;
}

ExecuteToken ExecuteBegin(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    ExecuteToken t;
    na_object_id qid = 0;
    auto qs = queue ? queue_state(queue, &qid) : nullptr;
    if (!qs) {
        if (lists && count && !t_host_work) g_known_disabled.store(true); // its transitions are unobservable
        return t;
    }
    // A runtime may re-enter Wait/Signal (on this or another queue) while
    // forwarding a submission on this thread. Observe the nested occurrence
    // without taking any submission lock or replacing the outer pre-submit
    // references (P3-R8; same-queue nesting is also ambiguous through
    // QueueOccurrences). Nested occurrences never service samples.
    if (t_submit_depth > 0 && !t_host_work) {
        g_c.nested_unlocked.fetch_add(1);
        t.nested_unlocked = true;
    }
    // Serialize game work per queue FIRST (C9B-R3 for samples; SE5 2026-11-02 for the
    // known-state store): two threads submitting to one queue at once leave the GPU order
    // unknown, which resets every carried state they touch. The store's marks must be taken
    // under the same lock, or a second thread marks inside the first one's submission
    // (the team reproduced that race on db60492: kResetOverlap). The runtime serializes a queue's
    // submissions anyway, so the lock only fixes the observed order to the queue's.
    const bool armed = g_armed.load(std::memory_order_acquire);
    if (!t_host_work && t_submit_depth == 0) { // Signal/Wait too: they share the queue's order
        qs->submit_m.lock();
        ++t_submit_depth;
        t.submit_locked = true;
        if (!armed) g_c.serialized.fetch_add(1);
    }
    // Evidence for sampling and the known-state store, captured before the
    // original runs (review PR40 #2); the store marks what it may change.
    std::shared_ptr<SubmissionCapture> cap; // none for queue sync operations and host work
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!t_host_work && lists && count) {
        cap = std::make_shared<SubmissionCapture>();
        type = queue->GetDesc().Type;
        const uint64_t comparison = g_comparison_recording.load(std::memory_order_acquire);
        if (comparison && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            uint32_t work = ComparisonSamplerBaselineAvailable() ? 0u : Unqualified;
            std::shared_lock<RegistryLock> lock(g_m);
            for (UINT i = 0; i < count; ++i) {
                auto it = lists[i] ? g_objs.find(canon(lists[i])) : g_objs.end();
                auto* ls = it == g_objs.end() ? nullptr : it->second.list.get();
                if (!ls || ls->comparison_epoch.load() != comparison) { work |= Unqualified; continue; }
                std::lock_guard<std::mutex> bindings(ls->bind_m);
                if (ls->vpj_scene || ls->mip_pso_twin || ls->mip_rs_twin) work |= Unqualified;
                if (ls->comparison_scene) work |= SceneDraw;
            }
            t.comparison_epoch = comparison;
            t.comparison_work = work;
        }
        capture_submission(count, lists, *cap, armed);
        known_mark(*cap, type == D3D12_COMMAND_LIST_TYPE_COPY);
    }
    t.capture = cap;
    t.prev_cap = static_cast<const void*>(t_cur_cap);
    t.prev_qid = t_cur_qid;
    t_cur_cap = cap.get();
    t_cur_qid = qid;
    t.cur_set = true;
    t.list_type = static_cast<uint32_t>(type);
    if (t.submit_locked && armed) {
        static const SubmissionCapture kNoLists;
        acquire_sample_sources(queue, qid, type, cap ? *cap : kNoLists); // before the original runs (C9B-REVIEW-2 #2)
    }
    const auto occurrence = qs->occurrences.Begin();
    t.queue_state = qs;
    t.queue_id = qid;
    t.ticket = occurrence.ticket;
    t.overlap_gen = occurrence.generation;
    t.overlapped_at_entry = occurrence.overlapped;
    snapshot_submission(qid, t.ticket, count, lists);
    return t;
}

void ExecuteEnd(const ExecuteToken& t, ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists)
{
    if (t.cur_set) {
        t_cur_cap = static_cast<const SubmissionCapture*>(t.prev_cap);
        t_cur_qid = t.prev_qid;
    }
    if (!t.queue_state) return;
    if (g_lists_hooked && lists)
        for (uint32_t i = 0; i < count; ++i)
            if (lists[i]) {
                na::hooking::variants::NoteObject(na::hooking::variants::Kind::CommandList, lists[i]);
                note_list4(lists[i]);
            }
    const bool ambiguous = end_occurrence(t);
    if (t.comparison_epoch && t.comparison_epoch == g_comparison_recording.load()) {
        const auto q = std::static_pointer_cast<QueueState>(t.queue_state);
        if (q->comparison_epoch.exchange(t.comparison_epoch) != t.comparison_epoch) q->comparison_work.store(0);
        q->comparison_work.fetch_or(ambiguous ? Unqualified : t.comparison_work, std::memory_order_release);
    }
    g_c.executes.fetch_add(1);
    if (ambiguous) g_c.ambiguous.fetch_add(1);

    constexpr uint32_t kMaxRefs = 64;
    struct Exec {
        na_ev_queue_execute e;
        na_list_ref refs[kMaxRefs];
    } ex;
    const uint32_t n = std::min<uint32_t>(lists ? count : 0, kMaxRefs);
    std::memset(&ex, 0, sizeof(ex));
    ex.e.hdr.size_bytes = static_cast<uint32_t>(offsetof(Exec, refs) + n * sizeof(na_list_ref));
    ex.e.hdr.kind = NA_EV_QUEUE_EXECUTE;
    ex.e.hdr.thread_seq = ++t_seq;
    ex.e.hdr.producer_thread = GetCurrentThreadId();
    ex.e.hdr.flags = (ambiguous ? NA_EVF_ORDER_AMBIGUOUS : 0u) | (n < count ? NA_EVF_TRUNCATED : 0u);
    ex.e.queue = t.queue_id;
    ex.e.queue_ticket = t.ticket;
    ex.e.list_count = n;
    ex.e.refs_offset = offsetof(Exec, refs);
    ex.e.ref_stride = sizeof(na_list_ref);
    {
        std::shared_lock<RegistryLock> lock(g_m);
        for (uint32_t i = 0; i < n; ++i) {
            auto it = g_objs.find(canon(lists[i]));
            if (it == g_objs.end()) {
                ex.refs[i].list = 0;
                ex.refs[i].recording_generation = NA_UNKNOWN_U64;
                ex.e.hdr.flags |= NA_EVF_METHOD_UNOBSERVED;
                continue;
            }
            ex.refs[i].list = it->second.id;
            const ListState* ls = it->second.list.get();
            ex.refs[i].recording_generation = (ls && ls->generation_known.load()) ? ls->generation.load() : NA_UNKNOWN_U64;
            if (ls && it->second.created.size() >= sizeof(na_ev_list_created) &&
                reinterpret_cast<const na_ev_list_created*>(it->second.created.data())->is_bundle)
                ex.e.contains_bundles = 1;
        }
    }
    na::observe_internal::Emit(&ex, NA_GROUP_QUEUE);
    // C9b: only a clean occurrence whose submission we serialized is sampled;
    // nothing observed can run on this queue between it and the host copy.
    const auto cap = std::static_pointer_cast<SubmissionCapture>(t.capture);
    const auto type = static_cast<D3D12_COMMAND_LIST_TYPE>(t.list_type);
    if (!t_host_work && t.submit_locked && !ambiguous && cap)
        service_samples(queue, std::static_pointer_cast<QueueState>(t.queue_state).get(), t.queue_id, t.ticket, type, *cap);
    if (t.submit_locked) drop_prerefs(); // unused references (ambiguous, released, no evidence)
    if (cap) known_publish(*cap, t.queue_id, ambiguous); // G3-06, after servicing (pre-submission states)
    unlock_submission(t);
}

void RequestInstall(bool requested) { g_requested.store(requested); }
PresentToken PresentBegin(IDXGISwapChain* chain)
{
    PresentToken token;
    if (!chain || !ProducersActive()) return token;
    bool created = false;
    token.swapchain = ensure_registered(chain, NA_OBJ_SWAPCHAIN, &created);
    if (created) {
        na_ev_swapchain_created e;
        init_header(e, NA_EV_SWAPCHAIN_CREATED, NA_EVF_FOUNDATIONAL | NA_EVF_PREEXISTING | NA_EVF_METHOD_UNOBSERVED);
        e.swapchain = token.swapchain;
        // Creation queue, resize history and color-space calls were not observed.
        e.color_space = e.buffer_generation = NA_UNKNOWN_U32;
        e.buffer_count = e.format = e.width = e.height = NA_UNKNOWN_U32;
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(chain->GetDesc(&d))) {
            e.buffer_count=d.BufferCount;e.format=d.BufferDesc.Format;
            e.width=d.BufferDesc.Width;e.height=d.BufferDesc.Height;
        }
        remember_creation(chain,e);emit(e,NA_GROUP_SWAPCHAIN);
    }
    IDXGISwapChain3* sc3 = nullptr;
    if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
        token.index=sc3->GetCurrentBackBufferIndex();sc3->Release();
    }
    const void* key=canon(chain);
    {
        std::unique_lock<RegistryLock> lock(g_m);
        auto it=g_objs.find(key);
        if(it!=g_objs.end() && it->second.id==token.swapchain) token.ordinal=++it->second.present_ordinal;
    }
    return token;
}
void PresentEnd(const PresentToken& token,uint32_t sync,uint32_t flags,int32_t result)
{
    if(!token.swapchain || !token.ordinal) return;
    na_ev_present e;init_header(e,NA_EV_PRESENT,0);
    e.swapchain=token.swapchain;e.present_ordinal=token.ordinal;e.hresult=result;
    e.sync_interval=sync;e.present_flags=flags;e.backbuffer_index=token.index;
    emit(e,NA_GROUP_SWAPCHAIN);
}
void SwapchainResized(IDXGISwapChain* chain,int32_t result)
{
    if(!chain || !ProducersActive())return;
    const auto id=lookup(chain);
    if(!id)return; // First Present will discover the current size if not yet observed.
    na_ev_swapchain_resized e;
    init_header(e,NA_EV_SWAPCHAIN_RESIZED,NA_EVF_FOUNDATIONAL);
    e.swapchain=id;e.hresult=result;
    e.width=e.height=e.format=e.buffer_count=e.buffer_generation=NA_UNKNOWN_U32;
    DXGI_SWAP_CHAIN_DESC desc{};
    const bool known=SUCCEEDED(result) && SUCCEEDED(chain->GetDesc(&desc));
    if(known){
        e.width=desc.BufferDesc.Width;e.height=desc.BufferDesc.Height;
        e.format=desc.BufferDesc.Format;e.buffer_count=desc.BufferCount;
        // Snapshot/restart consumers also need the latest description. Preserve
        // original creation provenance; an unobserved generation stays unknown.
        std::unique_lock<RegistryLock> lock(g_m);
        const auto it=g_objs.find(canon(chain));
        if(it!=g_objs.end() && it->second.id==id && it->second.created.size()==sizeof(na_ev_swapchain_created)){
            na_ev_swapchain_created creation{};
            std::memcpy(&creation,it->second.created.data(),sizeof creation);
            creation.width=e.width;creation.height=e.height;creation.format=e.format;creation.buffer_count=e.buffer_count;
            if(creation.buffer_generation!=NA_UNKNOWN_U32)++creation.buffer_generation;
            e.buffer_generation=creation.buffer_generation;
            std::memcpy(it->second.created.data(),&creation,sizeof creation);
        }
    }
    if(SUCCEEDED(result) && !known)e.hdr.flags|=NA_EVF_METHOD_UNOBSERVED;
    emit(e,NA_GROUP_SWAPCHAIN);
}
bool InstallRequested() { return g_requested.load(); }
bool ProducersActive() { return g_active.load(std::memory_order_acquire); }

na_object_id IdOf(const void* object) { return lookup(object); }

// ---------------------------------------------------------------- J2 live consumer support
// Called by the live DLAA path from inside a game submission (the lists are
// being submitted, so every resource they reference is alive). Bounded, no waits.
std::vector<LiveBinding> ListRootConstantBuffers(ID3D12CommandList* list)
{
    std::vector<LiveBinding> out;
    ListRootConstantBuffers(list, out);
    return out;
}
void ListRootConstantBuffers(ID3D12CommandList* list, std::vector<LiveBinding>& out)
{
    out.clear();
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    out.reserve(std::min<size_t>(ls->bindings.size(), 4096));
    for (const auto& b : ls->bindings)
        if (b.resource && (b.kind == NA_SNAP_ROOT_CBV || b.kind == NA_SNAP_TABLE_CBV) && !b.compute)
            out.push_back({b.resource, b.offset, b.size, b.op_index, b.param, b.kind == NA_SNAP_TABLE_CBV});
}
uint32_t ListCurrentGraphicsCbvs(ID3D12CommandList* list, LiveBinding* out, uint32_t max)
{
    if (!out || !max) return 0;
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return 0;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    uint32_t n = 0;
    size_t scanned = 0;
    for (auto it = ls->bindings.rbegin(); it != ls->bindings.rend() && n < max && scanned < 512; ++it, ++scanned) {
        const auto& b = *it;
        if (!b.resource || b.compute || (b.kind != NA_SNAP_ROOT_CBV && b.kind != NA_SNAP_TABLE_CBV)) continue;
        const bool table = b.kind == NA_SNAP_TABLE_CBV;
        bool seen = false; // a later binding of the same root parameter replaced this one
        for (uint32_t i = 0; i < n && !seen; ++i) seen = out[i].param == b.param && out[i].table == table && !table;
        if (seen) continue;
        out[n++] = {b.resource, b.offset, b.size, b.op_index, b.param, table};
    }
    return n;
}
uint32_t ListCurrentGraphicsSrvs(ID3D12CommandList* list, na_object_id* out, uint32_t max, bool* incomplete)
{
    bool cut = false;
    struct Report { bool* to; bool* cut; ~Report() { if (to) *to = *cut; } } report{incomplete, &cut};
    if (!out || !max) { cut = true; return 0; }
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) { cut = true; return 0; }
    std::lock_guard<std::mutex> bl(ls->bind_m);
    const auto signature = g_objs.find(canon(ls->root_sig[0]));
    if (signature == g_objs.end()) { cut = true; return 0; }
    const auto& params = signature->second.root_params;
    const auto& ranges = signature->second.root_ranges;
    uint32_t n = 0;
    for (size_t p = 0; p < ls->args[0].size() && p < params.size(); ++p) {
        const auto& arg = ls->args[0][p];
        if (params[p].param_type != NA_ROOT_TABLE) continue;
        if (arg.type != 1) continue;
        uint32_t slot = 0;
        auto* heap = bound_heap_for_gpu_locked(*ls, arg.value, &slot);
        if (!heap) { cut = true; continue; }
        bool bound = false;
        for (uint32_t h = 0; h < ls->nheaps; ++h) bound |= heap->key == ls->heaps[h];
        if (!bound) { cut = true; continue; }
        for (uint32_t r = 0; r < params[p].count && params[p].first_range + r < ranges.size(); ++r) {
            const auto& range = ranges[params[p].first_range + r];
            if (range.range_type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV) continue;
            // Wide ranges are walked up to kWide descriptors (a bindless table beyond that is
            // reported incomplete rather than read as its first entries).
            constexpr uint32_t kWide = 1024;
            if (range.table_offset == NA_UNKNOWN_U32 || range.num_descriptors > kWide) cut = true;
            if (range.table_offset == NA_UNKNOWN_U32) continue;
            SlotShared stripe;
            for (uint32_t k = 0; k < std::min<uint32_t>(range.num_descriptors, kWide); ++k) {
                const uint64_t index = uint64_t(slot) + range.table_offset + k;
                if (index >= heap->count) break;
                stripe.lock(heap, index);
                const auto& info = heap->info[static_cast<size_t>(index)];
                if (info.kind != NA_DESC_SRV || !info.resource) continue;
                bool seen = false;
                for (uint32_t i = 0; i < n && !seen; ++i) seen = out[i] == info.resource;
                if (seen) continue;
                if (n == max) { cut = true; return n; }
                out[n++] = info.resource;
            }
        }
    }
    return n;
}
bool ListReferences(ID3D12CommandList* list, na_object_id id)
{
    if (!id) return false;
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->uses_sorted ? std::binary_search(ls->uses.begin(),ls->uses.end(),id) :
        std::find(ls->uses.begin(), ls->uses.end(), id) != ls->uses.end();
}
bool ListRendersTo(ID3D12CommandList* list, na_object_id color, na_object_id depth)
{
    if (!color || !depth) return false;
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return std::any_of(ls->targets.begin(), ls->targets.end(), [&](const ListState::Target& t) { return t.same(color, depth); });
}
na::j2::InsertionDecision ListInsertionDecision(ID3D12CommandList* list, na_object_id color)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return {};
    std::lock_guard<std::mutex> bl(ls->bind_m);
    auto decision = ls->insertion.Analyze(color);
    decision.states_unknown = !ls->evidence_complete;
    return decision;
}
na::j2::ConsumerSignature ListConsumerSignature(ID3D12CommandList* list, na_object_id color)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return {};
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->insertion.AnalyzeConsumer(color);
}
bool ListColorEvents(ID3D12CommandList* list, na_object_id color, std::vector<na::j2::ColorEvent>& out)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->insertion.ColorEvents(color, out);
}
// Incremental rebuild (2026-11-09, run 48522d0: the first version rescanned EVERY slot of every heap
// under the exclusive g_m on the present thread whenever the set changed, and also took that lock on
// every Present while no scene was selected or after an overflow; D3D11On12's online view heap holds
// about a million descriptors, so each pass stalled the translator thread for milliseconds).
// Now: the ids are published first (exclusive g_m held only for that copy, no scan), then the slots
// are scanned in chunks of kHotScanChunk per Present under the SHARED g_m and each word's stripe,
// on the present thread. The scan only ADDS bits (the id set only grows), and every write or copy
// that lands during the scan computes its own bit from the already-published set, so when the
// last chunk is done the bits are exact. Until then g_hot_ready stays false (the original walk).
constexpr uint32_t kHotScanChunk = 32768; // slots per Present (~1.5 MB of SlotInfo, well under a millisecond)
// Scan state, under g_hot_scan_m: Present can run on several threads (one per chain), and two
// concurrent refreshes would share these; the second one simply leaves (try-lock, no waiting).
std::mutex g_hot_scan_m;
bool g_hot_scan_active = false;
size_t g_hot_scan_heap = 0;               // index into g_hot_scan_ids
uint32_t g_hot_scan_word = 0;
std::vector<na_object_id> g_hot_scan_ids; // heap ids snapshot when the scan began (heaps may come and go)
void RefreshReadFilter()
{
    if (g_hot_ready.load(std::memory_order_acquire) || t_host_work) return;
    std::unique_lock<std::mutex> scan(g_hot_scan_m, std::try_to_lock);
    if (!scan.owns_lock()) return; // another Present thread is refreshing
    uint64_t depth = 0, color = 0;
    GetLiveSelection(&depth, &color);
    if (!color) { g_hot_scan_active = false; return; } // nothing to filter for; no lock taken
    { std::lock_guard<std::mutex> lk(g_hot_pending_m); if (g_hot_overflow) return; }
    if (!g_hot_scan_active) {
        // Publish the grown id set, then start the scan from the first heap.
        na_object_id ids[kHotMax];
        uint32_t n = 0;
        {
            std::unique_lock<RegistryLock> lock(g_m); // brief: the id copy and the heap snapshot only
            std::lock_guard<std::mutex> lk(g_hot_pending_m);
            const auto add = [&](na_object_id id) {
                if (!id || id == NA_UNKNOWN_U64) return true;
                for (uint32_t i = 0; i < n; ++i) if (ids[i] == id) return true;
                if (n == kHotMax) return false;
                ids[n++] = id;
                return true;
            };
            bool fits = add(color);
            for (uint32_t i = 0; fits && i < g_hot_known_n; ++i) fits = add(g_hot_known[i]);
            for (uint32_t i = 0; fits && i < g_hot_pending_n; ++i) fits = add(g_hot_pending[i]);
            if (!fits) { g_hot_overflow = true; return; }
            std::copy_n(ids, n, g_hot_ids);
            g_hot_n = n;
            g_hot_color = color;
            std::copy_n(ids, n, g_hot_known);
            g_hot_known_n = n;
            g_hot_pending_n = 0;
            g_hot_scan_ids.clear();
            for (auto& h : g_heaps) if (h->hot) g_hot_scan_ids.push_back(h->id);
        }
        g_hot_scan_active = true;
        g_hot_scan_heap = 0;
        g_hot_scan_word = 0;
    }
    uint32_t budget = kHotScanChunk;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        while (budget && g_hot_scan_heap < g_hot_scan_ids.size()) {
            DescHeap* h = nullptr;
            for (auto& x : g_heaps) if (x->id == g_hot_scan_ids[g_hot_scan_heap]) { h = x.get(); break; }
            if (!h || !h->hot) { ++g_hot_scan_heap; g_hot_scan_word = 0; continue; } // retired meanwhile
            for (; g_hot_scan_word < h->nstripes && budget; ++g_hot_scan_word) {
                const uint64_t base = uint64_t(g_hot_scan_word) << kStripeShift;
                if (base >= h->count) break;
                uint64_t bits = 0;
                {
                    std::shared_lock<std::shared_mutex> stripe(h->stripes[g_hot_scan_word]);
                    for (uint32_t b = 0; b < 64 && base + b < h->count; ++b) {
                        const auto& si = h->info[static_cast<size_t>(base + b)];
                        if (si.kind == NA_DESC_SRV && hot_id_locked(si.resource)) bits |= 1ull << b;
                    }
                }
                if (bits) h->hot[g_hot_scan_word].fetch_or(bits, std::memory_order_relaxed); // adds only; writes keep their own bits exact
                budget -= static_cast<uint32_t>(std::min<uint64_t>(64, h->count - base));
            }
            if (g_hot_scan_word >= h->nstripes || (uint64_t(g_hot_scan_word) << kStripeShift) >= h->count) { ++g_hot_scan_heap; g_hot_scan_word = 0; }
        }
    }
    if (g_hot_scan_heap < g_hot_scan_ids.size()) return; // more next Present
    g_hot_scan_active = false;
    uint64_t d2 = 0, c2 = 0;
    GetLiveSelection(&d2, &c2);
    if (c2 != g_hot_color) return; // the colour moved during the scan: the next Present starts over
    {
        // The team (2026-11-09): the pending check and the ready publication must be one step under
        // g_hot_pending_m. mark_hot_candidate adds its id and stores ready=false under that mutex, so
        // a copy seen between an unlocked check and the store would have its false overwritten by our
        // true while its id and bits are absent (a false "no read" skip).
        std::lock_guard<std::mutex> lk(g_hot_pending_m);
        if (g_hot_pending_n != 0 || g_hot_overflow) return; // the set grew during the scan
        ++g_operation_revision; // per-list read caches were built without the filter; let them refill through it
        g_hot_rebuilds.fetch_add(1, std::memory_order_relaxed);
        g_hot_ready.store(true, std::memory_order_release);
    }
    // A colour change publishes ready=false without that mutex; re-check after our store so a change
    // in between cannot be left overwritten (either it lands after our store, or we undo ours here).
    uint64_t d3 = 0, c3 = 0;
    GetLiveSelection(&d3, &c3);
    if (c3 != g_hot_color) g_hot_ready.store(false, std::memory_order_release);
}
int FormatReadFilter(char* out, size_t n)
{
    bool overflow;
    uint32_t ids;
    { std::lock_guard<std::mutex> lk(g_hot_pending_m); overflow = g_hot_overflow; ids = g_hot_known_n; }
    return std::snprintf(out, n, "read_filter ready=%u ids=%u overflow=%u rebuilds=%llu skipped=%llu walked=%llu"
        " | desc_copy_calls simple=%llu multi=%llu batched=%llu batched_runs=%llu | view_writes=%llu deferred=%llu deferred_cbv=%llu flushes=%llu",
        g_hot_ready.load() ? 1u : 0u, ids, overflow ? 1u : 0u, (unsigned long long)g_hot_rebuilds.load(),
        (unsigned long long)g_hot_skipped.load(), (unsigned long long)g_hot_walked.load(),
        (unsigned long long)g_copy_simple.load(), (unsigned long long)g_copy_calls.load(),
        (unsigned long long)g_copy_batched.load(), (unsigned long long)g_copy_batched_runs.load(),
        (unsigned long long)g_c.writes.load(), (unsigned long long)g_deferred_writes.load(), (unsigned long long)g_deferred_cbvs.load(),
        (unsigned long long)g_deferred_flushes.load());
}
void SetDrawRuns(bool enabled) { g_runs_on.store(enabled, std::memory_order_relaxed); }
int FormatDrawRuns(char* out, size_t n)
{
    const auto full = [](RunStop k) { return static_cast<unsigned long long>(g_run_full[size_t(k)].load(std::memory_order_relaxed)); };
    const auto moved = [](RunMoved k) { return static_cast<unsigned long long>(g_run_moved[size_t(k)].load(std::memory_order_relaxed)); };
    return std::snprintf(out, n, "dx12_draw_runs on=%d draws_written_down=%llu binds_written_down=%llu filed=%llu "
        "full_looks{ready=%llu outside=%llu viewport=%llu reads=%llu lanes=%llu} "
        "refused{object=%llu full_screen=%llu busy=%llu selection=%llu sample=%llu descriptors=%llu copies=%llu resolve=%llu setup=%llu lanes=%llu object_motion=%llu}", g_runs_on.load() ? 1 : 0,
        (unsigned long long)g_run_draws.load(), (unsigned long long)g_run_binds.load(), (unsigned long long)g_run_files.load(),
        full(RunStop::Ready), full(RunStop::Outside), full(RunStop::Viewport), full(RunStop::Reads), full(RunStop::Lanes),
        moved(RunMoved::Object), moved(RunMoved::FullScreen), moved(RunMoved::Busy), moved(RunMoved::Selection), moved(RunMoved::Sample),
        moved(RunMoved::Descriptors), moved(RunMoved::Copies), moved(RunMoved::Resolve), moved(RunMoved::Setup), moved(RunMoved::Lanes),
        moved(RunMoved::Replay));
}
void ResetDerived()
{
    std::lock_guard<std::mutex> lk(g_derived_m);
    g_derived_n.store(0, std::memory_order_release);
}
na::j2::LiveConsumer ListLiveConsumer(ID3D12CommandList* list, na_object_id color)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return {};
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->insertion.Live(color);
}
void SetTableBindCallback(TableBindCallback cb) { g_table_cb.store(cb, std::memory_order_release); }
void SetEntryCallback(EntryCallback cb) { g_entry_cb.store(cb, std::memory_order_release); }
bool ListCurrentTargets(ID3D12CommandList* list, na_object_id* rt, na_object_id* ds)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (rt) *rt = ls->cur_rt;
    if (ds) *ds = ls->cur_ds;
    return true;
}
na_object_id ListLastDrawTarget(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return 0;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->last_draw_rt;
}
void SetRasterStateListener(RasterStateListener listener) { g_raster_listener.store(listener, std::memory_order_release); }
bool ListRasterScissors(ID3D12CommandList* list, RasterScissors& out)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->generation_known.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (!ls->raster_scissors_known || ls->in_render_pass) return false;
    out.recording = ls->generation.load() + 1;
    out.scissor_serial = ls->scissor_serial;
    out.ds = ls->cur_ds;
    out.count = ls->raster_scissor_count < 16 ? ls->raster_scissor_count : 16;
    static_assert(sizeof(RasterScissors::Rect) == sizeof(D3D12_RECT), "D3D12_RECT layout");
    std::memcpy(out.rects, ls->raster_scissors, out.count * sizeof(D3D12_RECT));
    return true;
}
na_object_id ListPipelineId(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* state = list ? list_state_locked(list, &id) : nullptr;
    if (!state) return 0;
    std::lock_guard<std::mutex> bindings(state->bind_m);
    const Obj* pipeline = pso_obj_locked(*state);
    return pipeline ? pipeline->id : 0;
}

bool ListDrawPlace(ID3D12CommandList* list, DrawPlace& out)
{
    std::shared_lock<RegistryLock> lock(g_m);
    ListState* ls = list ? list_state_locked(list, &out.list) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->generation_known.load()) return false;
    out.recording = ls->generation.load() + 1;
    std::lock_guard<std::mutex> bindings(ls->bind_m);
    out.rt = ls->cur_rt;
    out.ds = ls->cur_ds;
    out.rt_count = ls->cur_nrt;
    const auto* pipeline = pso_created_locked(*ls);
    out.depth_test = pipeline && pipeline->depth_enable == 1;
    return true;
}

bool ListDrawState(ID3D12CommandList* list, DrawInfo& out)
{
    DrawInfo r;
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->generation_known.load()) return false;
    r.list = lid;
    r.recording = ls->generation.load() + 1;
    const bool complete = ls->coverage_complete.load();
    std::lock_guard<std::mutex> bl(ls->bind_m);
    r.rt = ls->cur_rt; r.ds = ls->cur_ds; r.rt_count = ls->cur_nrt;
    r.rt_subresource = ls->cur_rt_sub;
    r.known_target_state = complete && ls->evidence_complete && ls->restorable && !ls->in_render_pass;
    r.query_active=ls->active_queries!=0;
    r.pixel_count_active=ls->active_pixel_counts!=0;
    r.restorable = complete && ls->raster_tracking && ls->restorable && !ls->in_render_pass && ls->raster_targets_known &&
                   ls->raster_viewports_known && ls->raster_scissors_known;
    if (ls->raster_viewports_known) {
        r.viewport_count = ls->raster_viewport_count < 16 ? ls->raster_viewport_count : 16;
        for (uint32_t i = 0; i < r.viewport_count; ++i) {
            const D3D12_VIEWPORT& v = ls->raster_viewports[i];
            const float f[6] = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth};
            std::memcpy(r.viewports[i], f, sizeof f);
        }
    }
    if (ls->raster_scissors_known) {
        r.scissor_count = ls->raster_scissor_count < 16 ? ls->raster_scissor_count : 16;
        for (uint32_t i = 0; i < r.scissor_count; ++i) {
            const D3D12_RECT& c = ls->raster_scissors[i];
            r.scissors[i][0] = c.left; r.scissors[i][1] = c.top; r.scissors[i][2] = c.right; r.scissors[i][3] = c.bottom;
        }
    }
    const auto pipeline = ls->pso ? g_objs.find(canon(ls->pso)) : g_objs.end();
    if (pipeline != g_objs.end() && pipeline->second.created.size() >= sizeof(na_ev_pipeline_created)) {
        const auto* p = reinterpret_cast<const na_ev_pipeline_created*>(pipeline->second.created.data());
        if (p->pipeline_kind == NA_PIPELINE_GRAPHICS || (p->pipeline_kind == NA_PIPELINE_STREAM && p->stage_hash[NA_STAGE_CS] == 0)) {
            r.pipeline_known = true;
            r.pixel_shader = p->stage_hash[NA_STAGE_PS];
            r.pso_rt_count = p->rt_count; r.rtv_format = p->rtv_formats[0]; r.dsv_format = p->dsv_format;
            r.samples = p->sample_count; r.blend_mask = p->blend_enable_mask;
            r.native_hud_affine=pipeline->second.native_hud_affine;
            r.blend_class=pipeline->second.blend_class;
            r.shader_readonly=pipeline->second.shader_readonly;
            r.shader_rejection=pipeline->second.shader_rejection;
            r.pixel_position=pipeline->second.pixel_position;
            r.depth_enable = p->depth_enable; r.depth_func = p->depth_func;
        }
    }
    out = r;
    return true;
}
void SetSceneBlendCapture(BeginSceneBlend begin, EndSceneBlend end)
{
    if (begin && end) g_scene_blend_end.store(end, std::memory_order_relaxed);
    g_scene_blend_begin.store(end ? begin : nullptr, std::memory_order_release);
}
uint64_t ListRecording(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->generation_known.load()) return 0;
    return ls->generation.load() + 1; // never 0
}
bool ListWorkTailUnchanged(ID3D12CommandList* list, bool arm)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* state = list ? list_state_locked(list, &id) : nullptr;
    if (!state || !state->recording_observed.load() || !state->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bindings(state->bind_m);
    if (!state->restorable || !state->evidence_complete || state->in_render_pass) return false;
    const auto tail = state->work_tail.load(std::memory_order_relaxed);
    if (arm) state->work_tail.store((tail & ListState::kTerminalCopy) | ListState::kTailWatched, std::memory_order_relaxed);
    return arm || (tail & ListState::kTailWatched);
}
na_object_id ListTerminalCopyDestination(ID3D12CommandList* list, na_object_id source)
{
    // A newly created list need not Reset before its first submission.
    // Check its installed table even when Reset has never cached coverage.
    using namespace na::hooking::variants;
    if (!list || CoverageOf(Kind::CommandList, list) != Coverage::Complete) return 0;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id list_id = 0;
    auto* state = list_state_locked(list, &list_id);
    if (!state || !state->recording_observed.load() || !state->generation_known.load()) return 0;
    std::lock_guard<std::mutex> bindings(state->bind_m);
    if (!state->evidence_complete || state->in_render_pass ||
        !(state->work_tail.load(std::memory_order_relaxed) & ListState::kTerminalCopy) ||
        state->copy_source != source) return 0;
    return state->copy_destination;
}
bool ListStateRestorable(ID3D12CommandList* l)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = l ? list_state_locked(l, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->restorable && !ls->in_render_pass;
}
bool ListShaderState(ID3D12CommandList* l, bool compute, ShaderState& out)
{
    ShaderState result;
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = l ? list_state_locked(l, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (!ls->restorable || ls->in_render_pass) return false;
    result.root = static_cast<ID3D12RootSignature*>(const_cast<void*>(ls->root_sig[compute ? 1 : 0]));
    result.list_type=ls->list_type;
    result.raster_restorable=ls->raster_tracking&&ls->raster_targets_known&&ls->raster_viewports_known&&ls->raster_scissors_known;
    result.target_serial=ls->target_serial;result.viewport_serial=ls->viewport_serial;result.scissor_serial=ls->scissor_serial;
    result.viewport_jitter=ls->vpj_applied?ls->vpj_value:0;
    result.root_serial=ls->root_serial[compute];result.restore_serial=ls->host_restore_serial;
    bound_heaps_locked(*ls);
    for (uint32_t i = 0; i < ls->nheaps; ++i) {
        const DescHeap* heap = ls->heap_metadata[i];
        if (!heap) return false;
        if (heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) result.resources = ls->heaps[i];
        else if (heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) result.samplers = ls->heaps[i];
        else return false;
    }
    const auto& args = ls->args[compute ? 1 : 0];
    if (args.size() > 64) return false;
    for (uint32_t p = 0; p < args.size(); ++p) {
        const auto& a = args[p];
        if (a.type == 2){result.cbv_params |= uint64_t(1) << p;result.cbv_serial[p]=a.serial;}
        if (a.type != 1) continue;
        uint32_t slot=0;const DescHeap* heap=bound_heap_for_gpu_locked(*ls,a.value,&slot);
        if (!heap) return false;
        result.tables[result.count++] = {p, a.value, heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    }
    out = result;
    return result.root != nullptr;
}
void PreserveAppliedViewportJitter(ID3D12CommandList* list,uint64_t sample)
{
    if(!sample)return;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id=0;auto* ls=list?list_state_locked(list,&id):nullptr;
    if(!ls)return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if(ls->vpj_scene==sample&&ls->vpj_value==sample)ls->vpj_applied=true;
}
void SetShaderOperationHook(ShaderLane lane, std::shared_ptr<ShaderOperationHook> hook)
{
    const auto index = static_cast<unsigned>(lane);
    if (index >= 2) return;
    std::shared_ptr<const ShaderHooks> prior;
    {
        std::lock_guard<std::mutex> lock(g_shader_hooks_m);
        prior = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
        auto next = std::make_shared<ShaderHooks>();
        if (prior) *next = *prior;
        next->lane[index] = std::move(hook);
        const bool enabled = !!next->lane[0] || !!next->lane[1];
        static auto& kept = *new std::vector<std::shared_ptr<const ShaderHooks>>(); // two or three in a process: hooks are set up once
        kept.push_back(next);
        g_shader_hooks_plain.store(enabled ? next.get() : nullptr, std::memory_order_release);
        std::atomic_store_explicit(&g_shader_hooks, std::shared_ptr<const ShaderHooks>(next), std::memory_order_release);
        g_shader_hooks_enabled.store(enabled, std::memory_order_release);
    } // old callbacks/resources can be destroyed outside the registration lock
}
void SetTextureTraceListener(TextureTraceListener listener) { g_texture_trace_listener.store(listener, std::memory_order_release); }
void SetDepthClearListener(DepthClearListener listener) { g_depth_clear_listener.store(listener, std::memory_order_release); }
void SetDepthReadableListener(DepthReadableListener listener) { g_dr_listener.store(listener, std::memory_order_release); }
void SetDepthPendingListener(DepthPendingListener listener) { g_dr_pending_listener.store(listener, std::memory_order_release); }
void SetDepthRealReadListener(DepthPendingListener listener) { g_dr_real_depth_listener.store(listener, std::memory_order_release); }
void DepthReaderPassStats(uint64_t& readers, uint64_t& copy_backs, uint64_t& real_depth, uint64_t& on_sample)
{
    readers = g_side_readers.load(std::memory_order_relaxed);
    copy_backs = g_side_copy_backs.load(std::memory_order_relaxed);
    real_depth = g_side_real_depth.load(std::memory_order_relaxed);
    on_sample = g_side_on_sample.load(std::memory_order_relaxed);
}
void SetDepthReadPending(ID3D12GraphicsCommandList* list) { t_dr_pending = list; }
bool ListHostDrawAllowed(ID3D12CommandList* list)
{
    if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    const auto owner = g_objs.find(canon(list));
    const bool have_targets = owner != g_objs.end() && owner->second.twins &&
                              owner->second.twins->obj[0] && owner->second.twins->obj[1];
    const auto arguments_fit = [](const auto& args) {
        return args.size() <= 64 && std::all_of(args.begin(), args.end(),
            [](const auto& arg) { return arg.consts.size() <= 64; });
    };
    return ls->raster_tracking && ls->restorable && !ls->in_render_pass && ls->raster_targets_known && have_targets &&
           ls->raster_viewports_known && ls->raster_scissors_known && ls->raster_topology_known &&
           ls->pso && ls->root_sig[0] && ls->nheaps && !ls->active_queries &&
           arguments_fit(ls->args[0]) && arguments_fit(ls->args[1]);
}
void SetSceneCornerWanted(bool wanted) { g_scene_corner_wanted.store(wanted, std::memory_order_relaxed); }
bool ListSceneCorner(ID3D12CommandList* list, float corner[2])
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls || !ls->generation_known.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (ls->scene_corner_of != ls->generation.load() + 1) return false;
    corner[0] = ls->scene_corner[0];
    corner[1] = ls->scene_corner[1];
    return true;
}
bool ListHostCopyAllowed(ID3D12CommandList* list)
{
    if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return !ls->in_render_pass;
}
bool ListPredication(ID3D12CommandList* list, ID3D12Resource** buffer, UINT64* offset, D3D12_PREDICATION_OP* op)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (!ls->predicate) return false;
    if (buffer) *buffer = ls->predicate;
    if (offset) *offset = ls->predicate_offset;
    if (op) *op = ls->predicate_op;
    return true;
}
void ViewportJitterDropped(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls) return;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (ls->vpj_applied) { ls->vpj_applied = false; ++ls->viewport_serial; }
}
void SetDepthReadTwin(ID3D12Resource* game_depth, ID3D12Resource* twin)
{
    // Twin first when setting, depth first when clearing: a view creation that sees the depth sees a twin.
    if (game_depth) { g_dr_twin.store(twin, std::memory_order_release); g_dr_depth.store(game_depth, std::memory_order_release); }
    else { g_dr_depth.store(nullptr, std::memory_order_release); g_dr_twin.store(nullptr, std::memory_order_release); }
}
uint32_t RedirectExistingDepthReads(ID3D12Resource* game_depth, ID3D12Resource* target)
{
    // Views of the depth plane the game made BEFORE the twin existed, and every copy of them the
    // registry has seen, each recreated with the game's EXACT view description (component mapping,
    // LOD clamp and all). A view whose description was not recorded is left alone.
    // Found under the registry lock (which first applies every queued view write), written after
    // it: the registry lock is never held across a D3D12 call. Each slot is then looked at again:
    // one the game wrote in that gap gets the game's own view back.
    if (!game_depth || !target) return 0;
    struct Hit { DescHeap* heap; uint64_t slot; D3D12_CPU_DESCRIPTOR_HANDLE handle; std::shared_ptr<const DescriptorDetails> details; };
    std::vector<Hit> hits;
    na_object_id id = 0;
    const auto depth_view = [&](const DescHeap::SlotInfo& si) {
        return si.kind == NA_DESC_SRV && si.resource == id && si.details && si.details->explicit_view &&
               depth_picture_view(si.details->srv);
    };
    {
        std::shared_lock<RegistryLock> lock(g_m);
        id = id_locked(game_depth);
        if (!id) return 0;
        for (const auto& h : g_heaps) {
            if (h->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !h->stripes) continue;
            for (uint32_t st = 0; st < h->nstripes; ++st) {
                const uint64_t base = uint64_t(st) << kStripeShift;
                if (base >= h->count) break;
                std::shared_lock<std::shared_mutex> stripe(h->stripes[st]);
                for (uint32_t b = 0; b < 64 && base + b < h->count; ++b) {
                    const auto& si = h->info[static_cast<size_t>(base + b)];
                    if (si.kind != NA_DESC_SRV || si.resource != id || !depth_plane_view(si.format)) continue;
                    if (!depth_view(si)) { g_dr_unknown_view.fetch_add(1, std::memory_order_relaxed); continue; }
                    hits.push_back({h.get(), base + b, {static_cast<SIZE_T>(h->cpu_start + (base + b) * h->increment)}, si.details});
                }
            }
        }
    }
    if (hits.empty()) return 0;
    ID3D12Device* device = nullptr;
    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || !device) return 0;
    HostWorkScope own;
    for (const Hit& hit : hits) o_CreateShaderResourceView(device, target, &hit.details->srv, hit.handle);
    // Second look. `again`: the game wrote the slot meanwhile; what it wrote is put back as it was written.
    struct Again { D3D12_CPU_DESCRIPTOR_HANDLE handle; std::shared_ptr<const DescriptorDetails> details; na_object_id resource; uint32_t kind; };
    std::vector<Again> again;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        for (const Hit& hit : hits) {
            bool live = false;
            for (const auto& h : g_heaps) if (h.get() == hit.heap) { live = true; break; }
            if (!live) continue; // the heap is gone; so is the slot
            const SlotShared stripe(hit.heap, hit.slot);
            const auto& si = hit.heap->info[static_cast<size_t>(hit.slot)];
            if (si.details == hit.details) continue;
            again.push_back({hit.handle, si.details, si.resource, si.kind});
        }
    }
    for (const Again& a : again) {
        g_dr_raced.fetch_add(1, std::memory_order_relaxed);
        if (a.kind != NA_DESC_SRV || !a.details) continue; // not a view this can rebuild: counted, left as the sweep wrote it
        ID3D12Resource* resource = a.resource == id ? target : AcquireResource(a.resource);
        if (a.resource != id && !resource) continue;
        const bool to_target = a.resource == id && a.details->explicit_view && depth_picture_view(a.details->srv);
        ID3D12Resource* use = a.resource == id ? (to_target ? target : game_depth) : resource;
        o_CreateShaderResourceView(device, use, a.details->explicit_view ? &a.details->srv : nullptr, a.handle);
        if (a.resource != id) resource->Release();
    }
    device->Release();
    g_dr_swept.fetch_add(hits.size(), std::memory_order_relaxed);
    return static_cast<uint32_t>(hits.size());
}
DepthReadStats GetDepthReadStats()
{
    return {g_dr_created.load(std::memory_order_relaxed), g_dr_swept.load(std::memory_order_relaxed),
            g_dr_readable.load(std::memory_order_relaxed), g_dr_other.load(std::memory_order_relaxed),
            g_dr_unknown_view.load(std::memory_order_relaxed), g_dr_raced.load(std::memory_order_relaxed)};
}

void SetTextureOperationHook(std::shared_ptr<TextureOperationHook> hook)
{
    SetTextureOperationHook(TextureLane::Effects, std::move(hook));
}
void SetTextureOperationHook(TextureLane lane, std::shared_ptr<TextureOperationHook> hook)
{
    const auto index = static_cast<unsigned>(lane);
    if (index >= 2) return;
    std::shared_ptr<const TextureHooks> prior;
    {
        std::lock_guard<std::mutex> lock(g_texture_hooks_m);
        prior = std::atomic_load_explicit(&g_texture_hooks, std::memory_order_acquire);
        auto next = std::make_shared<TextureHooks>();
        if (prior) *next = *prior;
        next->lane[index] = std::move(hook);
        std::atomic_store_explicit(&g_texture_hooks, std::shared_ptr<const TextureHooks>(next), std::memory_order_release);
    } // callbacks and GPU-owning objects are released outside the registry lock
}
void SetRasterStateTracking(bool enabled) { g_raster_tracking.store(enabled, std::memory_order_release); }
bool ListRasterStateTracked(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->raster_tracking && ls->restorable && !ls->in_render_pass;
}
bool ListRasterStateRestorable(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->raster_tracking && ls->restorable && !ls->in_render_pass && ls->raster_targets_known &&
        ls->raster_viewports_known && ls->raster_scissors_known && ls->raster_topology_known;
}
bool RestoreListState(ID3D12GraphicsCommandList* l,ID3D12GraphicsCommandList* destination,bool graphics_only,std::vector<uint64_t>* graphics_reads)
{
    // Snapshot under the locks, issue the calls without them (these calls run
    // under the caller's HostWorkScope, so they are not observed as the game's).
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heaps[2] = {};
    uint32_t nheaps = 0;
    const void* rs[2] = {};
    struct RootReplay {uint8_t type=0;uint64_t value=0;UINT count=0;uint32_t consts[64]{};};
    RootReplay args[2][64];UINT nargs[2]{};
    std::shared_ptr<Obj::Twins> raster_storage;
    D3D12_VIEWPORT viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    D3D12_RECT scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT viewport_count = 0, scissor_count = 0, rt_count = 0;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool vp_known = false, sc_known = false, topology_known = false, has_depth = false;
    D3D12_VERTEX_BUFFER_VIEW vertices[32]{};UINT vertex_mask=0;D3D12_INDEX_BUFFER_VIEW index{};bool index_known=false;
    FLOAT blend[4]={1,1,1,1};UINT stencil=0;
    ID3D12Resource* predicate=nullptr;UINT64 predicate_offset=0;D3D12_PREDICATION_OP predicate_op=D3D12_PREDICATION_OP_EQUAL_ZERO;
    {
        std::shared_lock<RegistryLock> rl(g_m);
        na_object_id lid = 0;
        ListState* ls = l ? list_state_locked(l, &lid) : nullptr;
        if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (!ls->restorable || ls->in_render_pass) return false;
        pso = ls->pso;
        vertex_mask=ls->vertex_mask;std::copy_n(ls->vertex_buffers,32,vertices);index=ls->index_buffer;index_known=ls->index_known;
        std::copy_n(ls->blend_factor,4,blend);stencil=ls->stencil_ref;
        predicate=ls->predicate;predicate_offset=ls->predicate_offset;predicate_op=ls->predicate_op;
        if(graphics_reads){
            graphics_reads->clear();
            const auto keep=[&](uint64_t id){if(id&&std::find(graphics_reads->begin(),graphics_reads->end(),id)==graphics_reads->end())graphics_reads->push_back(id);};
            const auto address=[&](uint64_t va){uint64_t id=0,offset=0;if(!va)return true;if(!resolve_va_locked(va,&id,&offset))return false;keep(id);return true;};
            for(UINT i=0;i<32;++i)if((vertex_mask&(1u<<i))&&!address(vertices[i].BufferLocation))return false;
            if(index_known&&!address(index.BufferLocation))return false;
            if(predicate){const auto p=g_objs.find(canon(predicate));if(p==g_objs.end())return false;keep(p->second.id);}
            const auto root=g_objs.find(canon(ls->root_sig[0]));if(root==g_objs.end())return false;
            for(UINT p=0;p<ls->args[0].size();++p){const auto& a=ls->args[0][p];
                if(a.type==2||a.type==3){if(!address(a.value))return false;}
                else if(a.type==4)return false;
                else if(a.type==1){
                    if(p>=root->second.root_params.size())return false;const auto& param=root->second.root_params[p];
                    if(param.first_range>root->second.root_ranges.size()||param.count>root->second.root_ranges.size()-param.first_range)return false;
                    UINT slot=0;const auto* heap=heap_for_gpu_locked(a.value,&slot);if(!heap)return false;
                    for(UINT j=0;j<param.count;++j){const auto& range=root->second.root_ranges[param.first_range+j];
                        if(range.range_type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)continue;
                        if(range.range_type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV||range.num_descriptors==UINT_MAX||range.table_offset==UINT_MAX||
                            range.table_offset>4096||range.num_descriptors>4096-range.table_offset||slot+range.table_offset>heap->count||range.num_descriptors>heap->count-slot-range.table_offset)return false;
                        for(UINT j2=0;j2<range.num_descriptors;++j2){
                            std::shared_ptr<const DescriptorDetails> det;
                            {const SlotShared stripe(heap,uint64_t(slot)+range.table_offset+j2);det=heap->info[slot+range.table_offset+j2].details;}
                            if(!det)return false;
                            if(det->kind==NA_DESC_CBV){if(!address(det->cbv.BufferLocation))return false;}
                            else keep(det->resource);
                        }
                    }
                }
            }
        }
        ++ls->host_restore_serial;
        nheaps = ls->nheaps;
        heaps[0] = ls->heaps[0];
        heaps[1] = ls->heaps[1];
        rs[0] = ls->root_sig[0];
        rs[1] = ls->root_sig[1];
        for(UINT c=0;c<(graphics_only?1u:2u);++c){if(ls->args[c].size()>64)return false;nargs[c]=UINT(ls->args[c].size());
            for(UINT p=0;p<nargs[c];++p){const auto& from=ls->args[c][p];auto& to=args[c][p];
                if(from.consts.size()>64)return false;to.type=from.type;to.value=from.value;to.count=UINT(from.consts.size());
                if(to.count)std::copy_n(from.consts.data(),to.count,to.consts);
                // A table bound from a heap the list has since replaced (the game set other
                // heaps after that bind) is stale: replaying it is invalid (D3D12 708) and the
                // game cannot draw with it either, so it is left unbound.
                if(to.type==1){UINT s=0;if(!bound_heap_for_gpu_locked(*ls,to.value,&s))to.type=0;}}}
        if (ls->raster_tracking) {
            vp_known = ls->raster_viewports_known; viewport_count = ls->raster_viewport_count;
            sc_known = ls->raster_scissors_known; scissor_count = ls->raster_scissor_count;
            topology_known = ls->raster_topology_known; topology = ls->raster_topology;
            if (vp_known) std::copy_n(ls->raster_viewports, viewport_count, viewports);
            if (sc_known) std::copy_n(ls->raster_scissors, scissor_count, scissors);
            if (ls->raster_targets_known) {
                const auto owner = g_objs.find(canon(l));
                if (owner != g_objs.end()) raster_storage = owner->second.twins;
                rt_count = ls->raster_rt_count; has_depth = ls->raster_has_depth;
            }
        }
    }
    if(destination)l=destination;
    if (nheaps) l->SetDescriptorHeaps(nheaps, heaps);
    for (uint32_t c = 0; c < (graphics_only?1u:2u); ++c) {
        if (!rs[c]) continue;
        auto* sig = static_cast<ID3D12RootSignature*>(const_cast<void*>(rs[c]));
        if (c) l->SetComputeRootSignature(sig); else l->SetGraphicsRootSignature(sig);
        for (UINT p = 0; p < nargs[c]; ++p) {
            const auto& a = args[c][p];
            switch (a.type) {
            case 1: { D3D12_GPU_DESCRIPTOR_HANDLE h{a.value}; if (c) l->SetComputeRootDescriptorTable(p, h); else l->SetGraphicsRootDescriptorTable(p, h); break; }
            case 2: if (c) l->SetComputeRootConstantBufferView(p, a.value); else l->SetGraphicsRootConstantBufferView(p, a.value); break;
            case 3: if (c) l->SetComputeRootShaderResourceView(p, a.value); else l->SetGraphicsRootShaderResourceView(p, a.value); break;
            case 4: if (c) l->SetComputeRootUnorderedAccessView(p, a.value); else l->SetGraphicsRootUnorderedAccessView(p, a.value); break;
            case 5: if (a.count) { if (c) l->SetComputeRoot32BitConstants(p, a.count, a.consts, 0); else l->SetGraphicsRoot32BitConstants(p, a.count, a.consts, 0); } break;
            default: break;
            }
        }
    }
    if (pso) l->SetPipelineState(pso);
    if(destination){
        for(UINT i=0;i<32;++i)if(vertex_mask&(1u<<i))l->IASetVertexBuffers(i,1,&vertices[i]);
        if(index_known)l->IASetIndexBuffer(index.BufferLocation?&index:nullptr);
        l->OMSetBlendFactor(blend);l->OMSetStencilRef(stencil);
        l->SetPredication(predicate,predicate_offset,predicate_op);
    }
    if (raster_storage && raster_storage->obj[0] && raster_storage->obj[1]) {
        const auto rt = static_cast<ID3D12DescriptorHeap*>(raster_storage->obj[0])->GetCPUDescriptorHandleForHeapStart();
        const auto ds = static_cast<ID3D12DescriptorHeap*>(raster_storage->obj[1])->GetCPUDescriptorHandleForHeapStart();
        l->OMSetRenderTargets(rt_count, rt_count ? &rt : nullptr, TRUE, has_depth ? &ds : nullptr);
    }
    if (vp_known) l->RSSetViewports(viewport_count, viewport_count ? viewports : nullptr);
    if (sc_known) l->RSSetScissorRects(scissor_count, scissor_count ? scissors : nullptr);
    if (topology_known) l->IASetPrimitiveTopology(topology);
    return true;
}
bool RestoreBindingState(ID3D12GraphicsCommandList* l,bool compute,bool restore_heaps,uint64_t cbvs,bool targets,bool vp,bool sc,ID3D12RootSignature* expected_root){
    ID3D12DescriptorHeap* heaps[2]{};UINT heap_count=0;
    struct Table{UINT param;uint64_t address;};Table tables[2][64]{};UINT table_count[2]{};
    uint64_t addresses[64]{};D3D12_VIEWPORT viewports[16]{};D3D12_RECT scissors[16]{};
    UINT viewport_count=0,scissor_count=0,rt_count=0;bool depth=false;
    std::shared_ptr<Obj::Twins> storage;
    {std::shared_lock<RegistryLock> lock(g_m);na_object_id id=0;auto* ls=l?list_state_locked(l,&id):nullptr;
        if(!ls||!ls->recording_observed.load()||!ls->coverage_complete.load())return false;
        std::lock_guard<std::mutex> bind(ls->bind_m);if(!ls->restorable||ls->in_render_pass)return false;
        if(expected_root&&ls->root_sig[compute]!=expected_root)cbvs=0;
        if(restore_heaps){heap_count=ls->nheaps;std::copy_n(ls->heaps,heap_count,heaps);
            for(UINT c=0;c<2;++c){if(ls->args[c].size()>64)return false;
                for (UINT p = 0; p < ls->args[c].size(); ++p) {
                    const auto& arg = ls->args[c][p];
                    UINT slot = 0;
                    if (arg.type == 1 && bound_heap_for_gpu_locked(*ls, arg.value, &slot))
                        tables[c][table_count[c]++] = {p, arg.value};
                }
            }
        }
        for(UINT p=0;p<64;++p)if(cbvs&(uint64_t(1)<<p)){
            if(p>=ls->args[compute].size()||ls->args[compute][p].type!=2)return false;addresses[p]=ls->args[compute][p].value;}
        if(targets||vp||sc){if(!ls->raster_tracking)return false;
            if(targets){if(!ls->raster_targets_known)return false;const auto owner=g_objs.find(canon(l));
                if(owner==g_objs.end()||!owner->second.twins||!owner->second.twins->obj[0]||!owner->second.twins->obj[1])return false;
                storage=owner->second.twins;rt_count=ls->raster_rt_count;depth=ls->raster_has_depth;}
            if(vp){if(!ls->raster_viewports_known)return false;viewport_count=ls->raster_viewport_count;std::copy_n(ls->raster_viewports,viewport_count,viewports);}
            if(sc){if(!ls->raster_scissors_known)return false;scissor_count=ls->raster_scissor_count;std::copy_n(ls->raster_scissors,scissor_count,scissors);}}
    }
    if(restore_heaps){l->SetDescriptorHeaps(heap_count,heap_count?heaps:nullptr);
        for(UINT c=0;c<2;++c)for(UINT i=0;i<table_count[c];++i){const auto& table=tables[c][i];
            if(c)l->SetComputeRootDescriptorTable(table.param,{table.address});else l->SetGraphicsRootDescriptorTable(table.param,{table.address});}}
    for(UINT p=0;p<64;++p)if(cbvs&(uint64_t(1)<<p)){
        if(compute)l->SetComputeRootConstantBufferView(p,addresses[p]);else l->SetGraphicsRootConstantBufferView(p,addresses[p]);}
    if(targets){if(!storage->obj[0]||!storage->obj[1])return false;
        const auto rt=static_cast<ID3D12DescriptorHeap*>(storage->obj[0])->GetCPUDescriptorHandleForHeapStart();
        const auto ds=static_cast<ID3D12DescriptorHeap*>(storage->obj[1])->GetCPUDescriptorHandleForHeapStart();
        l->OMSetRenderTargets(rt_count,rt_count?&rt:nullptr,TRUE,depth?&ds:nullptr);}
    if(vp)l->RSSetViewports(viewport_count,viewport_count?viewports:nullptr);
    if(sc)l->RSSetScissorRects(scissor_count,scissor_count?scissors:nullptr);
    return true;
}
bool ListClearsTarget(ID3D12CommandList* list, na_object_id target)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return std::find(ls->cleared.begin(), ls->cleared.end(), target) != ls->cleared.end();
}
bool ListSamplesTexture(ID3D12CommandList* list, na_object_id texture)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return std::find(ls->sampled_textures.begin(), ls->sampled_textures.end(), texture) != ls->sampled_textures.end();
}
bool ListSceneSubresource(ID3D12CommandList* list, na_object_id color, na_object_id depth, uint32_t* sub, uint32_t* depth_sub)
{
    if (!sub || !depth_sub) return false;
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    auto last = std::find_if(ls->targets.rbegin(), ls->targets.rend(), [&](const ListState::Target& t) { return t.same(color, depth); });
    if (last == ls->targets.rend()) return false;
    *sub = last->rt_sub;
    *depth_sub = last->ds_sub;
    return true;
}
uint32_t ListTargetsAfter(ID3D12CommandList* list, na_object_id color, na_object_id depth)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load()) return 0;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    auto last = std::find_if(ls->targets.rbegin(), ls->targets.rend(), [&](const ListState::Target& t) { return t.same(color, depth); });
    if (last == ls->targets.rend()) return 0;
    std::vector<na_object_id> others;
    for (auto it = last.base(); it != ls->targets.end(); ++it)
        if (it->rt != color && std::find(others.begin(), others.end(), it->rt) == others.end()) others.push_back(it->rt);
    return static_cast<uint32_t>(others.size());
}
// State of ONE subresource after `list`: the last barrier naming that subresource
// or all of them. Games commonly transition depth and stencil planes (or mips,
// array slices) separately; the whole-resource query refuses those.
StateLookup ListStateSub(ID3D12CommandList* list, na_object_id id, uint32_t sub, uint32_t* state)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return StateLookup::Unavailable;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (!ls->evidence_complete) return StateLookup::Unavailable;
    for (auto it = ls->states.rbegin(); it != ls->states.rend(); ++it) {
        if (it->resource != id) continue;
        if (it->subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && it->subresource != sub) continue; // another plane/mip/slice
        if (it->state_after == kStatePending) return StateLookup::Unavailable;
        *state = it->state_after;
        return StateLookup::Known;
    }
    return StateLookup::Absent;
}
bool ListLastStateSub(ID3D12CommandList* list, na_object_id id, uint32_t sub, uint32_t* state)
{
    return ListStateSub(list, id, sub, state) == StateLookup::Known;
}
bool ListInRenderPass(ID3D12CommandList* list)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls) return true;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    return ls->in_render_pass;
}
bool ListStateFlags(ID3D12CommandList* list, bool* observed, bool* coverage, bool* evidence)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls) return false;
    if (observed) *observed = ls->recording_observed.load();
    if (coverage) *coverage = ls->coverage_complete.load();
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (evidence) *evidence = ls->evidence_complete;
    return true;
}
bool ListLastState(ID3D12CommandList* list, na_object_id id, uint32_t* state)
{
    std::shared_lock<RegistryLock> rl(g_m);
    na_object_id lid = 0;
    ListState* ls = list ? list_state_locked(list, &lid) : nullptr;
    if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (!ls->evidence_complete) return false;
    for (auto it = ls->states.rbegin(); it != ls->states.rend(); ++it) {
        if (it->resource != id) continue;
        if (it->subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) return false; // per-subresource: not handled
        if (it->state_after == kStatePending) return false;
        *state = it->state_after;
        return true;
    }
    return false;
}
uint32_t WriteBuffer(na_object_id res, uint64_t offset, const void* src, uint32_t n, BufferMapPolicy policy)
{
    if (!res || !src || !n) return 0;
    ID3D12Resource* rewrite = nullptr;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto it = g_buffers.find(res);
        if (it == g_buffers.end() || !it->second.cpu_visible || offset >= it->second.width || it->second.width - offset < n) return 0;
        if (it->second.cpu) return guarded_copy(it->second.cpu + offset, src, n) ? n : 0;
        if (!it->second.ever_mapped && policy == BufferMapPolicy::Observed) return 0;
        auto key = g_res_keys.find(res);
        if (key != g_res_keys.end()) static_cast<IUnknown*>(const_cast<void*>(key->second))->QueryInterface(IID_PPV_ARGS(&rewrite));
    }
    if (!rewrite) return 0;
    bool ok = false;
    const bool was_host = t_host_work;
    t_host_work = true;
    const D3D12_RANGE none{0, 0};
    void* p = nullptr;
    if (SUCCEEDED(rewrite->Map(0, &none, &p))) {
        ok = p && guarded_copy(static_cast<uint8_t*>(p) + offset, src, n);
        const D3D12_RANGE written = p ? D3D12_RANGE{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + n)} : none;
        rewrite->Unmap(0, &written);
    }
    t_host_work = was_host;
    rewrite->Release();
    return ok ? n : 0;
}
uint32_t ReadBuffer(na_object_id res, uint64_t offset, void* dst, uint32_t n, BufferMapPolicy policy)
{
    if (!res || !dst || !n) return 0;
    ID3D12Resource* reread = nullptr;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto it = g_buffers.find(res);
        if (it == g_buffers.end() || !it->second.cpu_visible || offset >= it->second.width) return 0;
        n = static_cast<uint32_t>(std::min<uint64_t>(n, it->second.width - offset));
        if (it->second.cpu) return guarded_copy(dst, it->second.cpu + offset, n) ? n : 0;
        if (!it->second.ever_mapped && policy == BufferMapPolicy::Observed) return 0;
        auto key = g_res_keys.find(res);
        if (key != g_res_keys.end()) static_cast<IUnknown*>(const_cast<void*>(key->second))->QueryInterface(IID_PPV_ARGS(&reread));
    }
    if (!reread) return 0;
    bool ok = false;
    const bool was_host = t_host_work;
    t_host_work = true;
    const D3D12_RANGE rr{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + n)};
    void* p = nullptr;
    if (SUCCEEDED(reread->Map(0, &rr, &p))) {
        ok = p && guarded_copy(dst, static_cast<const uint8_t*>(p) + offset, n);
        const D3D12_RANGE none{0, 0};
        reread->Unmap(0, &none);
    }
    t_host_work = was_host;
    reread->Release();
    return ok ? n : 0;
}
bool KnownSubStateOnQueueNow(ID3D12CommandQueue* queue, na_object_id id, uint32_t sub, uint32_t* state)
{
    const auto qid=queue?lookup(queue):0;
    return qid && state && id && known_state(id,sub,qid,0,state);
}
bool KnownSubStateNow(na_object_id id, uint32_t sub, uint32_t* state)
{
    if (!state || !id || g_known_disabled.load() || g_unhooked_queues.load()) return false;
    std::lock_guard<std::mutex> lock(g_known_m);
    if (g_unknown_inflight) return false;
    auto it = g_known.find(id);
    if (it == g_known.end() || it->second.in_flight) return false;
    auto s = it->second.subs.find(sub);
    const uint32_t v = s != it->second.subs.end() ? s->second : (it->second.has_all ? it->second.all : kStatePending);
    if (v == kStatePending || v == D3D12_RESOURCE_STATE_COMMON) return false;
    *state = v;
    return true;
}
void DescribeStateEvidence(ID3D12CommandList* list, na_object_id id, uint32_t sub, char* text, size_t capacity)
{
    uint32_t kind = NA_UNKNOWN_U32;
    bool covered = false, complete = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        const auto key = g_res_keys.find(id);
        if (key != g_res_keys.end()) {
            const auto obj = g_objs.find(key->second);
            if (obj != g_objs.end() && obj->second.created.size() >= sizeof(na_ev_resource_created))
                kind = reinterpret_cast<const na_ev_resource_created*>(obj->second.created.data())->creation_kind;
        }
        na_object_id lid = 0;
        auto* ls = list ? list_state_locked(list, &lid) : nullptr;
        if (ls) {
            std::lock_guard<std::mutex> bl(ls->bind_m);
            covered = ls->recording_observed.load() && ls->coverage_complete.load();
            complete = ls->evidence_complete;
        }
    }
    std::lock_guard<std::mutex> lock(g_known_m);
    const auto k = g_known.find(id);
    uint32_t value = kStatePending;
    const char* why = kResetNames[kResetNone];
    if (k != g_known.end()) {
        const auto s = k->second.subs.find(sub);
        value = s != k->second.subs.end() ? s->second : k->second.has_all ? k->second.all : kStatePending;
        if (k->second.reset_why < sizeof kResetNames / sizeof kResetNames[0]) why = kResetNames[k->second.reset_why];
    }
    std::snprintf(text, capacity, "kind=%u list_covered=%u list_complete=%u registered=%u state=0x%x last_unknown=%s marks=%u unknown_submissions=%u disabled=%u unhooked_queues=%llu",
                  kind, covered ? 1u : 0u, complete ? 1u : 0u, k != g_known.end() ? 1u : 0u, value, why,
                  k != g_known.end() ? k->second.in_flight : 0u, g_unknown_inflight,
                  g_known_disabled.load() ? 1u : 0u, static_cast<unsigned long long>(g_unhooked_queues.load()));
}
bool KnownSubStateInCurrentSubmission(na_object_id id, uint32_t sub, uint32_t* state)
{
    const SubmissionCapture* c = t_cur_cap;
    if (!c || !state || !id || !c->in_store || c->unknown_marked || c->copy_queue) return false;
    if (g_known_disabled.load() || g_unhooked_queues.load()) return false;
    std::lock_guard<std::mutex> lock(g_known_m);
    if (g_unknown_inflight) return false;
    auto it = g_known.find(id);
    if (it == g_known.end()) return false;
    if (it->second.in_flight > c->SelfMarks(id) || (it->second.queue && it->second.queue != t_cur_qid)) return false;
    auto s = it->second.subs.find(sub);
    const uint32_t v = s != it->second.subs.end() ? s->second : (it->second.has_all ? it->second.all : kStatePending);
    if (v == kStatePending || v == D3D12_RESOURCE_STATE_COMMON) return false;
    *state = v;
    return true;
}
bool KnownStateInCurrentSubmission(na_object_id id, uint32_t* state)
{
    const SubmissionCapture* c = t_cur_cap;
    if (!c || !state || !id || !c->in_store || c->unknown_marked || c->copy_queue) return false;
    if (g_known_disabled.load() || g_unhooked_queues.load()) return false;
    std::lock_guard<std::mutex> lock(g_known_m);
    if (g_unknown_inflight) return false;
    auto it = g_known.find(id);
    if (it == g_known.end() || !it->second.subs.empty() || !it->second.has_all) return false; // per-subresource: not handled
    if (it->second.in_flight > c->SelfMarks(id) || (it->second.queue && it->second.queue != t_cur_qid)) return false;
    const uint32_t v = it->second.all;
    if (v == kStatePending || v == D3D12_RESOURCE_STATE_COMMON) return false;
    *state = v;
    return true;
}
namespace {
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
// One pass for variant (level, af). Returns how many objects lacked it, or SIZE_MAX when
// the choice changed meanwhile (the caller starts over with the new one).
// Background pool for pipeline compiles. Set by the
// host after it starts na::background; unset (tests, early boot) = everything on this thread.
std::atomic<BackgroundSubmit> g_bg_submit{nullptr};
void publish_variant(const FillItem& it, int af, std::shared_ptr<Obj::Twins> built)
{
    if (built) {
        std::unique_lock<RegistryLock> lock(g_m);
        const auto f = g_objs.find(it.key);
        if (f != g_objs.end() && f->second.id == it.id && f->second.af_sets[af] == it.base) f->second.af_sets[af].swap(built);
    }
    // `built` now holds the replaced set (or an unused new one): released here, outside g_m
    built.reset();
    g_var_done.fetch_add(1, std::memory_order_relaxed);
}
void fill_pso_item(const FillItem& it, int level, int af)
{
    std::shared_ptr<Obj::Twins> rs_set;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        const auto f = g_objs.find(it.recipe->rs_key);
        if (f != g_objs.end() && f->second.id == it.recipe->rs_id) rs_set = f->second.af_sets[af];
    }
    if (!rs_set || !rs_set->built[level]) { g_var_done.fetch_add(1, std::memory_order_relaxed); return; } // next pass
    const VariantRecipe& r = *it.recipe;
    // Static root variants are cheap and may already cover several levels.
    // Compile only the requested PSO level before making this choice live.
    publish_variant(it, af, build_pso_set([&r](ID3D12RootSignature* trs) { return r.make(trs); }, *rs_set, it.base.get(), 1u << level));
}
// Pipelines of one pass, shared out item by item between this thread and up to two pool jobs
// (D3D12 pipeline creation is free-threaded). Owned by a shared_ptr so a job that starts late,
// or one still running when this thread gives up at process exit, never touches a dead frame.
struct PsoBatch {
    std::vector<FillItem> items;
    std::atomic<size_t> next{0};
    std::atomic<bool> stopped{false};
    std::mutex m;
    std::condition_variable cv;
    int running = 0;
    int level = 0, af = 0;
    uint32_t v = 0;
    void run()
    {
        for (;;) {
            if (g_var_want.load(std::memory_order_relaxed) != v || g_process_exiting.load(std::memory_order_acquire)) { stopped = true; return; }
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= items.size()) return;
            fill_pso_item(items[i], level, af);
        }
    }
};
size_t fill_pass(int level, int af, uint32_t v)
{
    std::vector<FillItem> rs_items, pso_items;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        for (const auto& kv : g_objs) {
            const Obj& o = kv.second;
            if (o.variant_kind != 1 || !o.recipe) continue;
            const auto& set = o.af_sets[af];
            if (set && set->built[level]) continue;
            auto& to = o.recipe->kind == VariantRecipe::RootSignature ? rs_items : pso_items;
            to.push_back({kv.first, o.id, o.recipe, set});
        }
    }
    const size_t found = rs_items.size() + pso_items.size();
    g_var_total.store(found, std::memory_order_relaxed);
    g_var_done.store(0, std::memory_order_relaxed);
    for (const auto& it : rs_items) { // root signatures: cheap, kept in order on this thread
        if (g_var_want.load(std::memory_order_relaxed) != v) return SIZE_MAX;
        publish_variant(it, af, build_rs_set(*it.recipe, af, 1u << level, it.base.get()));
    }
    if (pso_items.empty()) return found;
    auto batch = std::make_shared<PsoBatch>();
    batch->items = std::move(pso_items);
    batch->level = level; batch->af = af; batch->v = v;
    if (const BackgroundSubmit submit = g_bg_submit.load(std::memory_order_acquire); submit && batch->items.size() >= 16) {
        for (int k = 0; k < 2; ++k) {
            { std::lock_guard<std::mutex> l(batch->m); ++batch->running; }
            const bool queued = submit([batch] {
                batch->run();
                { std::lock_guard<std::mutex> l(batch->m); --batch->running; }
                batch->cv.notify_all();
            });
            if (!queued) { std::lock_guard<std::mutex> l(batch->m); --batch->running; }
        }
    }
    batch->run(); // this thread takes items too
    {
        std::unique_lock<std::mutex> l(batch->m);
        while (batch->running > 0) {
            batch->cv.wait_for(l, std::chrono::seconds(1));
            if (g_process_exiting.load(std::memory_order_acquire)) return SIZE_MAX;
        }
    }
    g_mip_parallel_passes.fetch_add(batch->items.size() >= 16 && g_bg_submit.load(std::memory_order_relaxed) ? 1 : 0, std::memory_order_relaxed);
    return batch->stopped.load() ? SIZE_MAX : found;
}
void variant_worker()
{
    na::background::PreferEfficiencyCores(); // our own background thread: efficiency cores preferred (background/efficiency.hpp)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // compiles yield to the game's threads
    for (;;) {
        uint32_t v = 0;
        bool refill = false;
        {
            std::unique_lock<std::mutex> lk(g_var_m);
            while (!g_var_cv.wait_for(lk, std::chrono::seconds(1), [] {
                return g_var_want.load(std::memory_order_relaxed) != g_var_live.load(std::memory_order_relaxed) ||
                       g_var_missing.load(std::memory_order_relaxed);
            })) {
                if (g_process_exiting.load(std::memory_order_acquire)) return;
            }
            if (g_process_exiting.load(std::memory_order_acquire)) return;
            v = g_var_want.load(std::memory_order_relaxed);
            refill = v == g_var_live.load(std::memory_order_relaxed);
            g_var_missing.store(false, std::memory_order_relaxed);
        }
        bool aborted = false;
        if (v && g_mip_live_enabled.load(std::memory_order_relaxed)) {
            for (int pass = 0; pass < 6; ++pass) { // objects created during a pass are caught by the next
                const size_t found = fill_pass(var_level(v), var_af(v), v);
                if (found == SIZE_MAX) { aborted = true; break; }
                if (!found) break;
            }
        }
        if (aborted) continue;
        if (!v && g_af_follow.load(std::memory_order_acquire) == 1) {
            // The game is still loading and nothing is activated yet: build the one variant the saved
            // settings will activate, so it is complete at the first frame. The other levels wait until
            // then; built now they would be made for the game's own filtering, which nobody will use.
            const int level = g_pre_level.load(std::memory_order_relaxed), af = g_pre_af.load(std::memory_order_relaxed);
            if ((level || af) && g_mip_live_enabled.load(std::memory_order_relaxed)) fill_pass(level, af, v);
            std::unique_lock<std::mutex> lk(g_var_m);
            g_var_cv.wait_for(lk, std::chrono::seconds(1), [] {
                return g_var_want.load(std::memory_order_relaxed) != 0 || g_process_exiting.load(std::memory_order_acquire);
            });
            continue;
        }
        if (refill) {
            // Idle: warm the other selectable levels (see g_mip_prewarm) so a switch is immediate.
            // fill_pass gives up as soon as a new choice arrives; the loop above then serves it.
            if (g_mip_live_enabled.load(std::memory_order_relaxed) && g_mip_prewarm.load(std::memory_order_relaxed)) {
                const int af = var_af(v);
                const uint32_t levels = (0x7u | g_mip_level_mask.load(std::memory_order_relaxed)) & ~(af == 0 ? 1u : 0u);
                for (int level = 0; level < kMipCount; ++level) {
                    if (!(levels >> level & 1u) || level == var_level(v)) continue;
                    bool built_any = false, stop = false;
                    for (int pass = 0; pass < 6; ++pass) {
                        const size_t found = fill_pass(level, af, v);
                        if (found == SIZE_MAX || g_process_exiting.load(std::memory_order_acquire)) { stop = true; break; }
                        if (!found) break;
                        built_any = true;
                    }
                    if (stop) break;
                    if (built_any) g_mip_warmed.fetch_add(1, std::memory_order_relaxed);
                }
                // the in-use level's own counters for the menu/status line
                g_var_total.store(0, std::memory_order_relaxed);
                g_var_done.store(0, std::memory_order_relaxed);
            }
            // Rate-limit refill notifications, but let a user's new choice preempt immediately.
            std::unique_lock<std::mutex> lk(g_var_m);
            g_var_cv.wait_for(lk, std::chrono::seconds(1), [v] {
                return g_var_want.load(std::memory_order_relaxed) != v || g_process_exiting.load(std::memory_order_acquire);
            });
            continue;
        } // never spin on stragglers
        {
            std::lock_guard<std::mutex> lk(g_var_m);
            if (g_var_want.load(std::memory_order_relaxed) == v) {
                if (v && g_mip_live_enabled.load(std::memory_order_relaxed)) g_mip_switched.store(true, std::memory_order_release);
                const uint32_t was_live = g_var_live.load(std::memory_order_relaxed);
                g_var_live.store(v, std::memory_order_release);
                if (was_live != v)
                    na::eventlog::Emit("mip_af", "live bias=%.3f af=%u was{bias=%.3f af=%u} took_ms=%llu objects=%llu/%llu static_changed=%llu",
                                       kMipLevels[var_level(v)], kAfLevels[var_af(v)], kMipLevels[var_level(was_live)], kAfLevels[var_af(was_live)],
                                       (unsigned long long)(GetTickCount64() - g_var_request_tick.load(std::memory_order_relaxed)),
                                       (unsigned long long)g_var_done.load(std::memory_order_relaxed), (unsigned long long)g_var_total.load(std::memory_order_relaxed),
                                       (unsigned long long)g_var_static_changed[var_level(v) * 4 + var_af(v)].load(std::memory_order_relaxed));
                // Activation is itself an idle-work request. No subsequent game draw or
                // missing-object lookup is required to start warming the other choices.
                if (g_mip_prewarm.load(std::memory_order_relaxed)) g_var_missing.store(true, std::memory_order_relaxed);
            }
        }
        g_var_cv.notify_all();
    }
}
template <typename F>
void request_variant(F&& change)
{
    {
        std::lock_guard<std::mutex> lk(g_var_m);
        const uint32_t w = g_var_want.load(std::memory_order_relaxed);
        g_var_want.store(change(w), std::memory_order_relaxed);
        g_var_request_tick.store(GetTickCount64(), std::memory_order_relaxed);
        if (!g_var_started) {
            g_var_started = true;
            g_var_missing.store(true, std::memory_order_relaxed); // original/Off can warm alternatives too
            std::thread(variant_worker).detach();
        }
    }
    g_var_cv.notify_all();
}
} // namespace
void SetSamplerMipBias(float bias)
{
    const int level = nearest_mip_level(bias);
    {
        static na::eventlog::Edge e;
        int64_t was = 0;
        if (e.Changed(level, &was))
            na::eventlog::Emit("mip", "requested bias=%.3f level=%d asked=%.3f was_level=%lld", kMipLevels[level], level, bias, (long long)was);
    }
    g_mip_bias.store(kMipLevels[level], std::memory_order_relaxed); // sampler descriptors created from now on
    request_variant([level](uint32_t w) { return var_pack(level, var_af(w)); });
}
float SamplerMipBias() { return kMipLevels[var_level(g_var_want.load(std::memory_order_relaxed))]; }
void SetSamplerMipBiasLive(float bias) { SetSamplerMipBias(bias); }
void SetSamplerMipBiasLiveEnabled(bool on) { g_mip_live_enabled.store(on, std::memory_order_relaxed); }
void SetSamplerMipPrewarm(bool on) {
    if (g_mip_prewarm.exchange(on, std::memory_order_relaxed) || !on) return;
    g_var_missing.store(true, std::memory_order_relaxed);
    g_var_cv.notify_one();
}
void SetBackgroundSubmitter(BackgroundSubmit submit) { g_bg_submit.store(submit, std::memory_order_release); }
void SetSamplerMipLevelsWanted(const float* biases, int n)
{
    uint32_t mask = 0;
    for (int i = 0; i < n; ++i) mask |= 1u << nearest_mip_level(biases[i]);
    g_mip_level_mask.store(mask, std::memory_order_relaxed);
    if (n > 0) g_pre_level.store(nearest_mip_level(biases[0]), std::memory_order_relaxed);
}
bool WaitSamplerVariant(uint32_t timeout_ms)
{
    std::unique_lock<std::mutex> lk(g_var_m);
    return g_var_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [] {
        return g_var_want.load(std::memory_order_relaxed) == g_var_live.load(std::memory_order_relaxed);
    });
}
void SetComparisonRecording(bool enabled)
{
    g_comparison_recording.store(enabled ? g_comparison_next.fetch_add(1) + 1 : 0, std::memory_order_release);
}
bool TakeComparisonScene(ID3D12CommandQueue* queue)
{
    if (!queue) return false;
    na_object_id id = 0;
    const auto q = queue_state(queue, &id);
    const auto epoch = g_comparison_recording.load(std::memory_order_acquire);
    if (!epoch || !q || q->comparison_epoch.load() != epoch) return false;
    std::unique_lock<std::mutex> submit(q->submit_m, std::try_to_lock);
    const auto work = q->comparison_work.exchange(0, std::memory_order_acq_rel);
    return submit.owns_lock() && work == SceneDraw;
}
bool ComparisonSamplerBaselineAvailable()
{
    // Descriptors copied into game-owned heaps and baked static samplers can outlive the setting.
    // Never rewrite a heap that may be in flight or certify it by waiting an arbitrary number of frames.
    if (g_untracked_sampler_edit.load() || g_biased_static.load() || g_aniso_static.load()) return false;
    if (!g_edited_heap_sampler.load(std::memory_order_relaxed)) return true;
    std::shared_lock<RegistryLock> registry(g_m);
    std::lock_guard<std::mutex> changes(g_sampler_changes);
    for (const auto& heap : g_heaps)
        if (heap->gpu_start && heap->changed_sampler_count) return false;
    return true;
}
MipLiveStats GetMipLiveStats()
{
    MipLiveStats m;
    const uint32_t want = g_var_want.load(std::memory_order_relaxed), live = g_var_live.load(std::memory_order_relaxed);
    m.enabled = g_mip_live_enabled.load(std::memory_order_relaxed);
    m.game_bias = 0.0f;
    m.live_bias = kMipLevels[var_level(live)];
    m.visible_sampler_uploads = g_visible_sampler_uploads.load(std::memory_order_acquire);
    m.visible_sampler_bias = g_visible_sampler_bias.load(std::memory_order_relaxed);
    m.want_bias = kMipLevels[var_level(want)];
    m.want_aniso = kAfLevels[var_af(want)];
    m.live_aniso = kAfLevels[var_af(live)];
    m.preparing = want != live;
    m.prepare_done = g_var_done.load(std::memory_order_relaxed);
    m.prepare_total = g_var_total.load(std::memory_order_relaxed);
    m.live_static_changed = g_var_static_changed[var_level(live) * 4 + var_af(live)].load(std::memory_order_relaxed);
    m.twin_root_signatures = g_mip_twin_rs.load(std::memory_order_relaxed);
    m.twin_pipelines = g_mip_twin_pso.load(std::memory_order_relaxed);
    m.untwinned_pipelines = g_mip_untwinned.load(std::memory_order_relaxed);
    m.fallbacks = g_mip_fallbacks.load(std::memory_order_relaxed);
    m.bound_pso_twin = g_mip_bound_pso_twin.load(std::memory_order_relaxed);
    m.bound_pso_game = g_mip_bound_pso_game.load(std::memory_order_relaxed);
    m.bound_rs_twin = g_mip_bound_rs_twin.load(std::memory_order_relaxed);
    m.bound_rs_game = g_mip_bound_rs_game.load(std::memory_order_relaxed);
    m.twin_failures = g_mip_twin_fail.load(std::memory_order_relaxed);
    m.shared_skips = g_mip_shared_skips.load(std::memory_order_relaxed);
    m.warmed_levels = g_mip_warmed.load(std::memory_order_relaxed);
    m.parallel_passes = g_mip_parallel_passes.load(std::memory_order_relaxed);
    return m;
}
void NativeMipBiases(NativeBiasStats* s)
{
    if (!s) return;
    std::lock_guard<std::mutex> lock(g_native_m);
    s->negative = g_native_neg; s->zero = g_native_zero; s->positive = g_native_pos;
    s->min = g_native_min; s->max = g_native_max;
}
std::string FormatSamplerTable(uint64_t* total)
{
    if (total) *total = g_sampler_table_total.load(std::memory_order_relaxed);
    std::vector<SamplerRow> rows;
    {
        std::lock_guard<std::mutex> lk(g_sampler_table_m);
        rows = g_sampler_table;
    }
    std::sort(rows.begin(), rows.end(), [](const SamplerRow& a, const SamplerRow& b) { return a.count > b.count; });
    static const char* kinds[] = {"heap", "heap2", "static"};
    std::string out;
    char line[320];
    snprintf(line, sizeof line, "sampler_table distinct=%zu created=%llu overflow=%llu (kind filter aniso address bias lod cmp count)\r\n", rows.size(),
             (unsigned long long)g_sampler_table_total.load(std::memory_order_relaxed),
             (unsigned long long)g_sampler_table_overflow.load(std::memory_order_relaxed));
    out += line;
    for (const SamplerRow& r : rows) {
        snprintf(line, sizeof line, "sampler_row kind=%s filter=0x%X anisotropic=%u max_aniso=%u address=%u/%u/%u bias=%.3f lod=%.2f..%.2f cmp=%u count=%llu\r\n",
                 kinds[r.kind < 3 ? r.kind : 0], r.filter, D3D12_DECODE_IS_ANISOTROPIC_FILTER(D3D12_FILTER(r.filter)) ? 1u : 0u, r.aniso,
                 r.u, r.v, r.w, r.bias, r.min_lod, r.max_lod, r.cmp, (unsigned long long)r.count);
        out += line;
    }
    return out;
}
void MipBiasCounts(uint64_t* samplers, uint64_t* static_samplers)
{
    if (samplers) *samplers = g_biased_samplers.load(std::memory_order_relaxed);
    // Static samplers: changed in the game's objects (live switching off), or in the twins
    // of the variant in use (live switching on: the game's own objects are never changed).
    const uint32_t live = g_var_live.load(std::memory_order_relaxed);
    if (static_samplers)
        *static_samplers = g_biased_static.load(std::memory_order_relaxed) +
                           (var_level(live) ? g_var_static_changed[var_level(live) * 4 + var_af(live)].load(std::memory_order_relaxed) : 0);
}
void SetSamplerAfAction(uint32_t action)
{
    const int af = af_index(action);
    {
        static na::eventlog::Edge e;
        int64_t was = 0;
        if (e.Changed(af, &was))
            na::eventlog::Emit("af", "requested action=%s was_index=%lld", na::af::ActionName(uint32_t(af)), (long long)was);
    }
    g_aniso_level.store(uint32_t(af), std::memory_order_relaxed); // sampler descriptors created from now on
    request_variant([af](uint32_t w) { return var_pack(var_level(w), af); });
}
void SetSamplerAfActionPrebuild(uint32_t action)
{
    g_pre_af.store(af_index(action), std::memory_order_relaxed);
    // Descriptor-heap samplers are created once, at load, long before the saved settings are
    // activated: give them the action from the start (as the static twins get it), or a game
    // whose materials use heap samplers never gets the filtering at all.
    g_aniso_level.store(uint32_t(af_index(action)), std::memory_order_relaxed);
}
void SetSamplerAnisotropy(uint32_t level) { SetSamplerAfAction(level ? na::af::kForce16 : na::af::kKeep); }
void SetSamplerAnisotropyPrebuild(uint32_t level) { SetSamplerAfActionPrebuild(level ? na::af::kForce16 : na::af::kKeep); }
namespace {
constexpr uint32_t kNoAfRequest = UINT32_MAX;
std::atomic<uint32_t> g_af_request{kNoAfRequest};
std::mutex g_af_request_mutex;

void af_detector_changed(uint32_t action)
{
    const int stage = g_af_follow.load(std::memory_order_acquire);
    if (stage == 1) SetSamplerAfActionPrebuild(action);
    if (stage >= 2) {
        g_af_request.store(action, std::memory_order_release);
        // Startup and tools can create and use a sampler before their first
        // Present. Try here and let Present retry anything still waiting.
        TickSamplerAf();
    }
}
void af_detector_report(const char* line)
{
    na::eventlog::Emit("af", "%s", line);
}
} // namespace
void SetSamplerAfFollow(int stage)
{
    auto& detector = na::af::Global();
    static std::once_flag connected;
    std::call_once(connected, [&detector] {
        detector.SetOnChange(&af_detector_changed);
        detector.SetOnReport(&af_detector_report);
        // A decision made before this point (samplers created at load) still reaches the log.
        if (detector.ReportCount()) {
            char line[700];
            detector.LastReport(line, sizeof line);
            na::eventlog::Emit("af", "%s (made before activation)", line);
        }
    });
    stage = stage < 0 ? 0 : (stage > 2 ? 2 : stage);
    if (g_af_follow.exchange(stage, std::memory_order_acq_rel) == 1 && stage != 1)
        g_var_missing.store(true, std::memory_order_relaxed); // loading is over: warm the other levels too
    // Re-read after applying: a decision made on another thread meanwhile must not be overwritten.
    for (uint32_t applied = ~0u;;) {
        const uint32_t action = stage ? detector.Current() : uint32_t(na::af::kKeep);
        if (action == applied) break;
        if (stage == 1) SetSamplerAfActionPrebuild(action);
        else if (stage == 2) af_detector_changed(action);
        else {
            std::lock_guard lock(g_af_request_mutex);
            g_af_request.store(kNoAfRequest, std::memory_order_release);
            SetSamplerAfAction(action); // the user's opt-out always returns the original samplers
        }
        applied = action;
    }
}
void TickSamplerAf()
{
    if (g_af_request.load(std::memory_order_acquire) == kNoAfRequest) return;
    std::lock_guard lock(g_af_request_mutex);
    if (g_af_follow.load(std::memory_order_acquire) != 2) return;
    auto wanted = g_af_request.load(std::memory_order_acquire);
    if (wanted == kNoAfRequest) return;
    using na::referee::Control;
    const uint32_t before = uint32_t(var_af(g_var_want.load(std::memory_order_relaxed)));
    // Going from Force to Auto only gives already-filtered samplers back
    // to the game. The experiment begins when we first add filtering.
    const bool trying = before == na::af::kKeep && wanted == na::af::kAuto16;
    if (trying && !na::referee_ledger::BeginChange(Control::Anisotropic, na::referee::kLaneShared, before,
            "the sampler evidence supports a different filtering action")) return;
    if (g_af_request.compare_exchange_strong(wanted, kNoAfRequest, std::memory_order_acq_rel)) {
        SetSamplerAfActionPrebuild(wanted);
        SetSamplerAfAction(wanted);
    }
    const uint32_t current = uint32_t(var_af(g_var_want.load(std::memory_order_relaxed)));
    if (trying || current != before) na::referee_ledger::JudgeShared(Control::Anisotropic, current, false, false);
}
uint32_t SamplerAfActionWanted() { return uint32_t(var_af(g_var_want.load(std::memory_order_relaxed))); }
AnisoStats GetAnisoStats()
{
    AnisoStats a;
    const uint32_t live = g_var_live.load(std::memory_order_relaxed);
    a.level = g_mip_live_enabled.load(std::memory_order_relaxed) ? kAfLevels[var_af(live)] : na::af::ActionLevel(g_aniso_level.load(std::memory_order_relaxed));
    a.action = g_mip_live_enabled.load(std::memory_order_relaxed) ? uint32_t(var_af(live)) : g_aniso_level.load(std::memory_order_relaxed);
    a.samplers = g_aniso_samplers.load(std::memory_order_relaxed);
    a.static_samplers = g_aniso_static.load(std::memory_order_relaxed) +
                        (var_af(live) ? g_var_aniso_changed[var_level(live) * 4 + var_af(live)].load(std::memory_order_relaxed) : 0);
    a.already = g_aniso_already.load(std::memory_order_relaxed);
    {std::lock_guard<std::mutex> lock(g_native_m);a.native_surface=g_native_surface;a.native_16=g_native_af16;}
    a.sampler_calls = g_sampler_calls.load(std::memory_order_relaxed);
    a.sampler2_calls = g_sampler2_calls.load(std::memory_order_relaxed);
    return a;
}
HostWorkScope::HostWorkScope() : prev_(t_host_work) { t_host_work = true; }
HostWorkScope::~HostWorkScope() { t_host_work = prev_; }
bool InHostWork() { return t_host_work; }
void SetOperationSnapshots(bool enabled) { g_operation_snapshots.store(enabled); }
namespace {
bool shader_uses(const Obj& pipeline,const na_root_param& param,const na_root_range& range,uint32_t index){
    if(!pipeline.reflection_complete)return true;
    for(const auto& used:pipeline.shader_resources){
        if(param.visibility!=D3D12_SHADER_VISIBILITY_ALL&&used.visibility!=D3D12_SHADER_VISIBILITY_ALL&&param.visibility!=used.visibility)continue;
        if(used.type==range.range_type&&used.space==range.register_space&&index>=used.first&&
            (used.count==UINT_MAX||index-used.first<used.count))return true;}
    return false;
}
}
bool NativeDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle,OperationDescriptor& out) {
    out={};DescriptorDetails details;uint64_t version=0;
    {
        std::shared_lock<RegistryLock> lock(g_m);uint32_t slot=0;
        const auto* heap=heap_for_cpu_locked(handle.ptr,&slot);if(!heap)return false;
        const SlotShared stripe(heap,slot);
        if(!heap->info[slot].details)return false;
        details=*heap->info[slot].details;version=heap->versions[slot];
    }
    OperationDescriptor next;next.view=details;next.version=version;
    if(details.resource){next.resource.Attach(AcquireResource(details.resource));if(!next.resource)return false;}
    if(details.counter){next.counter.Attach(AcquireResource(details.counter));if(!next.counter)return false;}
    out=std::move(next);return true;
}
uint32_t RefreshNativeOperation(NativeOperation& op)
{
    struct Fresh { size_t at; DescriptorDetails view; uint64_t version; bool has_view; };
    std::vector<Fresh> fresh;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        for (const auto& t : op.tables) {
            if (!t.heap) continue;
            const DescHeap* heap = nullptr;
            for (const auto& h : g_heaps) if (h->id == t.heap) { heap = h.get(); break; }
            if (!heap || uint64_t(t.slot) + t.count > heap->count || size_t(t.first) + t.count > op.descriptors.size()) continue;
            SlotShared stripe;
            for (uint32_t i = 0; i < t.count; ++i) {
                stripe.lock(heap, uint64_t(t.slot) + i);
                const uint64_t version = heap->versions[t.slot + i];
                auto& d = op.descriptors[t.first + i];
                if (version == d.version) continue;
                const auto& info = heap->info[t.slot + i];
                fresh.push_back({size_t(t.first) + i, info.details ? *info.details : DescriptorDetails{}, version, info.details != nullptr});
            }
        }
    }
    uint32_t changed = 0;
    for (auto& f : fresh) {
        auto& d = op.descriptors[f.at];
        OperationDescriptor next; next.used = d.used; next.version = f.version;
        if (f.has_view) next.view = f.view;
        if (next.view.resource) next.resource.Attach(AcquireResource(next.view.resource));
        if (next.view.counter) next.counter.Attach(AcquireResource(next.view.counter));
        d = std::move(next);
        ++changed;
    }
    return changed;
}
bool ListNativeOperationKey(ID3D12GraphicsCommandList* list,bool compute,const uint64_t* members,size_t count,NativeOperationKey& out){
    out={};OperationKey key;
    std::shared_lock<RegistryLock> lock(g_m);
    auto* ls=list?list_state_locked(list,&out.list):nullptr;
    if(!ls||!ls->recording_observed.load()||!ls->coverage_complete.load()||!ls->generation_known.load())return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if(!ls->restorable||ls->in_render_pass)return false;
    out.recording=ls->generation.load()+1;
    auto& cached=ls->operation_key[compute];bool rebase=false;
    const uint64_t revision_now=g_operation_revision.load(); // before reading: a concurrent copy then invalidates
    if(cached.valid&&cached.state_revision==ls->key_revision[compute]&&cached.registry_revision==revision_now&&
       count==cached.members.size()&&std::equal(cached.members.begin(),cached.members.end(),members)){
        key=cached.prefix;rebase=cached.rebase;
    }else{
    cached.valid=false;cached.dimension_cbvs=0;
    const auto rs=g_objs.find(canon(ls->root_sig[compute])),pipeline=g_objs.find(canon(ls->pso));
    if(rs==g_objs.end()||pipeline==g_objs.end()||rs->second.root_params.size()>64)return false;
    OperationKey::add(key.state,pipeline->second.id);OperationKey::add(key.state,compute);
    const auto root=reinterpret_cast<uintptr_t>(ls->root_sig[compute]);OperationKey::add(key.state,root);
    const auto& args=ls->args[compute];uint32_t descriptor_count=0,table_first[64]{};
    const auto member=[&](uint64_t id){return count&&std::binary_search(members,members+count,id);};
    for(uint32_t param=0;param<rs->second.root_params.size();++param){const auto& p=rs->second.root_params[param];
        if(p.param_type!=NA_ROOT_TABLE||param>=args.size()||args[param].type!=1)continue;
        if(p.first_range>rs->second.root_ranges.size()||p.count>rs->second.root_ranges.size()-p.first_range)return false;
        uint32_t span=0;bool sampler=false;
        for(uint32_t r=0;r<p.count;++r){const auto& range=rs->second.root_ranges[p.first_range+r];
            if(range.num_descriptors==UINT_MAX||range.table_offset==UINT_MAX||range.num_descriptors>4096||range.table_offset>4096-range.num_descriptors)return false;
            sampler|=range.range_type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;span=std::max(span,range.table_offset+range.num_descriptors);}
        if(sampler)continue;
        uint32_t slot=0;const auto* heap=bound_heap_for_gpu_locked(*ls,args[param].value,&slot);
        if(!heap||span>heap->count-slot||span>4096-descriptor_count)return false;
        table_first[param]=descriptor_count;
        for(uint32_t i=0;i<span;++i){bool used=!pipeline->second.reflection_complete;
            if(!used)for(uint32_t r=0;r<p.count;++r){const auto& range=rs->second.root_ranges[p.first_range+r];
                if(i>=range.table_offset&&i-range.table_offset<range.num_descriptors)used|=shader_uses(pipeline->second,p,range,range.base_register+i-range.table_offset);}
            std::shared_ptr<const DescriptorDetails> details;
            {const SlotShared stripe(heap,uint64_t(slot)+i);details=heap->info[slot+i].details;}
            if(used&&!details)return false;
            if(details){key.descriptor(*details,used);rebase|=used&&(member(details->resource)||member(details->counter));}
            else key.descriptor({},false);
        }
        descriptor_count+=span;
    }
    // Hash only named, used dimension bindings. Per-object/material CBVs and
    // native table addresses are not copied or retained by passthrough plans.
    for(const auto& field:pipeline->second.dimensions)for(uint32_t param=0;param<rs->second.root_params.size();++param){
        const auto& p=rs->second.root_params[param];uint32_t descriptor=UINT_MAX;uint64_t address=0;
        if(p.visibility!=D3D12_SHADER_VISIBILITY_ALL&&field.visibility!=D3D12_SHADER_VISIBILITY_ALL&&p.visibility!=field.visibility)continue;
        if(p.param_type==NA_ROOT_CBV&&p.shader_register==field.shader_register&&p.register_space==field.space)cached.dimension_cbvs|=uint64_t(1)<<param;
        if(param>=args.size())continue;
        if(p.param_type==NA_ROOT_CBV&&p.shader_register==field.shader_register&&p.register_space==field.space){
            if(args[param].type==2)address=args[param].value;}
        else if(p.param_type==NA_ROOT_TABLE&&args[param].type==1){
            uint32_t slot=0;const auto* heap=bound_heap_for_gpu_locked(*ls,args[param].value,&slot);if(!heap)return false;
            for(uint32_t r=0;r<p.count;++r){const auto& range=rs->second.root_ranges[p.first_range+r];
                if(range.range_type!=D3D12_DESCRIPTOR_RANGE_TYPE_CBV||range.register_space!=field.space||field.shader_register<range.base_register||field.shader_register-range.base_register>=range.num_descriptors)continue;
                const auto offset=range.table_offset+field.shader_register-range.base_register;
                std::shared_ptr<const DescriptorDetails> details;
                {const SlotShared stripe(heap,uint64_t(slot)+offset);details=heap->info[slot+offset].details;}
                if(!details)return false;address=details->cbv.BufferLocation;descriptor=table_first[param]+offset;}
        }
        uint64_t resource=0,offset=0;if(address&&resolve_va_locked(address,&resource,&offset)){key.constant(param,descriptor,resource,offset,field);rebase|=descriptor!=UINT_MAX;}
    }
    cached.prefix=key;cached.rebase=rebase;cached.state_revision=ls->key_revision[compute];cached.registry_revision=revision_now;
    cached.members.clear();if(count)cached.members.assign(members,members+count);cached.valid=true;
    }
    if(!compute){if(!ls->raster_tracking||!ls->raster_targets_known||!ls->raster_viewports_known||!ls->raster_scissors_known)return false;
        for(const auto& rt:ls->native_colors){if(!rt)return false;OperationKey::add(key.state,rt->resource);OperationKey::add(key.state,rt->rtv);}
        const DescriptorDetails empty{};const auto& depth=ls->native_depth?*ls->native_depth:empty;
        if(!ls->native_depth&&ls->raster_has_depth)return false;
        OperationKey::add(key.state,depth.resource);OperationKey::add(key.state,depth.dsv);
        for(UINT i=0;i<ls->raster_viewport_count;++i)OperationKey::add(key.state,ls->raster_viewports[i]);
        for(UINT i=0;i<ls->raster_scissor_count;++i)OperationKey::add(key.state,ls->raster_scissors[i]);}
    out.key=key.finish(rebase);return true;
}
bool ListNativeOperation(ID3D12GraphicsCommandList* list, bool compute, NativeOperation& out,const char** reason,bool read_only)
{
    out = {};
    if(reason)*reason=nullptr;
    const auto fail=[&](const char* why){if(reason)*reason=why;return false;};
    NativeOperation next; next.compute = compute;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto* ls = list ? list_state_locked(list, &next.list) : nullptr;
        if (!ls || !ls->recording_observed.load() || !ls->coverage_complete.load() || !ls->generation_known.load()) return fail("Scene recording metadata is incomplete.");
        std::lock_guard<std::mutex> bl(ls->bind_m);
        if (!ls->restorable || (ls->in_render_pass && !read_only)) return fail("Scene state cannot be restored here (including an active render pass).");
        next.recording = ls->generation.load() + 1; // same public identity as ListRecording
        auto rs = g_objs.find(canon(ls->root_sig[compute]));
        if (rs == g_objs.end() || !ls->pso || rs->second.root_params.size() > 64) return fail("Scene root signature or pipeline bindings are unavailable.");
        next.root = static_cast<ID3D12RootSignature*>(const_cast<void*>(ls->root_sig[compute]));
        next.pipeline = ls->pso;
        const auto pipeline = g_objs.find(canon(ls->pso));
        if (pipeline != g_objs.end()) next.pipeline_id = pipeline->second.id;
        next.reflection_complete=pipeline!=g_objs.end()&&pipeline->second.reflection_complete;
        next.heap_indexing=pipeline!=g_objs.end()&&(pipeline->second.shader_rejection&ShaderDirectHeap)!=0;
        const auto& args = ls->args[compute];
        for (uint32_t param = 0; param < rs->second.root_params.size(); ++param) {
            const auto& p = rs->second.root_params[param];
            if (p.param_type == NA_ROOT_UAV && pipeline != g_objs.end()) {
                bool written = !next.reflection_complete;
                for (const auto& used : pipeline->second.shader_resources)
                    written |= used.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && used.space == p.register_space && p.shader_register >= used.first &&
                               (used.count == UINT_MAX || p.shader_register - used.first < used.count);
                next.root_uavs += written ? 1u : 0u;
            }
            if (p.param_type != NA_ROOT_TABLE || param >= args.size() || args[param].type != 1) continue;
            if (p.first_range > rs->second.root_ranges.size() || p.count > rs->second.root_ranges.size() - p.first_range) return fail("Scene descriptor table layout is incomplete.");
            uint32_t span = 0; bool sampler = false;
            for (uint32_t r = 0; r < p.count; ++r) {
                const auto& range = rs->second.root_ranges[p.first_range + r];
                uint32_t count = range.num_descriptors;
                // Read-only (trace): an unbounded range is bounded by the registers
                // the reflected shader declares in it. A runtime-indexed array
                // (unbounded or zero BindCount) stays unresolvable.
                if (count == UINT_MAX && read_only && next.reflection_complete && pipeline != g_objs.end()) {
                    count = 0;
                    for (const auto& used : pipeline->second.shader_resources) {
                        if (p.visibility!=D3D12_SHADER_VISIBILITY_ALL&&used.visibility!=D3D12_SHADER_VISIBILITY_ALL&&p.visibility!=used.visibility) continue;
                        if (used.type != range.range_type || used.space != range.register_space || used.first < range.base_register) continue;
                        if (used.count == 0 || used.count == UINT_MAX) return fail("Scene samples a runtime-indexed unbounded descriptor array.");
                        if (uint64_t(used.first - range.base_register) + used.count > 4096) return fail("Scene uses an unbounded or oversized descriptor table.");
                        count = std::max(count, used.first - range.base_register + used.count);
                    }
                }
                if (count == UINT_MAX || range.table_offset == UINT_MAX ||
                    count > 4096 || range.table_offset > 4096 - count) return fail("Scene uses an unbounded or oversized descriptor table.");
                sampler |= range.range_type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                span = std::max(span, range.table_offset + count);
            }
            if (sampler) continue;
            uint32_t slot = 0; const auto* heap = heap_for_gpu_locked(args[param].value, &slot);
            if (!heap || span > heap->count - slot || span > 4096 - next.descriptors.size()) return fail("Scene resource table is outside the tracked descriptor heap.");
            next.tables.push_back({param, static_cast<uint32_t>(next.descriptors.size()), span, heap->id, slot});
            SlotShared stripe;
            for (uint32_t i = 0; i < span; ++i) {
                stripe.lock(heap, uint64_t(slot) + i);
                const auto& info = heap->info[slot + i];
                OperationDescriptor d;d.used=!next.reflection_complete;
                if(next.reflection_complete)for(uint32_t r=0;r<p.count;++r){const auto& range=rs->second.root_ranges[p.first_range+r];
                    if(i>=range.table_offset&&i-range.table_offset<range.num_descriptors)
                        d.used|=shader_uses(pipeline->second,p,range,range.base_register+i-range.table_offset);}
                if (!info.details&&d.used) return fail("A used scene descriptor lacks its typed creation data.");
                if(info.details)d.view = *info.details; d.version = heap->versions[slot + i];
                next.descriptors.push_back(std::move(d));
            }
        }
        if (!compute) {
            if (!ls->raster_tracking || (!ls->raster_targets_known && !(read_only&&ls->in_render_pass)) ||
                !ls->raster_viewports_known || !ls->raster_scissors_known) return fail("Scene targets, viewport or clipping metadata is incomplete.");
            for (const auto& c : ls->native_colors) {
                if (!c) return fail("A scene render target lacks its typed creation data.");
                OperationDescriptor d; d.view = *c; next.colors.push_back(std::move(d));
            }
            if (ls->native_depth) next.depth.view = *ls->native_depth;
            else if (ls->raster_has_depth) return fail("The scene depth view lacks its typed creation data.");
            next.viewports.assign(ls->raster_viewports, ls->raster_viewports + ls->raster_viewport_count);
            next.scissors.assign(ls->raster_scissors, ls->raster_scissors + ls->raster_scissor_count);
        }
        if(pipeline!=g_objs.end())for(const auto& field:pipeline->second.dimensions) {
            for(uint32_t param=0;param<rs->second.root_params.size()&&param<args.size();++param) {
                const auto& p=rs->second.root_params[param];uint32_t descriptor=UINT_MAX;uint64_t address=0;
                if(p.visibility!=D3D12_SHADER_VISIBILITY_ALL&&field.visibility!=D3D12_SHADER_VISIBILITY_ALL&&p.visibility!=field.visibility)continue;
                if(p.param_type==NA_ROOT_CBV&&args[param].type==2&&p.shader_register==field.shader_register&&p.register_space==field.space)address=args[param].value;
                else if(p.param_type==NA_ROOT_TABLE&&args[param].type==1) {
                    const auto table=std::find_if(next.tables.begin(),next.tables.end(),[&](const auto& t){return t.param==param;});
                    if(table==next.tables.end())continue;
                    for(uint32_t r=0;r<p.count;++r){const auto& range=rs->second.root_ranges[p.first_range+r];
                        if(range.range_type!=D3D12_DESCRIPTOR_RANGE_TYPE_CBV||range.register_space!=field.space||
                           field.shader_register<range.base_register||field.shader_register-range.base_register>=range.num_descriptors)continue;
                        descriptor=table->first+range.table_offset+field.shader_register-range.base_register;
                        if(descriptor<next.descriptors.size())address=next.descriptors[descriptor].view.cbv.BufferLocation;
                    }
                }
                uint64_t resource=0,offset=0;if(!address||!resolve_va_locked(address,&resource,&offset))continue;
                auto c=std::find_if(next.constants.begin(),next.constants.end(),[&](const auto& x){return x.param==param&&x.descriptor==descriptor;});
                if(c==next.constants.end()){NativeOperation::Constant value;value.param=param;value.descriptor=descriptor;value.resource_id=resource;value.offset=offset;
                    next.constants.push_back(std::move(value));c=std::prev(next.constants.end());}
                c->bytes=std::max(c->bytes,field.bytes);c->dimensions.push_back(field);
            }
        }
    }
    const auto acquire = [](OperationDescriptor& d) {
        if (d.view.resource) { d.resource.Attach(AcquireResource(d.view.resource)); if (!d.resource) return false; }
        if (d.view.counter) { d.counter.Attach(AcquireResource(d.view.counter)); if (!d.counter) return false; }
        return true;
    };
    for (auto& d : next.descriptors) if (d.used&&!acquire(d)) return fail("A scene descriptor's resource has retired.");
    for (auto& d : next.colors) if (!acquire(d)) return fail("A scene colour target has retired.");
    if (next.depth.view.resource && !acquire(next.depth)) return fail("The scene depth target has retired.");
    for(auto& c:next.constants){c.resource.Attach(AcquireResource(c.resource_id));if(!c.resource)return fail("A scene dimension buffer has retired.");}
    out = std::move(next); return true;
}
// Read-only: 2D textures whose recorded creation has one of `formats` and exactly w x h
//. One bucket of the
// (w, h) index under the shared lock, so it is cheap enough for every DLAA evaluation.
uint32_t FindTextures(const uint32_t* formats, uint32_t format_count, uint32_t w, uint32_t h, na_object_id* out, uint32_t max)
{
    if (!formats || !format_count || !out || !max) return 0;
    std::shared_lock<RegistryLock> lock(g_m);
    const auto b = g_tex2d_by_dims.find(tex2d_key(w, h));
    if (b == g_tex2d_by_dims.end()) return 0;
    uint32_t n = 0;
    for (const na_object_id id : b->second) {
        uint32_t rw = 0, rh = 0, rf = 0;
        if (!resource_dims_locked(id, &rw, &rh, &rf) || rw != w || rh != h) continue;
        bool match = false;
        for (uint32_t i = 0; i < format_count && !match; ++i) match = formats[i] == rf;
        if (!match) continue;
        out[n++] = id;
        if (n == max) break;
    }
    return n;
}
ID3D12Resource* AcquireResource(na_object_id id)
{
    std::shared_lock<RegistryLock> lock(g_m);
    auto key = g_res_keys.find(id);
    if (key == g_res_keys.end()) return nullptr;
    ID3D12Resource* r = nullptr;
    static_cast<IUnknown*>(const_cast<void*>(key->second))->QueryInterface(IID_PPV_ARGS(&r));
    return r;
}
namespace {
// Depth and colour are one role: published and read together (two separate atomics let a
// reader see a new depth with the old colour, the team 20cddb8).
// Readers are per draw on every recording thread, so they never take a lock: a sequence
// counter (odd while a writer is mid-update) lets them retry instead (seqlock). Writers stay
// serialised by g_live_m.
std::mutex g_live_m;
std::atomic<uint64_t> g_live_depth{0}, g_live_color{0}, g_live_seq{0};
uint64_t g_live_version = 0;
uint64_t g_screen_depth = 0, g_screen_color = 0;
std::atomic<bool> g_live_requires_screen{false};

void PublishLiveSelectionLocked(uint64_t depth, uint64_t color, bool requires_screen)
{
    const uint64_t d0 = g_live_depth.load(std::memory_order_relaxed), c0 = g_live_color.load(std::memory_order_relaxed);
    if (depth == d0 && color == c0 && requires_screen == g_live_requires_screen.load(std::memory_order_relaxed)) return;
    if (color != c0) g_hot_ready.store(false, std::memory_order_release); // bits were built for the old colour
    ++g_live_version;
    g_live_seq.fetch_add(1, std::memory_order_acq_rel); // odd: update in progress
    g_live_depth.store(depth, std::memory_order_relaxed);
    g_live_color.store(color, std::memory_order_relaxed);
    g_live_requires_screen.store(requires_screen, std::memory_order_relaxed);
    g_live_seq.fetch_add(1, std::memory_order_release); // even: consistent
    // Again after the publish: RefreshReadFilter stores ready=true and then re-reads the selection,
    // so a change is either seen by that re-read or its own false here lands after the true.
    if (color != c0) g_hot_ready.store(false, std::memory_order_release);
}
} // namespace

void SetLiveSelection(uint64_t depth, uint64_t color, bool requires_screen)
{
    std::lock_guard<std::mutex> lock(g_live_m);
    if (requires_screen && depth && color) {
        if (g_screen_depth == depth && g_screen_color == color) return;
        g_screen_depth = depth;
        g_screen_color = color;
        PublishLiveSelectionLocked(0, 0, true);
    } else {
        g_screen_depth = g_screen_color = 0;
        PublishLiveSelectionLocked(depth, color, false);
    }
}

void GetScreenSelection(uint64_t* depth, uint64_t* color, bool* requires_screen)
{
    std::lock_guard<std::mutex> lock(g_live_m);
    const bool probing = g_screen_depth && g_screen_color;
    *depth = probing ? g_screen_depth : g_live_depth.load(std::memory_order_relaxed);
    *color = probing ? g_screen_color : g_live_color.load(std::memory_order_relaxed);
    if (requires_screen) *requires_screen = probing;
}

bool SetScreenSelectionProven(uint64_t depth, uint64_t color, bool proven)
{
    std::lock_guard<std::mutex> lock(g_live_m);
    if (!depth || !color || g_screen_depth != depth || g_screen_color != color) return false;
    PublishLiveSelectionLocked(proven ? depth : 0, proven ? color : 0, true);
    return true;
}

bool ScreenSelectionProven(uint64_t depth, uint64_t color)
{
    std::lock_guard<std::mutex> lock(g_live_m);
    return depth && color && g_screen_depth == depth && g_screen_color == color &&
           g_live_depth.load(std::memory_order_relaxed) == depth && g_live_color.load(std::memory_order_relaxed) == color;
}

void GetLiveSelection(uint64_t* depth, uint64_t* color, bool* requires_screen)
{
    for (;;) {
        const uint64_t s0 = g_live_seq.load(std::memory_order_acquire);
        if (s0 & 1) continue;
        const uint64_t d = g_live_depth.load(std::memory_order_acquire), c = g_live_color.load(std::memory_order_acquire);
        const bool screen = requires_screen && g_live_requires_screen.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_live_seq.load(std::memory_order_relaxed) == s0) {
            *depth = d;
            *color = c;
            if (requires_screen) *requires_screen = screen;
            return;
        }
    }
}
ResolvedRaster FinishSceneRaster(ID3D12CommandList* list, uint64_t color, uint32_t color_sub,
                                 uint64_t depth, uint32_t depth_sub, uint64_t destination)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls || !color || !depth) return {};
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (!ls->vpj_scene || ls->vpj_depth != depth) return {};
    auto& raster = ls->vpj_resolved;
    raster = {ls->vpj_scene, color, depth, 0, color_sub, depth_sub, 0};
    if (destination && destination != color && ls->cur_nrt == 1 && ls->cur_rt == destination &&
        ls->cur_rt_sub != NA_UNKNOWN_U32) {
        raster.destination = destination;
        raster.destination_sub = ls->cur_rt_sub;
    }
    return raster;
}
void SubmitResolvedRaster(const ResolvedRaster& raster)
{
    if (!raster.sample || !raster.destination) return;
    std::unique_lock<RegistryLock> lock(g_m);
    if (g_vpj.load(std::memory_order_acquire) == raster.sample) { g_vpj_submitted = raster; g_vpj_submitted_rev.fetch_add(1, std::memory_order_release); }
}
void SetSceneOverlayJitter(bool on, const char* why)
{
    if (g_vpj_overlays.exchange(on, std::memory_order_relaxed) != on)
        na::eventlog::Emit("jitter_variant", "api=dx12 variant=%s why=\"%s\"", on ? "jitter/scene-overlays" : "jitter/depth-tested-only", why ? why : "");
}
bool SceneOverlayJitter() { return g_vpj_overlays.load(std::memory_order_relaxed); }
uint64_t UnjitteredSceneMeshes() { return g_vpj_left_total.load(std::memory_order_relaxed); }
void SetScreenPassStill(bool on) { g_vpj_screen_pass_rule.store(on, std::memory_order_relaxed); }
uint64_t ScreenPassesLeftStill() { return g_vpj_screen_pass_still.load(std::memory_order_relaxed); }
void LeftByClass(uint64_t (&out)[na::referee::kLeftClasses])
{
    using L = na::referee::LeftClass;
    uint64_t now[na::referee::kLeftClasses] = {};
    now[unsigned(L::OtherTarget)] = g_vpj_left_other_target.load(std::memory_order_relaxed);
    now[unsigned(L::OwnViewport)] = g_vpj_left_own_viewport.load(std::memory_order_relaxed);
    now[unsigned(L::RuleOff)] = g_vpj_left_rule_off.load(std::memory_order_relaxed);
    now[unsigned(L::StationarySource)] = g_vpj_left_stationary.load(std::memory_order_relaxed);
    now[unsigned(L::DepthReaderRealDepth)] = now[unsigned(L::DepthReaderOnSample)] = g_side_left.load(std::memory_order_relaxed);
    for (unsigned c = 0; c < na::referee::kLeftClasses; ++c) {
        out[c] = now[c] >= g_cov_last_left[c] ? now[c] - g_cov_last_left[c] : 0;
        g_cov_last_left[c] = now[c];
    }
}
void SetCoverage(uint32_t mask, int trial, uint64_t decisions, int last_class, bool last_kept)
{
    g_cov_mask.store(mask, std::memory_order_release);
    g_cov_trial.store(trial, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_cov_m);
    if (decisions == g_cov_decisions) return;
    g_cov_decisions = decisions;
    if (!last_kept && last_class >= 0) g_cov_still_sigs.insert(g_cov_trial_sigs.begin(), g_cov_trial_sigs.end());
    na::eventlog::Emit("dx12_coverage", "decision=%llu class=%s %s signatures=%zu still_signatures=%zu moved_draws=%llu left_by_signature=%llu",
                       static_cast<unsigned long long>(decisions), na::referee::LeftClassName(unsigned(last_class)),
                       last_kept ? "kept" : "put_back", g_cov_trial_sigs.size(), g_cov_still_sigs.size(),
                       static_cast<unsigned long long>(g_cov_moved.load()), static_cast<unsigned long long>(g_cov_kept_still.load()));
    g_cov_trial_sigs.clear();
}
uint64_t CoverageMovedDraws() { return g_cov_moved.load(std::memory_order_relaxed); }
void SetStillMeshJitter(bool asked)
{
    if (g_vpj_still_meshes.exchange(asked, std::memory_order_relaxed) != asked && asked)
        g_vpj_still_asks.fetch_add(1, std::memory_order_relaxed);
}
void SetSceneCoarseShading(uint32_t rate)
{
    if (rate) g_coarse_ever.store(true, std::memory_order_relaxed);
    g_coarse.store(rate, std::memory_order_relaxed);
}
CoarseShadingStats GetCoarseShadingStats()
{
    CoarseShadingStats s;
    s.rate = g_coarse.load(std::memory_order_relaxed);
    s.draws = g_coarse_draws.load(std::memory_order_relaxed);
    s.sets = g_coarse_sets.load(std::memory_order_relaxed);
    s.restores = g_coarse_restores.load(std::memory_order_relaxed);
    s.unavailable = g_coarse_unavailable.load(std::memory_order_relaxed);
    s.on_surface = g_ps_on_surface.load(std::memory_order_relaxed);
    s.on_surface_same = g_ps_on_surface_same.load(std::memory_order_relaxed);
    s.on_surface_refused = g_ps_on_surface_refused.load(std::memory_order_relaxed);
    s.on_surface_new_style = g_ps_on_surface_new_style.load(std::memory_order_relaxed);
    s.on_surface_partly = g_ps_on_surface_partly.load(std::memory_order_relaxed);
    return s;
}
void SetSceneViewportJitter(uint64_t frame, float x, float y, float border)
{
    if (frame) g_vpj_border.store(border > 0.f ? border : .5f, std::memory_order_relaxed);
    if (!frame) {
        if (g_vpj.exchange(0, std::memory_order_acq_rel)) {
            std::unique_lock<RegistryLock> lock(g_m);
            g_vpj_submitted = {};
            g_vpj_submitted_rev.fetch_add(1, std::memory_order_release);
        }
        return;
    }
    const auto q = [](float f) { return static_cast<uint16_t>(static_cast<int16_t>(std::clamp(std::lround(double(f) * double(kVpjUnits)), -32767L, 32767L))); };
    uint32_t f32 = static_cast<uint32_t>(frame);
    if (!f32) f32 = 1;
    g_vpj_ever.store(true, std::memory_order_relaxed);
    g_vpj.store(uint64_t(f32) << 32 | uint64_t(q(x)) << 16 | q(y), std::memory_order_release);
}
void SetDepthWriteEvidence(bool on) { g_de_on.store(on, std::memory_order_relaxed); }
DepthWriteEvidence ListDepthWriteEvidence(ID3D12CommandList* list, uint64_t depth)
{
    DepthWriteEvidence e;
    if (!list || !depth) return e;
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* ls = list_state_locked(list, &id);
    if (!ls) return e;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    const DepthWrites& d = ls->de;
    if (d.depth != depth) return e; // nothing recorded about this depth
    e.depth = d.depth;
    e.less = d.less; e.greater = d.greater; e.equal = d.equal; e.other = d.other;
    e.clears = d.clears; e.clear_mixed = d.clear_mixed;
    std::memcpy(&e.clear, &d.clear_bits, sizeof d.clear_bits);
    return e;
}
void SetDrawReplayBudget(uint64_t expanded_vertices)
{
    g_rp_budget.store(expanded_vertices, std::memory_order_relaxed);
}
void SetDrawReplayMovers(bool on)
{
    if (g_rp_movers_on.exchange(on, std::memory_order_relaxed) == on || on) return;
    std::lock_guard<std::mutex> lock(g_replay_slots_m); // turned off: what was learned goes with it
    g_rp_table.Clear();
    g_rp_movers.store(0, std::memory_order_relaxed);
    g_rp_suspects.store(0, std::memory_order_relaxed);
}
void ReplayLearn(const ReplayObservation* seen, size_t count)
{
    if (!seen || !count || !g_rp_movers_on.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_replay_slots_m);
    ++g_rp_learn_clock;
    for (size_t i = 0; i < count; ++i) g_rp_table.Report(seen[i].sig, seen[i].vb, seen[i].visible, seen[i].apart, g_rp_learn_clock);
    g_rp_reports.fetch_add(count, std::memory_order_relaxed);
    g_rp_movers.store(g_rp_table.Movers(), std::memory_order_relaxed);
    g_rp_suspects.store(g_rp_table.Suspects(), std::memory_order_relaxed);
    g_rp_promoted.store(g_rp_table.Promoted(), std::memory_order_relaxed);
    g_rp_let_go.store(g_rp_table.LetGo(), std::memory_order_relaxed);
}
void SetDrawReplay(uint64_t frame, ReplayRetain retain)
{
    // Starting again: what the last time left uncounted is not this one's.
    if (retain && !g_rp_frame.load(std::memory_order_relaxed)) g_rp_left_vertices.store(0, std::memory_order_relaxed);
    g_rp_retain.store(retain, std::memory_order_release);
    g_rp_frame.store(retain ? frame : 0, std::memory_order_release);
}
bool ReplayTakeFrame(GL* list, ID3D12CommandQueue* queue, ReplayFrame* f, float border, bool ours, const float* held)
{
    *f = ReplayFrame{};
    if (!list || !queue || !g_rp_bufs_ok.load(std::memory_order_acquire)) return false;
    const uint64_t recording = ours ? 0 : ListRecording(list); // nothing in the frame was recorded in our own list
    const uint64_t list_id = ours ? 0 : IdOf(list);
    const auto retain = g_rp_retain.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(g_replay_slots_m);
    const uint64_t frame = g_rp_frame.load(std::memory_order_acquire);
    if (frame < 2 || !(recording || ours) || !retain) return false;
    RpSlot* cur_slot = rp_find(frame);
    if (!cur_slot || cur_slot->segs.empty()) { rp_count(kRpTakeUnclaimed); return false; }
    auto& cur = *cur_slot;
    if (cur.sealed) { rp_count(kRpTakeSealed); return false; }
    // Positions this list may read now: its own (recorded earlier in this same
    // list) and those of other lists already submitted to this queue (same-queue
    // order). A list still unsubmitted could execute after us: left out.
    // A list not yet submitted is used too when its segment is stamped at its
    // Close: the replay shader then checks the stamp on the GPU (see kRpMaxSegs).
    // Every other list's draws are checked too (a stale re-execution of an
    // older writer rewrites its own token, which then no longer matches).
    bool own = false, other = false;
    for (auto& x : cur.segs) {
        const bool mine = x.list_id == list_id && x.recording == recording;
        const bool ready = mine || (x.writer && x.writer->Ready(queue));
        if (!ready && !(x.writer && x.stampable)) { rp_count(kRpPendingSegs); continue; }
        if (!ready) rp_count(kRpPendingStamped);
        own |= mine; other |= !mine;
        const size_t at = f->cur_draws.size();
        f->cur_draws.insert(f->cur_draws.end(), x.draws.begin(), x.draws.end());
        if (!mine && (!ready || x.stamped)) for (size_t i = at; i < f->cur_draws.size(); ++i) {
            f->cur_draws[i].check = x.stamp_index + 1;
            f->cur_draws[i].token = x.token;
        }
    }
    if (f->cur_draws.empty()) { rp_count(kRpTakeOtherList); return false; }
    auto reader = retain(list);
    if (!reader) return false;
    cur.sealed = true;
    cur.border = border;
    for (int k = 0; k < 2; ++k) f->cur_held[k] = cur.held[k] = held ? held[k] : 0.f;
    cur.reader = reader;
    rp_count(kRpTaken);
    f->cur = cur.buf.Get();
    f->cur_in_list = own;
    f->stamps = g_rp_stamps.Get();
    f->data_offset = kRpCounterBytes;
    RpSlot* prev_slot = rp_find(frame - 1);
    if (prev_slot && prev_slot->sealed && !prev_slot->segs.empty()) {
        auto& prev = *prev_slot;
        bool ready = true;
        for (const auto& x : prev.segs) ready &= x.writer && x.writer->Ready(queue);
        if (ready) {
            prev.reader = reader;
            f->prev = prev.buf.Get();
            f->prev_border = prev.border;
            std::copy_n(prev.held, 2, f->prev_held);
            for (auto& x : prev.segs) {
                const size_t at = f->prev_draws.size();
                f->prev_draws.insert(f->prev_draws.end(), x.draws.begin(), x.draws.end());
                x.draws.clear();
                if (x.stamped) for (size_t i = at; i < f->prev_draws.size(); ++i) {
                    f->prev_draws[i].check = x.stamp_index + 1;
                    f->prev_draws[i].token = x.token;
                }
            }
        }
    }
    (void)other;
    return true;
}

bool ReleaseDrawReplayBuffers()
{
    if (!g_rp_bufs_ok.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lk(g_replay_slots_m);
    for (uint32_t i = 0; i < g_rp_slots; ++i) {
        const RpSlot& s = rp_slot(i);
        if (!s.Free() || s.Unretired()) return false; // a frame in flight still writes or reads it: later
    }
    g_rp_bufs_ok.store(false, std::memory_order_release);
    for (uint32_t i = 0; i < kRpMaxSlots; ++i) {
        RpSlot& s = rp_slot(i);
        s.buf.Reset(); s.reader.reset(); s.segs.clear(); s.frame = 0; s.verts = 0; s.counters = 0; s.sealed = false;
    }
    g_rp_slots = 0;
    g_rp_zeros.Reset();
    g_rp_stamps.Reset();
    g_rp_tried.store(false, std::memory_order_release); // made again the next time replay is on
    rp_note_vram("draw replay has been off for a few seconds: its buffers are released");
    return true;
}

void GetDrawReplayStats(DrawReplayStats* out)
{
    const auto v = [](uint32_t k) { return g_rp_stat[k].load(std::memory_order_relaxed); };
    out->replayed = v(kRpReplayed); out->vertices = v(kRpVerts); out->twin_queued = v(kRpNoTwin); out->twin_building = v(kRpBuilding);
    out->twin_failed = v(kRpFailedTwin); out->overflow = v(kRpOverflow); out->topology = v(kRpTopology); out->stages = v(kRpStages);
    out->untwinned = v(kRpUntwinned); out->no_recipe = v(kRpNoRecipe); out->not_ready = v(kRpNotReady); out->built = v(kRpBuilt);
    out->build_failed = v(kRpBuildFailed); out->noted = v(kRpNoted); out->hash_mismatch = v(kRpHashMismatch);
    out->other_list = v(kRpOtherList); out->take_unclaimed = v(kRpTakeUnclaimed); out->take_other_list = v(kRpTakeOtherList);
    out->take_sealed = v(kRpTakeSealed); out->taken = v(kRpTaken);
    out->segments = v(kRpSegments); out->pending_segments = v(kRpPendingSegs);
    out->pending_stamped = v(kRpPendingStamped); out->stamps = v(kRpStamps); out->reuse_unretired = v(kRpReuseUnretired); out->slots = v(kRpSlotsMade);
    out->copies = v(kRpCopies); out->not_sampled = v(kRpNotSampled); out->draw_too_large = v(kRpDrawTooLarge); out->frame_full = v(kRpFrameFull);
    out->budget = g_rp_budget.load(std::memory_order_relaxed); out->budget_threshold = g_rp_threshold_seen.load(std::memory_order_relaxed);
    out->movers_on = g_rp_movers_on.load(std::memory_order_relaxed);
    out->movers = g_rp_movers.load(std::memory_order_relaxed); out->suspects = g_rp_suspects.load(std::memory_order_relaxed);
    out->promoted = g_rp_promoted.load(std::memory_order_relaxed); out->let_go = g_rp_let_go.load(std::memory_order_relaxed);
    out->mover_draws = v(kRpMoverDraws); out->mover_verts = v(kRpMoverVerts); out->movers_left_out = v(kRpMoverLeftOut);
    out->probe_verts = v(kRpProbeVerts); out->reports = g_rp_reports.load(std::memory_order_relaxed);
    static const char* const names[kGateCount] = {"not_direct", "no_retain", "no_depth", "no_list", "other_depth", "render_pass", "no_pso", "bundle", "predicated", "stream_out",
        "recording", "no_pipeline", "no_depth_write", "msaa", "viewport", "root_mismatch", "root_unknown", "direct_heap", "vs_uav", "no_vb", "admitted_depth_tested",
        "viewport_none", "viewport_offset", "viewport_depth_range", "viewport_size", "topology_strip", "topology_patches"};
    int used = 0;
    out->gates[0] = 0;
    for (uint32_t k = 0; k < kGateCount; ++k) {
        const uint64_t n = g_rp_gate[k].load(std::memory_order_relaxed);
        if (!n || used >= int(sizeof out->gates) - 1) continue;
        const int w = std::snprintf(out->gates + used, sizeof out->gates - used, "%s%s=%llu", used ? " " : "", names[k], (unsigned long long)n);
        if (w > 0) used = (std::min)(int(sizeof out->gates) - 1, used + w);
    }
}
bool DecodeSceneViewportJitter(uint64_t packed, uint32_t* frame, float* x, float* y)
{
    if (!packed) return false;
    if (frame) *frame = static_cast<uint32_t>(packed >> 32);
    if (x) *x = vpj_axis(packed, 16);
    if (y) *y = vpj_axis(packed, 0);
    return true;
}
bool SceneRasterFor(ID3D12CommandList* list, uint64_t depth, SceneRaster& out)
{
    out = {};
    if (!depth) return false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        auto* ls = list ? list_state_locked(list, &id) : nullptr;
        if (ls) {
            std::lock_guard<std::mutex> bl(ls->bind_m);
            if (ls->vpj_scene && ls->vpj_depth == depth) {
                out = {ls->vpj_scene, ls->vpj_scene_border, true};
                return true;
            }
        }
    }
    // Another recording drew the scene. Its pin counts only for this depth and for the sample the
    // frame being recorded now carries (a pin left from an earlier frame says nothing about this one).
    const uint64_t current = g_vpj.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> pin(g_vpj_pinned_m);
    const auto& viewport = g_vpj_pinned.viewport;
    if (!current || viewport.packed != current || g_vpj_pinned.depth != depth) return false;
    out = {viewport.packed, viewport.border, false};
    return true;
}
SceneViewportSample ListSceneViewportJitter(ID3D12CommandList* list, uint64_t scene_depth)
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    auto* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls) return {};
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (scene_depth && scene_depth != ls->vpj_depth) return {};
    return {ls->vpj_scene, ls->vpj_scene_border, ls->vpj_scene_mixed, false, ls->vpj_scene_draws};
}
void SetHookProfiling(bool enabled){g_cost_enabled.store(enabled,std::memory_order_relaxed);}
void FormatHookCost(char* out, size_t n)
{
    if (!out || !n) return;
    out[0] = 0;
    if(!g_cost_enabled.load(std::memory_order_relaxed)){std::snprintf(out,n,"hook_cost disabled");return;}
    cost_flush(); // this thread's share
    static uint64_t prev_ticks[kCostSlots]{}, prev_calls[kCostSlots]{}, prev_timed[kCostSlots]{}, prev_at = 0;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const uint64_t now = cost_now();
    const double secs = prev_at ? double(now - prev_at) / double(f.QuadPart) : 0.0;
    struct Row { uint32_t slot; double ms_per_s, calls_per_s, us_per_call; };
    Row rows[kCostSlots]; uint32_t nr = 0; double list_total = 0;
    for (uint32_t i = 0; i < kCostSlots; ++i) {
        const uint64_t t = g_cost_ticks[i].load(std::memory_order_relaxed), c = g_cost_calls[i].load(std::memory_order_relaxed),
                       tc = g_cost_timed[i].load(std::memory_order_relaxed);
        const uint64_t dt = t - prev_ticks[i], dc = c - prev_calls[i], dtc = tc - prev_timed[i];
        prev_ticks[i] = t; prev_calls[i] = c; prev_timed[i] = tc;
        if (!dc || !dtc || secs <= 0) continue;
        // Sampled slots: the timed calls' sum scaled to every call (exact for the others, dtc == dc).
        const double ms = double(dt) * 1000.0 / double(f.QuadPart) * (double(dc) / double(dtc));
        rows[nr++] = {i, ms / secs, double(dc) / secs, ms * 1000.0 / double(dc)};
        if (i < kCostPseudo) list_total += ms / secs;
    }
    prev_at = now;
    std::sort(rows, rows + nr, [](const Row& a, const Row& b) { return a.ms_per_s > b.ms_per_s; });
    int w = std::snprintf(out, n, "hook_cost window_s=%.1f list_ms_per_s=%.1f", secs, list_total);
    static const char* const kPseudo[] = {"vpj", "shader_use", "lane_before", "lane_after", "driver", "run", "root_table",
                                           "sampled", "emit", "note_draw", "canon_miss", "desc_copy", "desc_copy_wait",
                                           "desc_write", "desc_write_wait", "pso_driver", "pso_reflect", "use_lookup", "use_walk", "use_callback",
                                           "scene_read_cb"};
    static_assert(sizeof(kPseudo) / sizeof(kPseudo[0]) == kCostLast - kCostPseudo + 1, "one name per pseudo slot");
    for (uint32_t i = 0; i < nr && i < 24 && w > 0 && size_t(w) < n; ++i) {
        const uint32_t sl = rows[i].slot;
        const char* tag = sl == kCostExec ? "exec" : sl == kCostPso ? "pso" :
                          (sl >= kCostPseudo && sl <= kCostLast) ? kPseudo[sl - kCostPseudo] : nullptr;
        if (tag) w += std::snprintf(out + w, n - w, " %s{ms_per_s=%.1f calls_per_s=%.0f us=%.2f}", tag, rows[i].ms_per_s, rows[i].calls_per_s, rows[i].us_per_call);
        else w += std::snprintf(out + w, n - w, " s%u{ms_per_s=%.1f calls_per_s=%.0f us=%.2f}", rows[i].slot, rows[i].ms_per_s, rows[i].calls_per_s, rows[i].us_per_call);
    }
}
ViewportJitterStats GetViewportJitterStats()
{
    return {g_vpj_draws.load(std::memory_order_relaxed), g_vpj_sets.load(std::memory_order_relaxed),
            g_vpj_restores.load(std::memory_order_relaxed), g_vpj_unknown.load(std::memory_order_relaxed),
            g_vpj_local_layers.load(std::memory_order_relaxed), g_vpj_submitted_layers.load(std::memory_order_relaxed),
            g_vpj_shader_depth.load(std::memory_order_relaxed),
            {g_vpj_shader_depth_refused[1].load(std::memory_order_relaxed), g_vpj_shader_depth_refused[2].load(std::memory_order_relaxed),
             g_vpj_shader_depth_refused[3].load(std::memory_order_relaxed), g_vpj_shader_depth_refused[4].load(std::memory_order_relaxed),
             g_vpj_shader_depth_refused[5].load(std::memory_order_relaxed)},
            g_vpj_still_moved.load(std::memory_order_relaxed), g_vpj_still_asks.load(std::memory_order_relaxed),
            g_vpj_still_meshes.load(std::memory_order_relaxed),
            g_vpj_overlays.load(std::memory_order_relaxed), g_vpj_overlay_moved.load(std::memory_order_relaxed),
            {g_vpj_left_other_target.load(std::memory_order_relaxed), g_vpj_left_own_viewport.load(std::memory_order_relaxed),
             g_vpj_left_rule_off.load(std::memory_order_relaxed), g_vpj_left_after_handover.load(std::memory_order_relaxed),
             g_vpj_left_stationary.load(std::memory_order_relaxed)}};
}
uint64_t LiveSelectionVersion()
{
    std::lock_guard<std::mutex> lock(g_live_m);
    return g_live_version;
}

void SetSampleAcquireProbeForTests(void (*probe)()) { g_acquire_probe = probe; }
void SetDeferredApplyProbeForTests(void (*probe)()) { g_deferred_apply_probe.store(probe, std::memory_order_release); }
void SetSampleWorkerPausedForTests(bool paused) { g_worker_paused.store(paused, std::memory_order_release); }
void SetSampleWorkerStartFailsForTests(bool fail) { g_fail_worker_start.store(fail); }
void SetSampleSignalFailsForTests(bool fail) { g_fail_sample_signal.store(fail); }

void SetUnmapBoundaryProbeForTests(void (*probe)(void* user), void* user)
{
    g_unmap_probe_user.store(user);
    g_unmap_probe.store(probe, std::memory_order_release);
}

void SetSnapshotCopyProbeForTests(void (*probe)(void* user), void* user)
{
    g_copy_probe_user.store(user);
    g_copy_probe.store(probe, std::memory_order_release);
}

bool ResolveGpuVa(uint64_t va, na_object_id* resource, uint64_t* offset)
{
    if (!resource || !offset) return false;
    std::shared_lock<RegistryLock> lock(g_m);
    return resolve_va_locked(va, resource, offset);
}

void SetExecuteForwarder(void(STDMETHODCALLTYPE* fwd)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*))
{
    g_exec_forward.store(fwd, std::memory_order_release);
}
bool HostExecuteAvailable(){return g_exec_forward.load(std::memory_order_acquire)||o_ExecuteCommandLists;}
bool ExecuteHostCommands(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists){
    auto forward=g_exec_forward.load(std::memory_order_acquire);if(!forward)forward=o_ExecuteCommandLists;
    if(!queue||!forward||!count||!lists)return false;const HostWorkScope host;forward(queue,count,lists);return true;
}

void SetProcessExiting() { g_process_exiting.store(true, std::memory_order_release); na::pipelines::ProcessExiting(); }

ProducerStats GetProducerStats()
{
    flush_deferred_writes(); // queued view writes count once applied
    ProducerStats s{};
    s.objects_live = g_c.live.load();
    s.objects_created = g_c.created.load();
    s.objects_retired = g_c.retired.load();
    s.descriptor_writes = g_c.writes.load();
    s.descriptor_copies = g_c.copies.load();
    s.unresolved_handles = g_c.unresolved.load();
    s.sentinel_failures = g_c.sentinel_fail.load();
    s.executes = g_c.executes.load();
    s.ambiguous_executes = g_c.ambiguous.load();
    s.hooks_installed = g_c.hooks.load();
    s.hooks_missing = g_c.missing.load();
    s.shared_target_slots = g_shared_report;
    {
        std::lock_guard<std::mutex> lock(g_samples_m);
        s.samples_live = g_samples.size();
    }
    s.sample_workers_started = g_workers_started.load();
    s.sample_missing_recording = g_c.sample_missing_recording.load();
    s.sample_partial_coverage = g_c.sample_partial_coverage.load();
    s.sample_partial_states = g_c.sample_partial_states.load();
    s.sample_no_transition = g_c.sample_no_transition.load();
    s.nested_unlocked = g_c.nested_unlocked.load();
    s.serialized_submissions = g_c.serialized.load();
    s.snapshots_reread = g_c.snap_reread.load();
    s.preexisting_resources = g_c.preexisting_resources.load();
    s.preexisting_heaps = g_c.preexisting_heaps.load();
    s.sample_known_state = g_c.sample_known_state.load();
    s.known_state_clears = g_c.known_clears.load();
    s.known_store_disabled = g_known_disabled.load() ? 1u : 0u;
    s.unhooked_queues = g_unhooked_queues.load();
    {
        std::lock_guard<std::mutex> lock(g_known_m);
        s.known_unknown_inflight = g_unknown_inflight;
        s.known_entries = g_known.size();
    }
    return s;
}

} // namespace na::observe

// ------------------------------------------------- C9b public C interface
extern "C" int __cdecl na_observe_sample_request(const na_sample_request* r, uint64_t* out_token)
{
    using namespace na::observe;
    if (!r || !out_token || r->size_bytes < sizeof(na_sample_request)) return NA_E_ARG;
    *out_token = 0;
    na_session_id session = 0;
    na_epoch epoch = 0;
    na::observe_internal::CurrentScope(&session, &epoch);
    if (!session) return NA_E_STATE; // leases are scoped to a running session
    bool buffer = false;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        auto key = g_res_keys.find(r->resource);
        if (key == g_res_keys.end()) return NA_E_ARG; // not an observed resource
        // The creation record (no object dereference) says whether it is a buffer.
        auto obj = g_objs.find(key->second);
        if (obj != g_objs.end() && obj->second.created.size() >= sizeof(na_ev_resource_created)) {
            na_ev_resource_created e{};
            std::memcpy(&e, obj->second.created.data(), sizeof(e));
            buffer = e.dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        }
    }
    // C10 buffer range: x | y << 32 = byte offset, width = bytes (1..65536, the
    // largest constant buffer view), height 0 or 1, subresource 0.
    if (buffer && (!r->width || r->width > 65536 || r->height > 1 || r->subresource)) return NA_E_ARG;
    std::lock_guard<std::mutex> lock(g_samples_m);
    // G3-07: a released, quarantined (SUBMIT_FAILED) entry is kept until the
    // device is removed but no longer holds one of the consumer's leases.
    size_t active = 0;
    for (const auto& e : g_samples)
        active += (e->released && e->status == NA_SAMPLE_FAILED && e->reason == NA_SAMPLE_E_SUBMIT_FAILED) ? 0u : 1u;
    if (active >= kMaxSamples || g_samples.size() >= kMaxSampleEntries) return NA_E_STATE; // released-in-flight entries count too
    auto s = std::make_unique<Sample>();
    s->token = g_next_token.fetch_add(1);
    s->req = *r;
    s->req.size_bytes = sizeof(na_sample_request);
    s->armed_at = now_ms();
    s->session = session;
    s->epoch = epoch;
    s->buffer = buffer;
    s->offset = static_cast<uint64_t>(r->x) | (static_cast<uint64_t>(r->y) << 32);
    *out_token = s->token;
    if (!ensure_worker_locked()) { // no maintenance possible: refuse rather than arm an unserviced lease
        *out_token = 0;
        return NA_E_STATE;
    }
    g_samples.push_back(std::move(s));
    recount_armed_locked();
    g_samples_cv.notify_one(); // C9B-REVIEW-3 #1: an idle worker waits for exactly this
    return NA_OK;
}

extern "C" int __cdecl na_observe_sample_poll(uint64_t token, na_sample_info* info)
{
    using namespace na::observe;
    if (!info || info->size_bytes < 16) return NA_E_ARG;
    std::lock_guard<std::mutex> lock(g_samples_m);
    for (auto& sp : g_samples) {
        Sample& s = *sp;
        if (s.token != token || s.released) continue;
        scope_check_locked(s); // C9B-REVIEW-2 #3: report the scope as of now
        recount_armed_locked();
        na_sample_info out{};
        out.size_bytes = static_cast<uint32_t>(std::min<size_t>(info->size_bytes, sizeof(na_sample_info)));
        out.status = s.status;
        out.reason = s.reason;
        out.format = s.format;
        out.resource = s.req.resource;
        out.subresource = s.req.subresource;
        out.x = s.x;
        out.y = s.y;
        out.width = s.w;
        out.height = s.h;
        out.row_pitch = s.row_pitch;
        out.data_bytes = s.status == NA_SAMPLE_READY ? s.data.size() : 0;
        out.queue = s.queue;
        out.queue_ticket = s.ticket;
        out.state_before = s.state_before;
        out.session = s.session;
        out.epoch = s.epoch;
        std::memcpy(info, &out, out.size_bytes);
        return NA_OK;
    }
    return NA_E_ARG;
}

extern "C" int __cdecl na_observe_sample_read(uint64_t token, void* dst, uint64_t capacity, uint64_t* written)
{
    using namespace na::observe;
    if (written) *written = 0;
    if (!dst) return NA_E_ARG;
    std::lock_guard<std::mutex> lock(g_samples_m);
    for (auto& sp : g_samples) {
        Sample& s = *sp;
        if (s.token != token || s.released) continue;
        scope_check_locked(s); // C9B-REVIEW-2 #3: stale-scope data is never handed out
        if (s.status != NA_SAMPLE_READY) return NA_E_STATE;
        if (capacity < s.data.size()) return NA_E_ARG;
        std::memcpy(dst, s.data.data(), s.data.size()); // the caller owns its copy
        if (written) *written = s.data.size();
        return NA_OK;
    }
    return NA_E_ARG;
}

extern "C" int __cdecl na_observe_sample_release(uint64_t token)
{
    using namespace na::observe;
    std::lock_guard<std::mutex> lock(g_samples_m);
    for (auto it = g_samples.begin(); it != g_samples.end(); ++it) {
        Sample& s = **it;
        if (s.token != token) continue;
        if (s.released) return NA_OK; // C9B-R1: repeat release keeps the deferred free
        if (s.gpu_objects()) { // the GPU may still use them: the worker frees after completion
            s.released = true;
            if (s.status == NA_SAMPLE_ARMED || s.status == NA_SAMPLE_IN_FLIGHT) s.status = NA_SAMPLE_CANCELLED;
            s.data.clear();
        } else {
            g_samples.erase(it);
        }
        recount_armed_locked();
        return NA_OK;
    }
    return NA_OK; // idempotent
}
