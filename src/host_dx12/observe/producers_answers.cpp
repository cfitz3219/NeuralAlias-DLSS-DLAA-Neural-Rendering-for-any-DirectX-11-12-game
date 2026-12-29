// Watching DirectX 12 games: what the rest of NeuralAlias may ask about a command list, a picture or a buffer, and putting a list back as it was.
#include "host_dx12/observe/producers_parts.hpp"

namespace na::observe {

namespace producers12 {
// One pass for variant (level, af). Returns how many objects lacked it, or SIZE_MAX when
// the choice changed meanwhile (the caller starts over with the new one).
// Background pool for pipeline compiles. Set by the
// host after it starts na::background; unset (tests, early boot) = everything on this thread.
std::atomic<BackgroundSubmit> g_bg_submit{nullptr};

// Depth and colour are one role: published and read together (two separate atomics let a
// reader see a new depth with the old colour, the team 20cddb8).
// Readers are per draw on every recording thread, so they never take a lock: a sequence
// counter (odd while a writer is mid-update) lets them retry instead (seqlock). Writers stay
// serialised by g_live_m.
std::mutex g_live_m;

uint64_t g_live_version = 0;
} // namespace producers12

namespace {
const char* const kResetNames[] = {"none", "store_clear", "overlapped_submissions", "unordered_submission", "other_queue", "too_many_subresources", "split_or_aliasing_barrier",
                                   "ambiguous_queue_order", "unknown_submission_in_flight", "store_cleared_meanwhile", "copy_queue_decay"};

std::atomic<uint64_t> g_dr_unknown_view{0}, g_dr_raced{0};
std::mutex g_shader_hooks_m;
std::mutex g_texture_hooks_m;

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

std::atomic<uint64_t> g_live_depth{0}, g_live_color{0}, g_live_seq{0};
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

namespace producers12 {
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
} // namespace producers12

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
        if (a.type == 2)result.cbv_params |= uint64_t(1) << p;
        if (a.type != 1) continue;
        uint32_t slot=0;const DescHeap* heap=bound_heap_for_gpu_locked(*ls,a.value,&slot);
        if (!heap) return false;
        result.tables[result.count++] = {p, a.value, heap->type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    }
    out = result;
    return result.root != nullptr;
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

static bool scene_viewport(ID3D12CommandList* list, bool extent, float out[2])
{
    std::shared_lock<RegistryLock> lock(g_m);
    na_object_id id = 0;
    ListState* ls = list ? list_state_locked(list, &id) : nullptr;
    if (!ls || !ls->generation_known.load()) return false;
    std::lock_guard<std::mutex> bl(ls->bind_m);
    if (ls->scene_corner_of != ls->generation.load() + 1) return false;
    const auto& from = extent ? ls->scene_extent : ls->scene_corner;
    out[0] = from[0];
    out[1] = from[1];
    return true;
}
bool ListSceneCorner(ID3D12CommandList* list, float corner[2]) { return scene_viewport(list, false, corner); }
bool ListSceneExtent(ID3D12CommandList* list, float extent[2]) { return scene_viewport(list, true, extent); }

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
    ls->vpj_applied = false;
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
    now[unsigned(L::FullScreen)] = g_vpj_left_full_screen.load(std::memory_order_relaxed);
    now[unsigned(L::DepthReaderRealDepth)] = now[unsigned(L::DepthReaderOnSample)] = g_side_left.load(std::memory_order_relaxed);
    for (unsigned c = 0; c < na::referee::kLeftClasses; ++c) {
        out[c] = now[c] >= g_cov_last_left[c] ? now[c] - g_cov_last_left[c] : 0;
        g_cov_last_left[c] = now[c];
    }
}

void SetCoverage(uint32_t mask, int trial, uint64_t decisions, int last_class, bool last_kept, bool last_harm)
{
    g_cov_mask.store(mask, std::memory_order_release);
    g_cov_trial.store(trial, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_cov_m);
    if (decisions == g_cov_decisions) return;
    g_cov_decisions = decisions;
    // Only harm keeps these draws on the game's grid for good. Put back for any other reason they may be tried again:
    // before, a second trial of the class moved none of them and so could never find a repair the first had missed.
    if (last_harm && last_class >= 0) g_cov_still_sigs.insert(g_cov_trial_sigs.begin(), g_cov_trial_sigs.end());
    na::eventlog::Emit("dx12_coverage", "decision=%llu class=%s %s harm=%d signatures=%zu still_signatures=%zu moved_draws=%llu left_by_signature=%llu",
                       static_cast<unsigned long long>(decisions), na::referee::LeftClassName(unsigned(last_class)),
                       last_kept ? "kept" : "put_back", last_harm ? 1 : 0, g_cov_trial_sigs.size(), g_cov_still_sigs.size(),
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
    if (frame) g_vpj_border.store(border >= 0.f ? border : .5f, std::memory_order_relaxed);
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

} // namespace na::observe
