// Watching DirectX 12 games: moving the scene by our small shift, through the viewport of each of its draws.
#include "core/asked_for.hpp"
#include "host_dx12/observe/producers_parts.hpp"
#include "host_dx12/diag/laid_over_log.hpp"

namespace na::observe {

namespace producers12 {
std::atomic<uint64_t> g_vpj_local_layers{0}, g_vpj_submitted_layers{0};
std::atomic<uint64_t> g_vpj_sets{0}, g_vpj_restores{0}, g_vpj_draws{0}, g_vpj_unknown{0};
std::atomic<uint64_t> g_vpj_left_stationary{0};
std::atomic<uint64_t> g_vpj_shader_depth{0};
std::atomic<uint64_t> g_vpj_shader_depth_refused[static_cast<size_t>(neural_alias::ShaderDepthRefusal::Count)]{};

// VARIANT: referee/sample-locked-dropout
// Set by the Referee through SetStillMeshJitter while it tries or keeps its reaction to dropouts.
std::atomic<bool> g_vpj_still_meshes{false};

std::atomic<uint64_t> g_vpj_still_moved{0}, g_vpj_still_asks{0};

// VARIANT: jitter/scene-overlays (on) | jitter/depth-tested-only (off; chosen again by the Referee's dropout
// watch when pixels drop out after the move). core/temporal_jitter.hpp SceneOverlayTakesJitter.
std::atomic<bool> g_vpj_overlays{true};

std::atomic<uint64_t> g_vpj_overlay_moved{0}, g_vpj_small_overlays{0};
// VARIANT: jitter/small-overlays-by-cover (core/small_draw_cover.hpp, observe/small_cover.hpp): what became of the draws of
// two triangles or fewer that read a picture of the frame, and of those their place refused.
std::atomic<uint64_t> g_vpj_small_by_cover{0}, g_vpj_small_unmeasured{0}, g_vpj_small_whole{0}, g_vpj_small_stationary{0}, g_vpj_small_other_place{0}, g_vpj_small_cut{0};

// Untested scene meshes (scene depth bound, sample in force) that kept the game's grid, by why:
// another target than the scene colour, their own viewport, the rule switched off, after the hand-over.
std::atomic<uint64_t> g_vpj_left_other_target{0}, g_vpj_left_own_viewport{0}, g_vpj_left_rule_off{0}, g_vpj_left_after_handover{0};

std::atomic<uint64_t> g_vpj_left_total{0};
std::atomic<uint64_t> g_vpj_left_full_screen{0}; // passes of two triangles or fewer into the scene colour, no scene depth tested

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

// The frame a side picture was last added for. Written after the picture: whoever reads "none for this frame" here and
// later finds the same value has missed no picture of it (referee/dx12-draw-runs reads it without the lock).
std::atomic<uint32_t> g_side_added_frame{~0u};

std::atomic<bool> g_scene_corner_wanted{false}; // SetSceneCornerWanted
} // namespace producers12

namespace {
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
std::mutex g_side_m;
na_object_id g_side_pictures[4] = {}; // under g_side_m
uint32_t g_side_pictures_frame = 0;   // under g_side_m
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

// VARIANT: jitter/small-scene-overlays (core/temporal_jitter.hpp IsFramePicture; DX11: native11/provider_jitter.cpp): whether
// a table bound for the coming draw holds a picture of the frame. Whatever cannot be told counts as one: the draw then
// stays on the game's grid. Caller holds g_m and ls.bind_m.
bool vpj_reads_frame_picture_locked(ListState& ls, na_object_id scene_depth, uint32_t scene_w, uint32_t scene_h)
{
    auto& known = ls.vpj_frame_pictures;
    const uint64_t registry = g_operation_revision.load();
    if (known.valid && known.state_revision == ls.read_revision[0] && known.registry_revision == registry && known.depth == scene_depth) return known.read;
    const auto look = [&] {
        const Obj* sig = root_sig_obj_locked(ls, 0);
        if (!sig || sig->root_params.empty()) return true; // unknown, or a shader that picks its textures from the heap itself
        const auto& params = sig->root_params;
        const auto& ranges = sig->root_ranges;
        for (size_t p = 0; p < params.size(); ++p) {
            if (params[p].param_type != NA_ROOT_TABLE) continue;
            if (p >= ls.args[0].size() || ls.args[0][p].type != 1) continue; // never set: this draw cannot read it
            uint32_t slot = 0;
            auto* heap = bound_heap_for_gpu_locked(ls, ls.args[0][p].value, &slot);
            for (uint32_t r = 0; r < params[p].count && params[p].first_range + r < ranges.size(); ++r) {
                const auto& range = ranges[params[p].first_range + r];
                if (range.range_type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV) continue;
                if (!heap || range.table_offset == NA_UNKNOWN_U32 || range.num_descriptors > 64) return true;
                SlotShared stripe;
                for (uint32_t k = 0; k < range.num_descriptors; ++k) {
                    const uint64_t index = uint64_t(slot) + range.table_offset + k;
                    if (index >= heap->count) break;
                    stripe.lock(heap, index);
                    const auto& info = heap->info[static_cast<size_t>(index)];
                    if (info.kind != NA_DESC_SRV || !info.resource) continue;
                    const auto key = g_res_keys.find(info.resource);
                    if (key == g_res_keys.end()) continue; // gone: an old entry the shader does not read
                    const auto o = g_objs.find(key->second);
                    if (o == g_objs.end() || o->second.created.size() < sizeof(na_ev_resource_created)) return true;
                    const auto* e = reinterpret_cast<const na_ev_resource_created*>(o->second.created.data());
                    if (e->hdr.kind != NA_EV_RESOURCE_CREATED) return true;
                    if (e->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
                    constexpr uint64_t kDrawn = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    if (neural_alias::IsFramePicture((e->resource_flags & kDrawn) != 0 || e->mip_levels == 1, uint32_t(e->width), e->height, scene_w, scene_h)) return true;
                }
            }
        }
        return false;
    };
    known = {ls.read_revision[0], registry, scene_depth, true, look()};
    return known.read;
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

// VARIANT: jitter/small-overlays-by-cover: the coming draw's pixels are to be counted for this pipeline (key 0: not).
struct CoverAsk { uint64_t key = 0; uint32_t frame = 0, rate_now = 0; };

// WHY log scene_laid_over: the frame being named. Lists are recorded on several threads: the order is the recording's.
std::atomic<bool> g_laid_naming{false};
std::mutex g_laid_m;
neural_alias::LaidOverCensus g_laid_over;

void vpj_before_draw_body(GL* l, uint64_t vertices, int* coarse_set, CoverAsk* ask);

void vpj_before_draw_body(GL* l, uint64_t vertices, int* coarse_set, CoverAsk* ask)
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
        if (pc && pc->depth_enable == 1 && ls->raster_viewports_known && ls->raster_viewport_count == 1) {
            // A draw written down after this one (referee/dx12-draw-runs) has the same viewport: the note stands for it.
            ls->scene_corner[0] = ls->raster_viewports[0].TopLeftX;
            ls->scene_corner[1] = ls->raster_viewports[0].TopLeftY;
            ls->scene_extent[0] = ls->raster_viewports[0].Width;
            ls->scene_extent[1] = ls->raster_viewports[0].Height;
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
        // A small draw without the scene depth bound, into the scene colour or onto a single side picture: fog, haze and
        // their copy-back are commonly made so. Two of the Referee's classes ask about it below, like the DX11 route does.
        const bool two_triangles = na::asked::TwoTriangles(vertices, kVpjFullScreenVertices);
        const bool asks_unbound = na::asked::AsksUnbound({sample != 0, pc != nullptr, ls->cur_ds == sel_depth, ls->cur_rt != 0, ls->cur_nrt == 1, ls->cur_rt == sel_color, vertices});
        const bool plain = !coarse_rate && !ls->coarse_rate && !screen_pass && !(asks_unbound && two_triangles) &&
                           (!pc || !sample || (tests_depth && (small_is_plain || vertices > kVpjFullScreenVertices)));
        // What a mesh found says nothing about a small draw that this rule asks about; what such a draw found holds for both.
        t_run_note.mesh_only = asks_unbound ? !two_triangles : pc && sample && (!small_is_plain || (may_be_screen_pass && !(vertices && vertices <= kVpjFullScreenVertices)));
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
        bool overlay = false, small_by_cover = false;
        if (sample && pc && pc->depth_enable == 1 && vertices && sel_color && ls->cur_rt == sel_color && g_laid_naming.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> laid(g_laid_m);
            using C = neural_alias::LaidOverCensus;
            const Obj* made = pso_obj_locked(*ls);
            const bool writes = pc->depth_write == 1, blended = made && made->blend_class > 1;
            g_laid_over.Tested(blended ? writes ? C::BlendedWrites : C::BlendedOnly : writes ? C::OpaqueWrites : C::OpaqueOnly);
        }
        const bool few = sample && pc && !tests_depth && vertices && vertices <= kVpjFullScreenVertices;
        if ((untested_mesh || few) && !tests_depth) {
            neural_alias::SceneOverlay o;
            o.enabled = g_vpj_overlays.load(std::memory_order_relaxed);
            o.active = o.scene_depth_bound = true;
            o.scene_colour = sel_color && ls->cur_rt == sel_color;
            o.scene_viewport = scene_viewport();
            // VARIANT: jitter/small-scene-overlays, jitter/small-overlays-by-cover: a draw of two triangles or fewer is a
            // mesh when it reads no picture of the frame, or reads one and its pipeline's draws were measured small
            // (decided below, once it is known whether it reads a layer drawn on the game's grid).
            uint32_t dw = 0, dh = 0, df = 0;
            const bool placed = o.enabled && o.scene_colour && o.scene_viewport;
            const bool sized = few && placed && resource_dims_locked(sel_depth, &dw, &dh, &df);
            const bool reads_frame = sized && vpj_reads_frame_picture_locked(*ls, sel_depth, dw, dh);
            o.mesh = !few;
            // VARIANT: jitter/stationary-source-readers: a reader of a layer drawn on the game's grid stays on it.
            if (o.scene_colour && o.scene_viewport) {
                na_object_id still[4] = {};
                const uint32_t sn = vpj_still_fresh_layers(vpj_frame(sample), sel_depth, still);
                o.reads_stationary_layer = sn && vpj_reads_layer_locked(*ls, vpj_frame(sample), still, sn, false);
            }
            auto taken = neural_alias::SmallDraw::StillUnmeasured;
            if (sized && !o.reads_stationary_layer) {
                auto cover = neural_alias::Cover::Unknown;
                bool cut = false;
                if (reads_frame) {
                    const Obj* const pipeline = pso_obj_locked(*ls);
                    const auto& sc = ls->raster_scissors[0]; // on this API a scissor is always in force
                    cut = !pipeline || pipeline->stencil_cuts || !ls->raster_scissors_known || !ls->raster_scissor_count ||
                          neural_alias::ScissorCuts(sc.left, sc.top, sc.right, sc.bottom, dw, dh);
                }
                if (reads_frame && !cut) {
                    bool measure = false;
                    const uint64_t key = reinterpret_cast<uintptr_t>(pso_obj_locked(*ls));
                    cover = na::smallcover::Of(key, dw, dh, vpj_frame(sample), &measure);
                    if (measure && ask) *ask = {key, vpj_frame(sample), ls->coarse_rate};
                }
                taken = neural_alias::SmallDrawIs(reads_frame, cover, cut);
                o.mesh = neural_alias::SmallDrawMoves(taken);
            }
            overlay = neural_alias::SceneOverlayTakesJitter(o);
            if (vertices && o.scene_colour && g_laid_naming.load(std::memory_order_relaxed)) {
                const Obj* const pipeline = pso_obj_locked(*ls);
                std::lock_guard<std::mutex> laid(g_laid_m);
                g_laid_over.Laid(reinterpret_cast<uintptr_t>(pipeline), vertices, [&] {
                    neural_alias::LaidOverFacts f;
                    f.pixel_shader = pc->stage_hash[NA_STAGE_PS];
                    f.vertex_shader = pc->stage_hash[NA_STAGE_VS];
                    f.blend = pc->blend_enable_mask == 0 ? uint8_t(0) : pipeline ? uint8_t(1 + pipeline->blend_class) : uint8_t(1);
                    f.stencil = pipeline ? pipeline->stencil_func : uint8_t(0);
                    f.stencil_marks = pipeline && pipeline->stencil_marks;
                    f.moved = overlay;
                    return f;
                });
            }
            if (few && !overlay && o.scene_colour) {
                // WHY (log viewport_jitter small_draws{...}): each small draw left still is counted under its reason.
                (!sized ? g_vpj_small_other_place : o.reads_stationary_layer ? g_vpj_small_stationary
                 : taken == neural_alias::SmallDraw::StillCut ? g_vpj_small_cut
                 : taken == neural_alias::SmallDraw::StillWhole ? g_vpj_small_whole : g_vpj_small_unmeasured).fetch_add(1, std::memory_order_relaxed);
            }
            small_by_cover = few && overlay && taken == neural_alias::SmallDraw::MovesMeasured;
            if (!overlay && !few) {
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
            else if (!few) {
                g_vpj_left_total.fetch_add(1, std::memory_order_relaxed);
                (!o.scene_colour ? g_vpj_left_other_target : !o.scene_viewport ? g_vpj_left_own_viewport
                 : o.reads_stationary_layer ? g_vpj_left_stationary : g_vpj_left_rule_off).fetch_add(1, std::memory_order_relaxed);
            }
        }
        // VARIANT: referee/depth-reading-screen-pass (core/screen_depth_reader.hpp; DX11: native11/provider.cpp): a
        // full-screen pass with no scene depth tested that reads the scene depth onto a side picture, and the pass that
        // copies that picture back into the scene colour. The Referee's two classes: the game's real depth, or the sample.
        bool side_on_sample = false;
        if (sample && two_triangles && ls->cur_nrt == 1 && ls->cur_rt && (pc || (asks_unbound && scene_viewport()))) {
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
            r.tests_scene_depth = sel_depth && ls->cur_ds == sel_depth && pc && pc->depth_enable == 1;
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
        // VARIANT: referee/coverage-trial, full_screen: a pass of two triangles or fewer into the scene colour that tests no
        // scene depth stays on the game's grid by design. The Referee may try it on the sample, after every other class.
        bool full_screen = false;
        if (sample && two_triangles && !tests_depth && !side_on_sample && sel_color && ls->cur_rt == sel_color && (pc || asks_unbound) && pso_obj_locked(*ls) && scene_viewport()) {
            using L = na::referee::LeftClass;
            if ((g_cov_mask.load(std::memory_order_acquire) >> unsigned(L::FullScreen)) & 1u) {
                const uint64_t sig = (reinterpret_cast<uintptr_t>(pso_obj_locked(*ls)) * 1099511628211ull) ^ unsigned(L::FullScreen);
                std::lock_guard<std::mutex> cov_lock(g_cov_m);
                if (g_cov_still_sigs.count(sig)) g_cov_kept_still.fetch_add(1, std::memory_order_relaxed);
                else {
                    if (g_cov_trial.load(std::memory_order_relaxed) == int(L::FullScreen)) g_cov_trial_sigs.insert(sig);
                    full_screen = true;
                }
            }
            if (!full_screen) g_vpj_left_full_screen.fetch_add(1, std::memory_order_relaxed);
        }
        bool after_resolve = false;
        bool want = neural_alias::SceneDrawTakesJitter(sample != 0, ls->cur_ds, sel_depth, tests_depth, false);
        // A pipeline with the test off writes no depth, whatever its write mask says.
        if ((want && ls->cur_nrt == 1 && (pc->depth_write == 0 || pc->depth_enable != 1)) || full_screen) {
            // A depth test also belongs to glass, particles and other compositing draws.
            // Once the scene is reconstructed, their colour is on the display pixel grid.
            const auto matches = [&](const ResolvedRaster& r) {
                return r.sample == sample && r.color == sel_color && r.depth == sel_depth &&
                       (ls->cur_ds != sel_depth || r.depth_sub == ls->cur_ds_sub);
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
        full_screen = full_screen && !after_resolve; // laid over the finished picture: it stays on the display's grid
        if (full_screen) { want = true; g_cov_moved.fetch_add(1, std::memory_order_relaxed); }
        if (screen_pass && !side_on_sample && !full_screen) want = false; // stays on the game's own viewport, shaded per pixel
        // The draws that take the scene's sample are the draws shaded coarse: one rule for both. (Build
        // fb0d69cd also shaded the full-screen passes of the scene's list in blocks: it found about five
        // draws a frame, changed no frame rate, and the tester's picture broke. Removed.)
        if (coarse_ever) coarse_decide(*ls, want && !side_on_sample && !full_screen ? coarse_rate : 0, coarse_set); // full-screen passes: per pixel, always
        const bool unknown_viewport = want && !(ls->raster_viewports_known && ls->raster_viewport_count);
        if (unknown_viewport) { g_vpj_unknown.fetch_add(1, std::memory_order_relaxed); want = false; }
        if (overlay && !want) { g_vpj_left_total.fetch_add(1, std::memory_order_relaxed); g_vpj_left_after_handover.fetch_add(1, std::memory_order_relaxed); }
        if (sample) vpj_note_still_layer_locked(*ls, sample, sel_depth, want); // VARIANT: jitter/stationary-source-readers
        if (want) {
            if (still_mesh) g_vpj_still_moved.fetch_add(1, std::memory_order_relaxed);
            if (overlay) g_vpj_overlay_moved.fetch_add(1, std::memory_order_relaxed);
            if (overlay && vertices <= kVpjFullScreenVertices) g_vpj_small_overlays.fetch_add(1, std::memory_order_relaxed);
            if (small_by_cover) g_vpj_small_by_cover.fetch_add(1, std::memory_order_relaxed);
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
                (ls->cur_ds != sel_depth || ls->cur_ds_sub == 0) && resource_dims_locked(sel_depth, &width, &height, &format) &&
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
            g_vpj_sets.fetch_add(1, std::memory_order_relaxed);
        } else {
            if (!ls->vpj_applied) { t_run_note.viewport = plain && !unknown_viewport; return; }
            ls->vpj_applied = false;
            if (!ls->raster_viewports_known) return; // nothing known to hand back (the game sets its own before relying on them)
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
} // namespace

namespace producers12 {
bool late_reads_locked(ListState& ls, na_object_id id) { return vpj_reads_any_locked(ls, &id, 1); }

void late_no_blocks(GL* l)
{
    if (!g_coarse_ever.load(std::memory_order_relaxed)) return;
    int set = -1;
    {
        std::shared_lock<RegistryLock> lock(g_m);
        na_object_id id = 0;
        auto* ls = list_state_locked(l, &id);
        if (!ls) return;
        std::lock_guard<std::mutex> bl(ls->bind_m);
        coarse_decide(*ls, 0, &set);
    }
    if (set >= 0) coarse_apply(l, 0);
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

namespace {
struct CoverNext { GL* list = nullptr; uint64_t key = 0; uint32_t frame = 0, blocks = 1; };
thread_local CoverNext t_cover; // the count vpj_before_draw asked for the draw this thread is about to issue
} // namespace

void vpj_before_draw(GL* l, uint64_t vertices)
{
    int coarse_set = -1;
    CoverAsk ask;
    vpj_before_draw_body(l, vertices, &coarse_set, &ask);
    if (coarse_set >= 0) coarse_apply(l, static_cast<uint32_t>(coarse_set));
    // Shaded in blocks a draw invokes its shader once a block: at most 2x2, and too many errs towards "covers the screen".
    t_cover = {ask.key ? l : nullptr, ask.key, ask.frame, (coarse_set >= 0 ? uint32_t(coarse_set) : ask.rate_now) ? 4u : 1u};
}

CoverCount::CoverCount(GL* l)
{
    if (t_cover.list != l) return;
    const CoverNext next = std::exchange(t_cover, {});
    HostWorkScope own;
    na::smallcover::Begin(l, next.key, next.frame, next.blocks);
    list = l;
}
CoverCount::~CoverCount()
{
    if (!list) return;
    HostWorkScope own;
    na::smallcover::EndOpen(list);
}
} // namespace producers12

void TellLaidOverScene()
{
    static std::atomic<uint64_t> next{0};
    const uint64_t tick = GetTickCount64();
    if (g_laid_naming.load(std::memory_order_relaxed)) {
        neural_alias::LaidOverCensus frame;
        {
            std::lock_guard<std::mutex> laid(g_laid_m);
            if (g_laid_over.Empty()) return; // no scene drawn yet: the naming waits for one
            frame = g_laid_over;
            g_laid_over.Clear();
            g_laid_naming.store(false, std::memory_order_relaxed);
        }
        na::diag::TellLaidOver("dx12", frame);
        next.store(tick + 60000, std::memory_order_relaxed);
    } else if (tick >= next.load(std::memory_order_relaxed)) g_laid_naming.store(true, std::memory_order_relaxed);
}

} // namespace na::observe
