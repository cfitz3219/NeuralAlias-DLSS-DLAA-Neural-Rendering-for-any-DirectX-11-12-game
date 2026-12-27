// What the producers*.cpp files share: what is known about each DirectX 12 object and command list of the game.
// Nobody else includes this; everybody else uses producers.hpp.
#pragma once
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

#define NA_ORIG(name, ret, ...) using name##_fn = ret(STDMETHODCALLTYPE*)(__VA_ARGS__); name##_fn o_##name = nullptr
#define NA_ORIG_SHARED(name, ret, ...) using name##_fn = ret(STDMETHODCALLTYPE*)(__VA_ARGS__); extern name##_fn o_##name

namespace na::observe {

namespace producers12 {
extern std::atomic<uint64_t> g_comparison_recording, g_comparison_next;

struct QueueState {
    std::atomic<uint32_t> comparison_work{0};
    std::atomic<uint64_t> comparison_epoch{0};
    QueueOccurrences occurrences;
    // C9B-R3: while a sample is armed, each observed submission on this queue
    // holds this from ExecuteBegin to the end of the host copy that may follow.
    std::mutex submit_m;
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
extern std::atomic<bool> g_operation_snapshots;
void ReleaseParkedTwins();
extern std::vector<std::unique_ptr<DescHeap>> g_heaps;
extern std::atomic<uint64_t> g_operation_revision;
extern uint64_t g_heap_registry_revision;
extern std::unordered_map<na_object_id, const void*> g_res_keys;

// C9b: set while the host records/submits its OWN sample copies, so none of
// that self-generated work is reported as the game's.
inline thread_local bool t_host_work = false;

extern std::atomic<uint64_t> g_retire_gen;
const void* canon(const void* p);
extern std::atomic<bool> g_process_exiting;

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

DescHeap* heap_for_cpu_locked(uint64_t ptr, uint32_t* slot);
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

void replay_note_pipeline(ID3D12Device* dev, IUnknown* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, const na_ev_pipeline_created& e); // Draw replay (below)

// ---------------------------------------------------- command-list ops
struct Rec {
    na_object_id list = 0;
    uint64_t gen = NA_UNKNOWN_U64;
    uint64_t op_index = 0;
    uint32_t flags = 0;
};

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
bool resource_dims_locked(na_object_id id, uint32_t* w, uint32_t* h, uint32_t* fmt);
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
extern std::atomic<uint64_t> g_vpj_overlay_moved;
extern std::atomic<uint64_t> g_vpj_left_other_target, g_vpj_left_own_viewport, g_vpj_left_rule_off, g_vpj_left_after_handover;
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

inline bool shader_uses(const Obj& pipeline,const na_root_param& param,const na_root_range& range,uint32_t index){
    if(!pipeline.reflection_complete)return true;
    for(const auto& used:pipeline.shader_resources){
        if(param.visibility!=D3D12_SHADER_VISIBILITY_ALL&&used.visibility!=D3D12_SHADER_VISIBILITY_ALL&&param.visibility!=used.visibility)continue;
        if(used.type==range.range_type&&used.space==range.register_space&&index>=used.first&&
            (used.count==UINT_MAX||index-used.first<used.count))return true;}
    return false;
}
} // namespace producers12
using namespace producers12;

} // namespace na::observe
