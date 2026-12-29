// Watching DirectX 12 games: what a command list has set, drawn and read, call by call.
#include "host_dx12/observe/producers_parts.hpp"

namespace na::observe {

namespace producers12 {
std::atomic<RasterStateListener> g_raster_listener{nullptr};
std::atomic<TableBindCallback> g_table_cb{nullptr};
std::atomic<EntryCallback> g_entry_cb{nullptr};
std::atomic<TextureTraceListener> g_texture_trace_listener{nullptr};

// Minimal lineage (the team #3): textures copied/resolved from the scene colour this frame
// (and from those), so a read of the copy counts as continuation of the scene chain.
// Bounded; reset by J2 at each Present.
std::mutex g_derived_m;

std::atomic<uint32_t> g_derived_n{0}; // read without the lock as a fast "nothing derived" check

// ---- Viewport jitter (real sub-pixel samples) ------------------------------------------
// The game's camera block is only half the story in some games (SE5: our matrix write never
// moved the rasterised picture). Every D3D12 game sets its viewports, so the sample offset is
// applied there instead: a draw whose bound depth is the live scene depth and whose pipeline
// tests depth gets the game's viewports moved by (x, y) render pixels (+x right, +y down), the
// content moves with them, and DLSS is told exactly that value. Post passes (no scene depth,
// or depth test off: full-screen passes) keep the game's own viewports, so nothing is shifted
// twice. Packed: frame (low 32 bits, never 0) << 32 | x << 16 | y, x/y int16 in 1/16384 px (kVpjUnits).
std::atomic<uint64_t> g_vpj{0};

std::atomic<BeginSceneBlend> g_scene_blend_begin{nullptr};
std::atomic<EndSceneBlend> g_scene_blend_end{nullptr};

// ---- VARIANT: referee/dx12-draw-runs (see RecordedRun)
std::atomic<bool> g_runs_on{true};

std::atomic<uint64_t> g_run_draws{0}, g_run_binds{0}, g_run_files{0};
std::atomic<uint64_t> g_run_full[size_t(RunStop::Count)]{};
std::atomic<uint64_t> g_run_moved[size_t(RunMoved::Count)]{};
} // namespace producers12

namespace {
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

uint32_t descriptor_increment_cached(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    return type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES ? g_increment[type].load(std::memory_order_relaxed) : 0;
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

thread_local int t_barrier_nest = 0; // a runtime or debug layer forwarding ONE game barrier through another list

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

// Per-slot recording, run after the original call (only on the outermost scope).
template <uint32_t Slot>
struct On;

template <>
struct On<sl::list::Reset> {
    static void run(GL* l, HRESULT hr, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso)
    {
        if (t_host_work) return;
        // VARIANT: jitter/small-overlays-by-cover: pixel counts of a recording that was never executed are given back.
        if (SUCCEEDED(hr)) na::smallcover::ListReset(l);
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
                    ls->vpj_layer_seen_rt = 0; ls->vpj_layer_seen_frame = 0; ls->vpj_layer_read = {}; ls->vpj_frame_pictures = {};
                    ls->sampled_range_next=0;
                    ls->cleared.clear();
                    ls->pso = pso;
                    ls->heaps[0] = ls->heaps[1] = nullptr;
                    ls->nheaps = 0;
                    ls->heap_metadata_revision=0;
                    ++ls->read_revision[0];++ls->read_revision[1];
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
            ls.raster_viewports_known = n <= D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE && (!n || v);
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
        s.game_stream_output=false;std::fill_n(s.game_so,D3D12_SO_BUFFER_SLOT_COUNT,D3D12_GPU_VIRTUAL_ADDRESS{0});s.predicate=nullptr;s.predicate_offset=0;++s.read_revision[0];++s.read_revision[1];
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
            ls.pso = p; });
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
        // This thread's own storage, kept between calls: a game records thousands of these a picture.
        thread_local std::vector<ListState::StateNote> add;
        thread_local std::vector<na_object_id> used;
        add.clear();
        used.clear();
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
            ls.heap_metadata_revision=0;++ls.read_revision[0];++ls.read_revision[1];
            for (UINT i = 0; h && i < n && i < 2; ++i) ls.heaps[ls.nheaps++] = h[i];
        });
    }
};

