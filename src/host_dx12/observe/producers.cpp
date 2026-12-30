// C8a: H1 observation producers. See producers.hpp.
#include "host_dx12/observe/producers_parts.hpp"
#include "host_dx12/observe/bind_time.hpp"
#include "host_dx12/overlay/lens_gate.hpp"
#include "host_dx12/overlay/presenter.hpp" // OwnsQueue

namespace na::observe {

namespace producers12 {
// ---------------------------------------------------------------- registry
// Zero outside a capture. A fresh generation excludes lists recorded before the bypass.
std::atomic<uint64_t> g_comparison_recording{0}, g_comparison_next{0};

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

RegistryLock g_m;

// Never destroyed: at process exit an entry's twins must not be Released (a twin's last
// Release can retire an object through its sentinel, which takes g_m and walks this map).
std::unordered_map<const void*, Obj>& g_objs = *new std::unordered_map<const void*, Obj>();

std::atomic<bool> g_raster_tracking{false};
std::atomic<bool> g_operation_snapshots{false};
std::vector<std::unique_ptr<DescHeap>> g_heaps;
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

// The same for GPU handles (shader-visible heaps only), sorted by gpu_start: a table bind that is
// not in one of the list's two bound heaps walked every heap as well.
std::vector<std::pair<uint64_t, DescHeap*>> g_heap_gpu_index;

// Protected by the existing g_m. No additional hot-path setter lock. Identity
// reuse, descriptor writes/copies and heap retirement invalidate borrowed data.
std::atomic<uint64_t> g_operation_revision{1}; // atomic: descriptor copies advance it under the shared g_m

uint64_t g_heap_registry_revision=1;
std::unordered_map<na_object_id, BufferInfo> g_buffers; // under g_m
std::unordered_map<na_object_id, const void*> g_res_keys; // resource id -> canonical object (C9b), under g_m

// 2D textures by (width, height), kept beside g_res_keys under g_m so FindTextures is a
// bucket lookup. Before this (p49040, WWII 11on12) the lookup walked every resource and ran
// three to four times per DLAA evaluation on the translator thread: ~18 ms of each frame.
std::unordered_map<uint64_t, std::vector<na_object_id>> g_tex2d_by_dims;

Counters g_c;
std::atomic<uint64_t> g_unhooked_devices{0}, g_unhooked_queues{0};
std::atomic<bool> g_known_disabled{false}; // a submission could not be observed: carried states are never trusted
std::mutex g_known_m;
std::unordered_map<na_object_id, ResKnown> g_known; // under g_known_m (never taken before g_m or g_samples_m)
uint32_t g_unknown_inflight = 0; // under g_known_m: incomplete submissions between Begin and End
std::atomic<bool> g_cost_enabled{false};

// Canonical COM identity (review: interface pointers of one object may differ
// under wrapping layers): the registry is keyed by the object's IUnknown.
// A small per-thread cache keeps the hot recording path cheap; any retirement invalidates
// every cache (an address may be reused afterwards). 2026-11-05: one entry thrashed, since a
// draw canonicalises its list AND its pipeline (note_draw, viewport jitter), so every call fell
// through to QueryInterface + Release: two COM calls, and interlocked refcount traffic on the
// game's shared PSOs from every recording thread. Eight entries, round-robin replacement.
std::atomic<uint64_t> g_retire_gen{1};

std::atomic<bool> g_process_exiting{false};
std::atomic<uint32_t> g_dw_pending{0}; // queues holding at least one write (the drain's fast "nothing to do")
std::atomic<uint64_t> g_deferred_writes{0}, g_deferred_flushes{0}, g_deferred_cbvs{0};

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

std::atomic<uint32_t> g_increment[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES] = {};
CreateShaderResourceView_fn o_CreateShaderResourceView = nullptr;
ExecuteCommandLists_fn o_ExecuteCommandLists = nullptr;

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

// Depth views that cannot write depth: the picture behind one is not in its depth-write state (centred_settle).
std::mutex g_depth_read_only_m;

std::unordered_set<SIZE_T> & g_depth_read_only = *new std::unordered_set<SIZE_T>();

// Texture LOD (mip) bias for temporal reconstruction (J2 DLAA): with jitter and
// accumulation, textures must be sampled one mip sharper than for a single
// frame, or every frame is already low-passed and the accumulated picture loses
// texture detail (wood planks, roof tiles). Applied to samplers that actually
// use mips (linear / anisotropic mip filtering, MaxLOD > 0); never to
// comparison (shadow) samplers or point-mip lookups. 0 = off.
std::atomic<float> g_mip_bias{0.0f};

// Variants packed as level | af << 4; 0 = the game's own objects.
std::atomic<uint32_t> g_var_want{0};       // chosen (menu / saved activation)

std::atomic<uint64_t> g_var_done{0}, g_var_total{0};
std::atomic<bool> g_mip_switched{false};   // a variant other than the game's has been in use (enables lookups)
std::atomic<bool> g_mip_live_enabled{false}; // twins are built only when J2 enables live switching
std::atomic<bool> g_edited_heap_sampler{false}, g_untracked_sampler_edit{false};
std::mutex g_sampler_changes; // after the shared registry lock; never held across driver calls
std::atomic<uint64_t> g_biased_samplers{0}, g_biased_static{0};

// Anisotropic filtering on world samplers (af::Apply), where the game samples its textures,
// before DLSS, so DLSS gets the sharper oblique detail. Heap samplers get the action in force
// when the game creates them, and again whenever the game copies them into a shader-visible
// heap (apply_sampler_upload); static samplers through the live twins.
std::atomic<uint32_t> g_aniso_level{0}; // af::Action for sampler descriptors created from now on

std::atomic<uint64_t> g_aniso_samplers{0}, g_aniso_static{0}, g_aniso_already{0};
std::atomic<uint64_t> g_sampler_calls{0}, g_sampler2_calls{0}; // the game's CreateSampler / CreateSampler2 calls

// The game's own biases on surface samplers, observed whether or not we bias.
std::mutex g_native_m;

uint64_t g_native_neg = 0, g_native_zero = 0, g_native_pos = 0;
uint64_t g_native_surface = 0,g_native_af16 = 0;
float g_native_min = 0.0f, g_native_max = 0.0f;
std::mutex g_sampler_table_m;
std::vector<SamplerRow> g_sampler_table;
std::atomic<uint64_t> g_sampler_table_total{0}, g_sampler_table_overflow{0};
std::atomic<uint64_t> g_visible_sampler_uploads{0};
std::atomic<float> g_visible_sampler_bias{0.0f};
CreateRootSignature_fn o_CreateRootSignature = nullptr;
CreateGraphicsPipelineState_fn o_CreateGraphicsPipelineState = nullptr;
CreateComputePipelineState_fn o_CreateComputePipelineState = nullptr;
CreatePipelineState_fn o_CreatePipelineState = nullptr;

// Block shading on thin surfaces (core/dxbc_centroid.hpp), one rule with the DX11 route (native11/provider.cpp):
// the game's pipeline is made with its pixel shader's interpolated inputs declared centroid, so a block whose
// centre is off the surface is shaded on the surface. MSAA and forced multisampling keep the
// original interpolation and its gradients. New-style (DXIL) shaders too (core/dxil_centroid.hpp); one that
// cannot be rewritten in place is counted (new_style_left) and left as it is.
std::atomic<uint64_t> g_ps_on_surface{0}, g_ps_on_surface_same{0}, g_ps_on_surface_refused{0}, g_ps_on_surface_new_style{0},
    g_ps_on_surface_partly{0}; // rewritten with some new-style inputs left as they were

// Like the existing live registry, do not run D3D12-owning destructors during
// static teardown. Registration changes happen on the control/setup worker.
std::shared_ptr<const ShaderHooks> & g_shader_hooks = *new std::shared_ptr<const ShaderHooks>();

std::atomic<bool> g_shader_hooks_enabled{false};

// The same hooks for a reader that may not take a lock (referee/dx12-draw-runs); every set ever installed is kept.
std::atomic<const ShaderHooks*> g_shader_hooks_plain{nullptr};

std::shared_ptr<const TextureHooks> & g_texture_hooks = *new std::shared_ptr<const TextureHooks>();
std::atomic<DepthClearListener> g_depth_clear_listener{nullptr};
} // namespace producers12

namespace {
// {6E2B39A4-1C0D-4C55-9A3F-2F6B8E1D7A10}: our retirement sentinel's private-data key.
constexpr GUID kSentinelGuid = {0x6e2b39a4, 0x1c0d, 0x4c55, {0x9a, 0x3f, 0x2f, 0x6b, 0x8e, 0x1d, 0x7a, 0x10}};

// Pipelines, root and command signatures have no na_object_kind in ABI 0.1; their
// retirement reports this value (documented in the C8 proposal).
constexpr uint32_t NA_OBJ_PIPELINE_HOST = 10;

struct VaRange {
    uint64_t begin = 0, end = 0; // [begin, end)
    na_object_id resource = 0;
    const void* key = nullptr;
};

void ReleaseTwinsLater(std::shared_ptr<Obj::Twins>&& t); // live mip bias: see the definition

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

inline void set_hot_bit(DescHeap* h, uint64_t slot, bool on)
{
    if (!h->hot || (slot >> kStripeShift) >= h->nstripes) return;
    const uint64_t bit = 1ull << (slot & 63);
    auto& w = h->hot[static_cast<size_t>(slot >> kStripeShift)];
    if (on) w.fetch_or(bit, std::memory_order_relaxed);
    else if (w.load(std::memory_order_relaxed) & bit) w.fetch_and(~bit, std::memory_order_relaxed);
}

// CPU-handle index of g_heaps, sorted by cpu_start (rebuilt under the exclusive g_m whenever
// g_heaps changes): every descriptor write/copy and many binds looked their heap up by
// walking all heaps under the lock.
std::vector<std::pair<uint64_t, DescHeap*>> g_heap_cpu_index;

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

// UPLOAD, or a CUSTOM heap the CPU can address (WRITE_COMBINE / WRITE_BACK).
bool cpu_visible_heap(const D3D12_HEAP_PROPERTIES& p)
{
    return p.Type == D3D12_HEAP_TYPE_UPLOAD ||
           (p.Type == D3D12_HEAP_TYPE_CUSTOM && (p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
                                                 p.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK));
}

std::unordered_map<na_object_id, uint64_t> g_tex2d_dims; // id -> its key, for retirement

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

std::atomic<bool> g_lists_hooked{false};
void** g_device_table = nullptr; // the device table whose entries are ours
void** g_queue_table = nullptr;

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

std::atomic<uint64_t> g_cost_ticks[kCostSlots]{}, g_cost_calls[kCostSlots]{}, g_cost_timed[kCostSlots]{};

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

void RetireSentinel::retire(const void* key, na_object_id id, uint32_t kind)
{
    // SE5 exit crashes (c0000005 at retire, symbolicated 2026-11-02): exit-time destructors of
    // other statics released D3D12 objects after the CRT had destroyed g_m / g_heaps / g_va.
    if (g_process_exiting.load(std::memory_order_acquire)) return;
    g_retire_gen.fetch_add(1, std::memory_order_acq_rel);
    ObjParcel drop; // parked, never released here (we are inside the owner's destruction)
    const LockWorkScope work(LockWork::GoneObject);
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
    const LockWorkScope work(LockWork::NewObject);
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
    const LockWorkScope work(LockWork::NewObject);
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
    const cpu_split::CallTimer split(cpu_split::Kind::Descriptors, !t_host_work); // after the driver's own write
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
    const cpu_split::CallTimer split(cpu_split::Kind::Descriptors, !t_host_work); // after the driver's own copy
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

NA_ORIG(CreateCommandQueue, HRESULT, ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);

NA_ORIG(CreateCommandList, HRESULT, ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
NA_ORIG(CreateCommandList1, HRESULT, ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
NA_ORIG(CreateDescriptorHeap, HRESULT, ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
NA_ORIG(CreateConstantBufferView, void, ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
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

void STDMETHODCALLTYPE D_CreateConstantBufferView(ID3D12Device* dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateConstantBufferView(dev, desc, h);
    DescriptorDetails view_args;
    const DescriptorDetails* view = nullptr;
    if(g_operation_snapshots.load()&&!t_host_work&&desc){view_args.explicit_view=true;view_args.cbv=*desc;view=&view_args;}
    const cpu_split::CallTimer split(cpu_split::Kind::Descriptors, !t_host_work); // after the driver's own write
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

static_assert(kMipCount <= 7, "Obj::Twins holds 7 levels");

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

// All queue operation kinds share the same entry/exit linearization.
void unlock_submission(const ExecuteToken& t)
{
    if (!t.submit_locked) return;
    if (auto qs = std::static_pointer_cast<QueueState>(t.queue_state)) {
        qs->order.Leave();
    }
}

// The command lists this thread is handing over right now, and the signals made from inside that call.
thread_local na::looking_glass::gate::SignalsInside t_signals_inside;

// other_work: something besides this thread's own signals overlapped it.
bool end_occurrence(const ExecuteToken& t, bool* other_work = nullptr)
{
    auto qs = std::static_pointer_cast<QueueState>(t.queue_state);
    const uint64_t explained = t.lists_inside ? t_signals_inside.generation : t.overlap_gen;
    const bool other = !qs || qs->occurrences.End({t.ticket,explained,t.overlapped_at_entry}) || t.nested_unlocked; // a nested occurrence bypassed serialization
    if (other_work) *other_work = other;
    return other || explained != t.overlap_gen;
}

// Loupe and Split screen: what keeps the Before picture away, each time it changes.
void note_spoiled(uint64_t capture, uint32_t why, uint32_t lists)
{
    static std::mutex m;
    static uint64_t told_capture = 0;
    static uint32_t told_why = 0, lines = 0;
    std::lock_guard<std::mutex> lock(m);
    if (capture != told_capture) { told_capture = capture; told_why = 0; lines = 0; }
    if (why == told_why) return;
    told_why = why;
    if (lines++ < 12) na::eventlog::Emit("looking_glass", "before api=dx12 submission lists=%u why=0x%x spoiled_by=\"%s\"", lists, why, na::looking_glass::gate::SpoiledBy(why));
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
    if (t_host_work || na::present::OwnsQueue(q)) return o_Signal(q, f, v); // the host's own sample fence, or its own queue
    const na::hooking::InsideSubmission inside;
    const auto token = ExecuteBegin(q, 0, nullptr, inside.before);
    t_signals_inside.Signal(token.queue_state.get(), token.overlap_gen);
    const HRESULT hr = o_Signal(q, f, v);
    sync_event(NA_EV_QUEUE_SIGNAL, token, f, v, hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE D_Wait(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v)
{
    if (t_host_work || na::present::OwnsQueue(q)) return o_Wait(q, f, v); // private completion, as for D_Signal
    const na::hooking::InsideSubmission inside;
    const auto token = ExecuteBegin(q, 0, nullptr, inside.before);
    t_signals_inside.Signal(token.queue_state.get(), token.overlap_gen);
    const HRESULT hr = o_Wait(q, f, v);
    sync_event(NA_EV_QUEUE_WAIT, token, f, v, hr);
    return hr;
}

void STDMETHODCALLTYPE D_ExecuteCommandLists(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    const CostScope cost(kCostExec, !t_host_work);
    cpu_split::CallTimer split(cpu_split::Kind::Submits, !t_host_work);
    ReleaseParkedTwins();
    const ExecuteToken t = ExecuteBegin(q, n, lists);
    { const cpu_split::DriverPart driver(split); o_ExecuteCommandLists(q, n, lists); }
    ExecuteEnd(t, q, n, lists);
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

thread_local bool g_next_stencil_marks=false;
thread_local uint8_t g_next_stencil_func=0;
thread_local bool g_next_stencil_cuts=false; // the pipeline being created: its stencil test may refuse pixels

template <class Desc>
void note_stencil(const Desc& ds)
{
    const auto cuts = [&](const auto& face) {
        return neural_alias::StencilCuts(ds.StencilEnable && face.StencilFunc != D3D12_COMPARISON_FUNC_ALWAYS,
                                         ds.StencilWriteMask && face.StencilPassOp != D3D12_STENCIL_OP_KEEP);
    };
    g_next_stencil_cuts = cuts(ds.FrontFace) || cuts(ds.BackFace);
    g_next_stencil_func = ds.StencilEnable ? uint8_t(ds.FrontFace.StencilFunc) : uint8_t(0);
    g_next_stencil_marks = ds.StencilEnable && ds.StencilWriteMask && ds.FrontFace.StencilPassOp != D3D12_STENCIL_OP_KEEP;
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
    g_next_stencil_cuts=g_next_stencil_marks=false;
    g_next_stencil_func=0;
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
        found->second.native_hud_affine=g_next_hud_affine;found->second.blend_class=g_next_blend_class;found->second.stencil_cuts=g_next_stencil_cuts;
        found->second.stencil_marks=g_next_stencil_marks;found->second.stencil_func=g_next_stencil_func;found->second.pixel_position=g_next_pixel_position;}}
    emit(e, NA_GROUP_PIPELINE);
}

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

template <typename T>
const T& inner_of(const uint8_t* p) { return reinterpret_cast<const Sub<T>*>(p)->inner; }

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
    note_stencil(d->DepthStencilState);
    depth_blend(e, d->DepthStencilState.DepthEnable, d->DepthStencilState.DepthWriteMask, d->DepthStencilState.DepthFunc);
    blend_mask(e, d->BlendState);
    g_next_hud_affine=hud_affine(d->BlendState);
    g_next_blend_class=blend_class(d->BlendState);
    g_next_stream_output=d->StreamOutput.NumEntries!=0;
    emit_pipeline(dev, obj, e, d->pRootSignature);
    replay_note_pipeline(dev, obj, *d, e);
    late_note_pipeline(dev, obj, *d);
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
    // The rest of the state, for the pieces laid over DLSS's result (observe/late_pipelines.hpp); the replay does without it.
    D3D12_SHADER_BYTECODE late_ps{};
    D3D12_BLEND_DESC late_blend{};
    D3D12_DEPTH_STENCIL_DESC late_depth{};
    late_depth.DepthEnable = TRUE; // the default without a subobject
    UINT late_mask = UINT_MAX;
    bool late_unusable = false;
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
            bytecode(e, NA_STAGE_PS, inner_of<D3D12_SHADER_BYTECODE>(static_cast<const uint8_t*>(game->pPipelineStateSubobjectStream) + at));
            late_ps = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: late_mask = inner_of<UINT>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: bytecode(e, NA_STAGE_DS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.DS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: bytecode(e, NA_STAGE_HS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.HS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: bytecode(e, NA_STAGE_GS, inner_of<D3D12_SHADER_BYTECODE>(s)); replay_desc.GS = inner_of<D3D12_SHADER_BYTECODE>(s); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: bytecode(e, NA_STAGE_CS, inner_of<D3D12_SHADER_BYTECODE>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: bytecode(e, NA_STAGE_AS, inner_of<D3D12_SHADER_BYTECODE>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: bytecode(e, NA_STAGE_MS, inner_of<D3D12_SHADER_BYTECODE>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: late_blend = inner_of<D3D12_BLEND_DESC>(s); blend_mask(e, inner_of<D3D12_BLEND_DESC>(s)); g_next_hud_affine=hud_affine(inner_of<D3D12_BLEND_DESC>(s)); g_next_blend_class=blend_class(inner_of<D3D12_BLEND_DESC>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: g_next_stream_output=inner_of<D3D12_STREAM_OUTPUT_DESC>(s).NumEntries!=0;replay_desc.StreamOutput=inner_of<D3D12_STREAM_OUTPUT_DESC>(s);break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: {
            const auto& ds = inner_of<D3D12_DEPTH_STENCIL_DESC>(s);
            late_depth = ds;
            note_stencil(ds);
            depth_blend(e, ds.DepthEnable, ds.DepthWriteMask, ds.DepthFunc);
            saw_depth = true;
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
            const auto& ds = inner_of<D3D12_DEPTH_STENCIL_DESC1>(s);
            late_depth = {ds.DepthEnable, ds.DepthWriteMask, ds.DepthFunc, ds.StencilEnable, ds.StencilReadMask, ds.StencilWriteMask, ds.FrontFace, ds.BackFace};
            late_unusable = late_unusable || ds.DepthBoundsTestEnable;
            note_stencil(ds);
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
    if (!replay_unusable && !late_unusable && !(e.hdr.flags & NA_EVF_METHOD_UNOBSERVED) && e.stage_hash[NA_STAGE_CS] == 0 && e.stage_hash[NA_STAGE_MS] == 0 &&
        e.stage_hash[NA_STAGE_AS] == 0 && e.rt_count <= 1) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC late = replay_desc;
        late.PS = late_ps; late.BlendState = late_blend; late.DepthStencilState = late_depth; late.SampleMask = late_mask;
        late.NumRenderTargets = e.rt_count; if (e.rt_count) late.RTVFormats[0] = DXGI_FORMAT(e.rtv_formats[0]); late.DSVFormat = DXGI_FORMAT(e.dsv_format == NA_UNKNOWN_U32 ? 0 : e.dsv_format);
        late.SampleDesc.Count = e.sample_count;
        late_note_pipeline(dev, obj, late);
    }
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

thread_local uint32_t t_list_cache_next = 0;

// ---------------------------------------------------- C9: CPU mappings
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);

using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*);
MapFn o_Map[2] = {};
UnmapFn o_Unmap[2] = {};

void note_map(ID3D12Resource* r, void* cpu)
{
    const na_object_id id = lookup(r);
    if (!id) return;
    const LockWorkScope work(LockWork::Map);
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
    const LockWorkScope work(LockWork::Unmap);
    std::unique_lock<RegistryLock> lock(g_m);
    auto it = g_buffers.find(id);
    if (it == g_buffers.end() || !it->second.maps) return;
    if (--it->second.maps == 0) it->second.cpu = nullptr;
}

template <int I>
HRESULT STDMETHODCALLTYPE D_Map(ID3D12Resource* r, UINT sub, const D3D12_RANGE* range, void** out)
{
    cpu_split::CallTimer split(cpu_split::Kind::Maps, !t_host_work);
    const HRESULT hr = [&] { const cpu_split::DriverPart driver(split); return o_Map[I](r, sub, range, out); }();
    if (!t_host_work && SUCCEEDED(hr) && sub == 0 && out && *out) note_map(r, *out); // host reads are not the app's mapping
    return hr;
}

// C9-H3-REVIEW-1 #1: the mapping is forgotten BEFORE the runtime unmaps it.
// note_unmap takes g_m exclusively, which waits for any snapshot copy holding
// g_m shared, so no copy can be reading the pointer when the original runs.
template <int I>
void STDMETHODCALLTYPE D_Unmap(ID3D12Resource* r, UINT sub, const D3D12_RANGE* range)
{
    cpu_split::CallTimer split(cpu_split::Kind::Maps, !t_host_work);
    if (sub == 0 && !t_host_work) note_unmap(r);
    const cpu_split::DriverPart driver(split);
    o_Unmap[I](r, sub, range);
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

std::atomic<bool> g_requested{false};
std::atomic<bool> g_active{false};
} // namespace

namespace producers12 {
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

// An object first met in use (it predates installation). Check-and-insert is
// one critical section, so two threads meeting it at once get ONE identity;
// *created tells the single winner to emit its PREEXISTING event.
na_object_id ensure_registered(IUnknown* object, uint32_t kind, bool* created)
{
    *created = false;
    if (!object) return 0;
    const void* key = canon(object);
    na_object_id id = 0;
    const LockWorkScope work(LockWork::NewObject);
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
    const LockWorkScope work(LockWork::NewObject);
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

LockWaits g_descriptor_queue_waits; // dx12_cpu_split

// Drains every thread's queue. Called before any registry lock (RegistryLock); takes the base lock itself.
void flush_deferred_writes()
{
    if (!g_dw_pending.load(std::memory_order_acquire)) return;
    // Keep detached batches visible to every reader, and preserve application order
    // when another thread drains a newer batch from the same queue.
    std::unique_lock<std::mutex> drain(deferred_drain_mutex(), std::try_to_lock);
    if (!drain.owns_lock()) {
        const auto since = LockWaits::Clock::now();
        drain.lock();
        g_descriptor_queue_waits.Note(since);
    }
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
} // namespace producers12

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

ExecuteToken ExecuteBegin(ID3D12CommandQueue* queue, uint32_t count, ID3D12CommandList* const* lists, bool nested)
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
    // Serialize game work per queue FIRST (C9B-R3 for samples; SE5 2026-11-02 for the
    // known-state store): two threads submitting to one queue at once leave the GPU order
    // unknown, which resets every carried state they touch. The store's marks must be taken
    // under the same lock, or a second thread marks inside the first one's submission
    // (the team reproduced that race on db60492: kResetOverlap). The runtime serializes a queue's
    // submissions anyway, so the lock only fixes the observed order to the queue's.
    const bool armed = g_armed.load(std::memory_order_acquire);
    if (!t_host_work) { // Signal/Wait too: they share the queue's order
        const auto entry = qs->order.Enter(nested);
        t.submit_locked = entry == na::SubmissionOrder::Entry::Held;
        t.nested_unlocked = !t.submit_locked;
        if (entry == na::SubmissionOrder::Entry::Nested) g_c.nested_unlocked.fetch_add(1);
        else if (t.submit_locked && !armed) g_c.serialized.fetch_add(1);
        if (entry == na::SubmissionOrder::Entry::Late && g_c.order_late.fetch_add(1) % 64 == 0)
            na::eventlog::Emit("submission_order", "api=dx12 queue=%p lists=%u times=%llu what=\"another thread was inside this queue for more than %lld ms; "
                               "this call went on without waiting, so the game does not stand still\"", static_cast<void*>(queue), count,
                               static_cast<unsigned long long>(g_c.order_late.load()), static_cast<long long>(na::SubmissionOrder::kLongest.count()));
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
            namespace gate = na::looking_glass::gate;
            uint32_t work = 0, why = ComparisonSamplerBaselineAvailable() ? 0u : gate::kTextureFilters;
            std::shared_lock<RegistryLock> lock(g_m);
            for (UINT i = 0; i < count; ++i) {
                auto it = lists[i] ? g_objs.find(canon(lists[i])) : g_objs.end();
                auto* ls = it == g_objs.end() ? nullptr : it->second.list.get();
                if (!ls) { why |= gate::kUnknownList; continue; }
                const bool older = ls->comparison_epoch.load() != comparison;
                std::lock_guard<std::mutex> bindings(ls->bind_m);
                if (older) { why |= ls->restorable ? gate::kOlderList : gate::kBundle; continue; }
                if (ls->vpj_scene) why |= gate::kShifted;
                if (ls->mip_pso_twin || ls->mip_rs_twin) why |= gate::kFilterCopies;
                if (ls->comparison_scene) work |= SceneDraw;
            }
            t.comparison_epoch = comparison;
            t.comparison_spoiled = why;
            t.comparison_work = work | (why ? Unqualified : 0u);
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
    if (!t_host_work && lists && count) {
        t.lists_inside = true;
        t.prev_inside_queue = t_signals_inside.queue;
        t.prev_inside_generation = t_signals_inside.generation;
        t_signals_inside = {qs.get(), t.overlap_gen};
    }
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
    bool other_work = false;
    const bool ambiguous = end_occurrence(t, &other_work);
    if (t.lists_inside) t_signals_inside = {t.prev_inside_queue, t.prev_inside_generation};
    if (t.comparison_epoch && t.comparison_epoch == g_comparison_recording.load()) {
        const auto q = std::static_pointer_cast<QueueState>(t.queue_state);
        if (q->comparison_epoch.exchange(t.comparison_epoch) != t.comparison_epoch) q->comparison_work.store(0);
        q->comparison_work.fetch_or(other_work ? Unqualified : t.comparison_work, std::memory_order_release);
        note_spoiled(t.comparison_epoch, t.comparison_spoiled | (other_work ? na::looking_glass::gate::kOtherWork : 0u), count);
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
    out.reserve(std::min<size_t>(ls->bindings.size(), kBindingsKept));
    BindTime time(ls->op_index.load());
    for (auto it = ls->bindings.rbegin(); it != ls->bindings.rend(); ++it) {
        const auto& b = *it;
        if (b.kind != NA_SNAP_ROOT_CBV && b.kind != NA_SNAP_TABLE_CBV) continue;
        const uint32_t held = time.InPlace(b); // asked of every one: an unresolved block replaces the one before it too
        if (b.resource && !b.compute)
            out.push_back({b.resource, b.offset, b.size, b.op_index, b.param, b.kind == NA_SNAP_TABLE_CBV, held});
    }
    std::reverse(out.begin(), out.end());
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

static thread_local bool t_own_picture = false;
OwnPictureScope::OwnPictureScope() : prev_(t_own_picture) { t_own_picture = true; }
OwnPictureScope::~OwnPictureScope() { t_own_picture = prev_; }
bool InOwnPicture() { return t_own_picture; }

std::atomic<uint64_t> g_game_pictures{0};
uint64_t GamePictures() { return g_game_pictures.load(std::memory_order_acquire); }

void CpuSplitPicture()
{
    g_game_pictures.fetch_add(1, std::memory_order_acq_rel);
    using namespace cpu_split;
    static std::mutex m;
    std::unique_lock<std::mutex> lock(m, std::try_to_lock);
    if (!lock.owns_lock()) return; // another screen of the game at the same moment
    static struct {
        uint64_t qpc = 0, tsc = 0, pictures = 0, measured = 0, calls[kKinds]{}, ticks[kKinds]{};
        uint64_t times[2][size_t(LockWork::Count)]{}, ns[2][size_t(LockWork::Count)]{}, queue_times = 0, queue_ns = 0;
    } was;
    static uint64_t pictures = 0, measured = 0;
    const uint64_t now = cost_now(), tsc = sampling::Ticks();
    ++pictures;
    const bool measure = pictures % kPicturesApart == 0;
    g_measured.store(measure, std::memory_order_relaxed);
    if (measure) ++measured;
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    const bool first = !was.qpc;
    if (!first && now - was.qpc < 10 * uint64_t(hz.QuadPart)) return;
    const double window_ms = double(now - was.qpc) * 1000.0 / double(hz.QuadPart);
    const double n = double(pictures - was.pictures), nm = double(measured - was.measured);
    const double tick_ms = first ? 0 : window_ms / double(tsc - was.tsc);
    char kinds[480] = "", waits[720] = "";
    double ours_ms = 0, still_ms = 0;
    uint64_t calls = 0;
    int at = 0;
    for (uint32_t i = 0; i < kKinds; ++i) {
        const uint64_t c = g_totals[i].calls.load(std::memory_order_relaxed), t = g_totals[i].ticks.load(std::memory_order_relaxed);
        const double ms = nm > 0 ? double(t - was.ticks[i]) * tick_ms / nm : 0;
        ours_ms += ms;
        calls += c - was.calls[i];
        if (at < int(sizeof kinds))
            at += std::snprintf(kinds + at, sizeof kinds - at, "%s%s=%.0f/%.3f", i ? " " : "", kNames[i], nm > 0 ? double(c - was.calls[i]) / nm : 0.0, ms);
        was.calls[i] = c; was.ticks[i] = t;
    }
    at = 0;
    for (uint32_t side = 0; side < 2; ++side)
        for (uint32_t i = 0; i < uint32_t(LockWork::Count); ++i) {
            LockWaits& w = side ? g_m.AloneWaits(LockWork(i)) : g_m.SharedWaits(LockWork(i));
            const uint64_t times = w.times.load(std::memory_order_relaxed), ns = w.ns.load(std::memory_order_relaxed);
            const uint64_t longest = w.longest_ns.exchange(0, std::memory_order_relaxed);
            const double ms = double(ns - was.ns[side][i]) / 1e6 / n;
            if (!side) still_ms += ms;
            if (at < int(sizeof waits))
                at += std::snprintf(waits + at, sizeof waits - at, "%s%s=%.1f/%.3f/%.2f", i ? " " : side ? "} waiting_to_file{" : "", kLockWorkNames[i],
                                    double(times - was.times[side][i]) / n, ms, double(longest) / 1e6);
            was.times[side][i] = times; was.ns[side][i] = ns;
        }
    const uint64_t queue_times = g_descriptor_queue_waits.times.load(std::memory_order_relaxed), queue_ns = g_descriptor_queue_waits.ns.load(std::memory_order_relaxed);
    const double queue_longest = double(g_descriptor_queue_waits.longest_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
    if (!first && calls)
        na::eventlog::Emit("dx12_cpu_split",
            "pictures=%.0f picture_ms=%.3f measured=%.0f our_hooks_ms=%.3f by_kind{%s} standing_still_ms=%.3f standing_still{%s} descriptor_queue=%.1f/%.3f/%.2f "
            "why=\"our work in front of the game's D3D12 calls, all threads added up, per picture: by_kind{kind=calls/ms} without the driver's part "
            "(submits hold the recording of DLAA when it runs in the game's submission); standing_still{cause=times/ms/longest ms} are threads of the game that "
            "waited because another one was mapping, unmapping, making or releasing something, and waiting_to_file{} are those others waiting for them\"",
            n, window_ms / n, nm, ours_ms, kinds, still_ms, waits, double(queue_times - was.queue_times) / n, double(queue_ns - was.queue_ns) / 1e6 / n, queue_longest);
    was.queue_times = queue_times; was.queue_ns = queue_ns;
    was.qpc = now; was.tsc = tsc; was.pictures = pictures; was.measured = measured;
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
             g_vpj_left_stationary.load(std::memory_order_relaxed)},
            g_vpj_small_overlays.load(std::memory_order_relaxed),
            {g_vpj_small_by_cover.load(std::memory_order_relaxed), g_vpj_small_unmeasured.load(std::memory_order_relaxed),
             g_vpj_small_whole.load(std::memory_order_relaxed), g_vpj_small_stationary.load(std::memory_order_relaxed),
             g_vpj_small_other_place.load(std::memory_order_relaxed), g_vpj_small_cut.load(std::memory_order_relaxed)}};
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