template <>
struct On<sl::list::SetComputeRootSignature> { static void run(GL* l, ID3D12RootSignature* rs) { root_sig<1>(l, rs); } };

template <>
struct On<sl::list::SetGraphicsRootSignature> { static void run(GL* l, ID3D12RootSignature* rs) { root_sig<0>(l, rs); } };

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
        }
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

na_object_id g_derived[16] = {};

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
    if (from_color) late_scene_read(l);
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
    if (reads_color) late_scene_read(l);
}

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
            ls->native_colors.clear(); ls->native_depth.reset();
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

template <uint32_t Slot, typename Sig>
struct ListHook;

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

// dx12_cpu_split: the kind a list call is counted under.
constexpr cpu_split::Kind split_kind(uint32_t slot)
{
    using cpu_split::Kind;
    switch (slot) {
    case sl::list::DrawInstanced: case sl::list::DrawIndexedInstanced: case sl::list::Dispatch: case sl::list::ExecuteIndirect:
    case sl::list::ExecuteBundle: return Kind::Draws;
    case sl::list::ResourceBarrier: return Kind::Barriers;
    case sl::list::SetDescriptorHeaps: case sl::list::SetComputeRootSignature: case sl::list::SetGraphicsRootSignature:
    case sl::list::SetComputeRootDescriptorTable: case sl::list::SetGraphicsRootDescriptorTable: return Kind::Tables;
    case sl::list::OMSetRenderTargets: case sl::list::ClearDepthStencilView: case sl::list::ClearRenderTargetView:
    case sl::list::ClearUnorderedAccessViewUint: case sl::list::ClearUnorderedAccessViewFloat: case sl::list::DiscardResource:
    case sl::list::BeginRenderPass: case sl::list::EndRenderPass: return Kind::Targets;
    case sl::list::CopyBufferRegion: case sl::list::CopyTextureRegion: case sl::list::CopyResource: case sl::list::ResolveSubresource:
    case sl::list::ResolveSubresourceRegion: return Kind::Copies;
    default: break;
    }
    return slot >= sl::list::SetComputeRoot32BitConstant && slot <= sl::list::SetGraphicsRootUnorderedAccessView ? Kind::RootData : Kind::States;
}

template <uint32_t Slot, typename R, typename... A>
struct ListHook<Slot, R(A...)> {
    using Pfn = R(STDMETHODCALLTYPE*)(GL*, A...);
    static inline void* orig[kThunks] = {};
    template <uint32_t I>
    static R STDMETHODCALLTYPE thunk(GL* l, A... a)
    {
        na::hooking::variants::CallScope scope(l, Slot);
        const CostScope cost(Slot, scope.outermost && !t_host_work);
        cpu_split::CallTimer split(split_kind(Slot), scope.outermost && !t_host_work);
        const auto native_fn = reinterpret_cast<Pfn>(orig[I]);
        constexpr bool kRunDraw = Slot == sl::list::DrawInstanced || Slot == sl::list::DrawIndexedInstanced;
        // VARIANT: referee/dx12-draw-runs: no locked instruction of ours behind the driver's.
        if constexpr (kRunDraw || Slot == sl::list::SetGraphicsRootConstantBufferView || Slot == sl::list::SetGraphicsRoot32BitConstant ||
                      Slot == sl::list::SetGraphicsRoot32BitConstants || Slot == sl::list::IASetIndexBuffer || Slot == sl::list::IASetVertexBuffers)
            if (scope.outermost && !scope.ambiguous && !t_host_work && run_takes<Slot>(l, a...)) {
                const cpu_split::DriverPart driver(split);
                if constexpr (kRunDraw) { const HostWorkScope runtime; native_fn(l, a...); }
                else native_fn(l, a...);
                return;
            }
        [[maybe_unused]] const RunLook look(l, kRunDraw && scope.outermost && !scope.ambiguous && !t_host_work);
        const bool centred_look = scope.outermost && !scope.ambiguous && na::game_msaa::Ever();
        const auto fn = [native_fn, centred_look, &split](GL* forwarded_list,auto... arguments)->R {
            (void)centred_look;
            const cpu_split::DriverPart driver(split);
            if constexpr(Slot==sl::list::DrawInstanced||Slot==sl::list::DrawIndexedInstanced||
                         Slot==sl::list::Dispatch||Slot==sl::list::ExecuteIndirect||Slot==sl::list::ExecuteBundle) {
                // Runtime/debug/wrapping layers can forward this call through
                // another command-list identity. It is still ONE game command.
                // Do not jitter/rebind/reconstruct that internal forwarding a
                // second time; observe the outer call after it returns.
                [[maybe_unused]] std::optional<CoverCount> count; // VARIANT: jitter/small-overlays-by-cover
                if constexpr(Slot==sl::list::DrawInstanced||Slot==sl::list::DrawIndexedInstanced) if(!t_host_work) count.emplace(forwarded_list);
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
                if constexpr (Slot != sl::list::BeginRenderPass) if (hooks) for (const auto& hook : hooks->lane) if (hook) { HostWorkScope own; hook->Unseen(l); }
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
            // VARIANT: jitter/small-overlays-by-cover: a pixel count begun on this list is ended and written out before it closes.
            if (!t_host_work && scope.outermost && !scope.ambiguous && na::smallcover::HasUnwritten()) { HostWorkScope own; na::smallcover::Closing(l); }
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
            if constexpr (Slot == sl::list::BeginRenderPass) { // a pass that clears its depth as it begins
                if (!t_host_work && scope.outermost && !scope.ambiguous) {
                    const auto listen = g_depth_clear_listener.load(std::memory_order_acquire);
                    const auto args = std::forward_as_tuple(a...);
                    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds = std::get<2>(args);
                    if (listen && ds && ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR &&
                        !(std::get<3>(args) & D3D12_RENDER_PASS_FLAG_RESUMING_PASS))
                        listen(l, cpu_ref(ds->cpuDescriptor).resource);
                }
            }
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
            struct DepthClear {
                std::shared_ptr<const std::remove_reference_t<decltype(*std::atomic_load(&g_shader_hooks))>> hooks;
                GL* l = nullptr; uint64_t id = 0; D3D12_CLEAR_FLAGS flags{};
                void Tell(bool before) const { if (hooks) for (const auto& hook : hooks->lane) if (hook) { HostWorkScope own; hook->DepthClearing(l, id, flags, before); } }
                ~DepthClear() { Tell(false); }
            };
            [[maybe_unused]] std::conditional_t<Slot == sl::list::ClearDepthStencilView, DepthClear, int> depth_clear{};
            if constexpr (Slot == sl::list::ClearDepthStencilView)
                if (!t_host_work && scope.outermost && !scope.ambiguous && g_shader_hooks_enabled.load(std::memory_order_acquire)) {
                    const auto args = std::forward_as_tuple(a...);
                    depth_clear.l = l; depth_clear.id = cpu_ref(std::get<0>(args)).resource; depth_clear.flags = std::get<1>(args);
                    depth_clear.hooks = std::atomic_load_explicit(&g_shader_hooks, std::memory_order_acquire);
                    depth_clear.Tell(true);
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
} // namespace

namespace producers12 {
bool begin_op(ID3D12GraphicsCommandList* l, Rec* r, bool work)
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

void emit_op(const Rec& r, uint32_t op, std::initializer_list<uint64_t> a, const void* payload, uint32_t bytes,
             uint32_t stride, uint32_t extra_flags, uint32_t group)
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
} // namespace producers12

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

} // namespace na::observe
