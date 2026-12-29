// Watching DirectX 11 games: moving the scene by our small shift, through the viewport or the camera's buffer.
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace {
constexpr uint32_t kExactMaxConstants = 1024;      // 16 KiB per bound range
constexpr size_t kMaxListEvents = 200000; // per deferred recording; beyond this the list's tail is not modelled

uint64_t CoverageSignature(const void* pixel_shader, uint64_t vertices, uint8_t still)
{
    return (reinterpret_cast<uintptr_t>(pixel_shader) * 1099511628211ull) ^ (vertices << 8) ^ still;
}

Id g_side_pictures[4] = {};
uint32_t g_side_pictures_frame = 0;

// A depth/blend variant of the same shader can occupy another pass.
uint64_t PlacementWriter(const Event& e, uint64_t shader)
{
    return shader ? (shader << 8) | (uint64_t(e.depth_test) << 7) | (uint64_t(e.depth_func) << 3) | std::min<uint8_t>(7, e.rt_count) : 0;
}
} // namespace

namespace provider11 {
// Called in immediate draw order and while replaying executed command lists.
void NoteViewportDraw(const Event& e, uint64_t live_sample, uint32_t n, uint64_t vertices)
{
    if (!g_vpj_route.load(std::memory_order_relaxed) || e.kind != Kind::Draw) return;
    // WHY log: draws into the scene colour that kept the game's own viewport on a frame whose
    // depth-tested scene draws were shifted (full-screen and untested passes).
    if (!e.viewport_sample && g_vpj_executed.Result().packed && e.rt0 && e.rt0 == g_sel_color.load(std::memory_order_relaxed)) {
        g_vpj_frame_unshifted += n;
        if (e.still_class == kStillFullScreen && live_sample) g_vpj_frame_still_by[kStillFullScreen] += n;
        if (g_left_name_frame.load(std::memory_order_relaxed) && g_left_named < 32) {
            ++g_left_named;
            const bool live = live_sample != 0;
            na::eventlog::Emit("native11_left_draw",
                "frame=%llu class=%s vertices=%llu depth_test=%d depth_bound=%s rt_count=%u deferred_list=%d why=\"%s\"",
                static_cast<unsigned long long>(g_frame), !live ? "after_handover" : e.still_class ? StillClassName(e.still_class) : "tested_or_other",
                static_cast<unsigned long long>(e.vertices), e.depth_test ? 1 : 0,
                !e.depth ? "none" : e.depth == g_sel_depth.load(std::memory_order_relaxed) ? "scene" : "other", unsigned(e.rt_count),
                e.still_class == kStillDeferred ? 1 : 0,
                !live ? "drawn into the scene colour after the hand-over: not part of what DLSS resolves, left on the game's grid by design"
                : e.still_class == kStillFullScreen ? "two triangles or fewer that read a picture of the frame and were not measured small (native11_small_draws says which), or have a viewport of their own: taken for a full-screen pass (the coverage trial tries it last)"
                : e.still_class ? "an untested scene mesh the overlay rule left on the game's grid (the coverage trial may move its class)"
                : "kept the game's viewport for another reason");
        }
    }
    if (e.viewport_sample) {
        g_vpj_frame_shader_depth += e.viewport_shader_depth ? n : 0u;
        g_vpj_frame_still_moved += e.viewport_still_mesh ? n : 0u;
        g_vpj_frame_overlay_moved += e.viewport_overlay ? n : 0u;
        g_vpj_frame_shifted_vertices += vertices;
    } else if (live_sample && e.depth && e.vertices > kFullScreenPassVertices &&
               (e.depth == g_sel_depth.load(std::memory_order_relaxed) || e.depth == g_sel_depth2.load(std::memory_order_relaxed))) {
        // The sample is still live (the picture has not been handed over) and this mesh did not take it.
        g_vpj_frame_still_meshes += n;
        g_vpj_frame_still_untested += e.depth_test ? 0u : n;
        g_vpj_frame_still_vertices += vertices;
        g_vpj_frame_still_by[e.still_class < kStillClasses ? e.still_class : kStillOther] += n;
    }
    if ((!e.depth_test && !e.viewport_shader_depth) || !g_model.IsSceneDraw(e)) return;
    // A screen pass the rule left on the game's grid is not a scene mesh drawn with another sample: it has no
    // vote. With its vote every jittered frame read as drawn with two samples, measured motion was preferred
    // and object replay dropped, frame after frame. DX12 counts only the draws that took the sample.
    if (e.viewport_rule_still && !e.viewport_sample) return;
    g_vpj_executed.Include({e.viewport_sample, e.viewport_border, false, false, n});
    if (e.viewport_sample) g_vpj_frame_draws += n;
}

// Depth direction evidence (depth_direction.hpp), in immediate draw order and while replaying
// executed command lists, under g_mu: writes into the selected depth and its clears. Draws after
// the scene was handed over are the HUD's and are not evidence about the scene.
void NoteDepthDirection(const Event& e, uint32_t n)
{
    const Id depth = g_model.Current().depth;
    if (!depth) return;
    if (e.kind == Kind::Draw) {
        if (e.depth == depth && e.depth_func && !g_frame_fired) g_depth_dir.NoteWrite(e.depth_func, n);
    } else if (e.kind == Kind::ClearDepth && e.resource == depth && !g_frame_fired) {
        g_depth_dir.NoteClear(e.clear_depth);
    }
}

void TrackPlacementWrite(const Event& e, const Ctx* live)
{
    if (e.kind == Kind::Draw && g_lit.Learned() && g_lit.Peer(e.rt0)) {
        auto& view = g_lit.written[e.rt0 == g_lit.members[1]];
        view = {};
        if (live && e.depth == g_lit.depth && !live->rt_view.mip && !live->rt_view.slice &&
            live->vp_n == 1 && live->vp_x == 0.f && live->vp_y == 0.f &&
            live->vp_w > 0.f && live->vp_h > 0.f) {
            view = {UINT(live->vp_w), UINT(live->vp_h), live->rt_view.format,
                    live->ds_view.format, live->ds_view.mip, live->ds_view.slice};
        }
    }
    // The lighting read has already been admitted with live, intact depth.
    // Clearing depth in a later pass cannot change the color it read.
    if (g_lit.observed_member &&
        ((e.kind == Kind::Draw && g_lit.Peer(e.rt0)) || (e.kind == Kind::ColorWrite && g_lit.Peer(e.resource)))) {
        g_lit.screen.Write(0);
        const auto index = g_lit.observed_member == g_lit.members[1];
        if (g_lit.observed_proven) g_lit.Revoke(g_lit.proofs[index], g_frame);
        g_lit.observed_member = g_lit.observed_write = 0;
    }
    if (!g_screen.Adaptive() || !g_screen_enabled.load(std::memory_order_relaxed)) return;
    const auto& scene = g_model.Current();
    if (!scene.valid()) return;
    if (e.kind == Kind::Draw && (e.rt0 == scene.color || g_model.IsSceneDraw(e))) {
        g_screen.Write(PlacementWriter(e, e.placement_writer));
    } else if ((e.kind == Kind::ColorWrite && e.resource == scene.color) ||
               (e.kind == Kind::ClearDepth && e.resource == scene.depth)) {
        g_screen.Write(0);
    }
}

// The draws counted since the run's first one, filed together: what Emit does for a draw, `more` times over. The parts it
// leaves out do the same thing however often they run (the lit pair's written view).
void FileDrawRun()
{
    const uint64_t n = g_run.more, vertices = g_run.vertices;
    if (!n) return;
    g_run.more = g_run.vertices = 0;
    const Event& e = g_run.event;
    const auto& scene = g_model.Current();
    if (g_run.scene && e.depth == scene.depth) NoteSceneViewport({g_run.facts.x, g_run.facts.y, g_run.facts.w, g_run.facts.h}, n);
    if (g_screen.Adaptive() && g_screen_enabled.load(std::memory_order_relaxed) && scene.valid() &&
        (e.rt0 == scene.color || g_model.IsSceneDraw(e)))
        g_screen.WriteRepeats(n, PlacementWriter(e, g_run.writer));
    g_model.FeedRepeats(e, n, vertices);
    NoteViewportDraw(e, g_run.facts.live_sample, static_cast<uint32_t>(n), vertices);
    NoteDepthDirection(e, static_cast<uint32_t>(n));
    g_runs_draws.fetch_add(n, std::memory_order_relaxed);
    g_runs_filed.fetch_add(1, std::memory_order_relaxed);
}

void Emit(Ctx* x, ID3D11DeviceContext* c, const Event& e, CameraUploads uploads, const ExactSet& exact,
          bool pixel_read, const SceneViewport* scene_vp, const DrawRunFacts* run)
{
    if (x->deferred) {
        if (x->events.size() >= kMaxListEvents) {
            x->events_truncated = true;
            return;
        }
        x->events.push_back(e);
        if (e.kind == Kind::Draw && (exact.get() != x->exact_recorded || !x->exact_recorded_any) &&
            (exact || x->exact_recorded)) {
            x->draw_bytes.emplace_back(x->events.size() - 1, exact);
            x->exact_recorded = exact.get();
            x->exact_recorded_any = true;
        }
        if (e.kind == Kind::CbUpdate && uploads.primary.bytes)
            x->cb_bytes.emplace_back(x->events.size() - 1, std::move(uploads));
        return;
    }
    AdoptDrawRun();
    std::unique_lock<ModelMutex> l(g_mu);
    const auto& scene = g_model.Current();
    if (scene_vp && e.depth == scene.depth) NoteSceneViewport(*scene_vp, 1); // filed first as under its own lock before
    // VARIANT: point/native11-screen-verified
    const bool screen_enabled = g_screen_enabled.load(std::memory_order_relaxed);
    const bool screen_verified = pixel_read && screen_enabled && g_screen.Verified(scene.color, scene.depth);
    // Let discovery run alongside normal delivery until a proven reader can
    // take its place. A search with no suitable reader must not claim the frame.
    // VARIANT: point/native11-adaptive-reader
    const bool adaptive_read = pixel_read && screen_enabled && g_screen.ReservesPixelRead() &&
        scene.color != g_backbuffer && scene.color_info.samples == 1;
    const auto reserve_lit = [&] { return screen_enabled && g_lit.steer && g_lit.Predicted(g_model); };
    if (TaaHoldsHandover()) {
        // The hand-over waits for the game's temporal pass (TaaBeforePass).
        g_taa_scene_ready = g_taa_scene_ready || (e.kind == Kind::Read && g_model.ShouldFireBeforeRead(e.resource)) ||
                            (e.kind == Kind::Draw && g_model.ShouldFireBeforeDraw(e));
    } else if (e.kind == Kind::Read && (screen_verified || adaptive_read) && g_model.ShouldFireBeforeRead(e.resource) && !reserve_lit()) {
        // VARIANT: point/native11-ordinary-returns: a proven reader holds the hand-over, and the ordinary point is here again.
        // (Not while the world drawn small looks for its own reader: that one is wanted for itself.)
        if (!g_discover_scale.load(std::memory_order_relaxed))
            g_screen.NoteOrdinaryPoint(g_model.SceneDrawsThisFrame(), g_model.DrawsThisFrame());
    } else if (e.kind == Kind::Read && !screen_verified && !adaptive_read && g_model.ShouldFireBeforeRead(e.resource) && !reserve_lit()) {
        if (pixel_read && screen_enabled) {
            g_screen.SetScene(scene.color, scene.depth);
            g_screen.NoteOrdinalPixel(g_model.SceneDrawsThisFrame());
        }
        g_model.MarkFired();
        PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
        Fire(c, l, Boundary::BeforeRead);
        StopViewportJitterAfterScene();
    } else if (e.kind == Kind::Draw && g_model.ShouldFireBeforeDraw(e) && !reserve_lit()) {
        g_model.MarkFired();
        PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
        Fire(c, l, Boundary::BeforeHud);
        StopViewportJitterAfterScene();
    }
    if (e.kind == Kind::Read && late_overlays::Open() && e.resource == g_sel_color.load(std::memory_order_relaxed)) {
        Inside own; // the scene is read before it is handed over: it must hold its pieces now
        if (x && x->coarse_rate) CoarseApply(c, x, 0);
        late_overlays::Refused(c, neural_alias::LateAnswer::ReadsScene);
    }
    TrackPlacementWrite(e, x);
    const uint32_t v = g_model.Feed(e);
    RememberSceneUploads(e, exact.get());
    NoteViewportDraw(e);
    NoteDepthDirection(e);
    if (e.kind == Kind::CbUpdate && uploads.primary.bytes)
        SaveCameraUpload(e.resource, v, std::move(uploads));
    if (run && g_model.NextDrawCannotFire(e)) {
        g_run.ctx = x;
        g_run.facts = *run;
        g_run.event = e;
        g_run.scene = scene_vp != nullptr;
        g_run.more = g_run.vertices = 0;
        g_run.owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_run.disturbed.store(false, std::memory_order_relaxed);
        g_run.open.store(true, std::memory_order_relaxed);
    }
}

// VARIANT: jitter/small-scene-overlays (core/temporal_jitter.hpp IsFramePicture): the pictures bound to the pixel shader.
bool ReadsFramePicture(ID3D11DeviceContext* c, Ctx* x)
{
    auto& known = x->frame_pictures;
    const uint32_t w = g_sel_depth_w.load(std::memory_order_relaxed), h = g_sel_depth_h.load(std::memory_order_relaxed);
    if (known.looked == known.binds && known.w == w && known.h == h) return known.read;
    known.looked = known.binds;
    known.w = w;
    known.h = h;
    known.read = false;
    Inside in;
    ID3D11ShaderResourceView* views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]; // the first `slots` are filled below
    const UINT slots = known.slots;
    if (slots) c->PSGetShaderResources(0, slots, views);
    UINT used = 0;
    for (UINT i = 0; i < slots; ++i) {
        auto* const view = views[i];
        if (!view) continue;
        used = i + 1;
        if (!known.read) {
            ComPtr<ID3D11Resource> resource;
            view->GetResource(&resource);
            D3D11_RESOURCE_DIMENSION kind = D3D11_RESOURCE_DIMENSION_UNKNOWN;
            if (resource) resource->GetType(&kind);
            if (kind == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
                D3D11_TEXTURE2D_DESC d{};
                static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&d);
                known.read = neural_alias::IsFramePicture(
                    (d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) != 0 ||
                        (d.Usage != D3D11_USAGE_IMMUTABLE && d.MipLevels == 1),
                    d.Width, d.Height, w, h);
            }
        }
        view->Release();
    }
    known.slots = used; // no view sits above it: a bind further up raises it (ReadEvents)
    return known.read;
}

// VARIANT: jitter/small-overlays-by-cover (core/small_draw_cover.hpp): the pixels the card shades for a draw of two
// triangles or fewer that reads a picture of the frame, counted with a pipeline-statistics query around the draw on the
// game's own context and read frames later without flushing or waiting. All of it runs on that one context's thread.
namespace {
struct CoverCounts {
    static constexpr unsigned kCounts = 32;      // draws counted at once; more wait for a free place
    static constexpr uint32_t kGiveUpFrames = 240; // a count that never comes back (lost device, driver) frees its place
    struct Count { ComPtr<ID3D11Query> query; uint64_t key = 0; uint32_t frame = 0, blocks = 1; bool waiting = false; };
    Count count[kCounts];
    neural_alias::SmallDrawCover ledger;
    uint32_t w = 0, h = 0, polled_frame = ~0u;
    int open = -1; // the count begun and not yet ended
    bool refused = false; // the device makes no such query: nothing is measured, every such draw stays still
} g_cover;
std::atomic<uint32_t> g_cover_small{0}, g_cover_whole{0}, g_cover_mixed{0};

// Reads the counts that have come back. Once a frame is enough.
void CoverPoll(ID3D11DeviceContext* c, uint32_t frame)
{
    auto& s = g_cover;
    if (s.polled_frame == frame) return;
    s.polled_frame = frame;
    bool any = false;
    for (int i = 0; i < int(CoverCounts::kCounts); ++i) {
        auto& n = s.count[i];
        if (!n.waiting || i == s.open) continue;
        D3D11_QUERY_DATA_PIPELINE_STATISTICS d{};
        HRESULT hr;
        {
            Inside in;
            hr = c->GetData(n.query.Get(), &d, sizeof d, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        }
        if (hr == S_OK) {
            n.waiting = false;
            // Shaded in blocks, a draw invokes its shader once a block: the pixels it covers are that many times more.
            s.ledger.Measured(n.key, d.PSInvocations * n.blocks, uint64_t(s.w) * s.h, n.frame);
            g_cover_measured.fetch_add(1, std::memory_order_relaxed);
            any = true;
        } else if (hr != S_FALSE || frame - n.frame > CoverCounts::kGiveUpFrames) {
            n.waiting = false;
            if (hr != S_FALSE) n.query.Reset();
        }
    }
    if (any) {
        g_cover_small.store(s.ledger.SmallPipelines(), std::memory_order_relaxed);
        g_cover_whole.store(s.ledger.WholePipelines(), std::memory_order_relaxed);
        g_cover_mixed.store(s.ledger.MixedPipelines(), std::memory_order_relaxed);
    }
}

// The coming draw's pipeline: pixel shader, vertex shader, blend and depth-stencil state, as a DirectX 12 pipeline holds
// them. One "copy a picture" pixel shader serves a full-screen pass and a small picture alike; the pass then does not keep
// the small picture still unless the rest is the same too. Asked only for the few small draws that read a frame picture.
uint64_t PipelineKey(ID3D11DeviceContext* c, const Ctx* x)
{
    Inside in;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> ds;
    FLOAT factor[4];
    UINT mask = 0, ref = 0;
    c->VSGetShader(&vs, nullptr, nullptr);
    c->OMGetBlendState(&blend, factor, &mask);
    c->OMGetDepthStencilState(&ds, &ref);
    uint64_t key = 14695981039346656037ull;
    for (const void* part : {static_cast<const void*>(x->pixel_shader), static_cast<const void*>(vs.Get()),
                             static_cast<const void*>(blend.Get()), static_cast<const void*>(ds.Get())})
        key = (key ^ (reinterpret_cast<uintptr_t>(part) >> 3)) * 1099511628211ull;
    return key ? key : 1;
}

// What the ledger says of this pipeline's small draws, and whether this draw is to be counted (Ctx::cover_key).
neural_alias::Cover CoverOf(ID3D11DeviceContext* c, Ctx* x)
{
    auto& s = g_cover;
    const uint32_t w = g_sel_depth_w.load(std::memory_order_relaxed), h = g_sel_depth_h.load(std::memory_order_relaxed);
    const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
    if (s.w != w || s.h != h) { // another scene: what a pipeline covered in the last one says nothing here
        s.ledger.Reset();
        s.w = w;
        s.h = h;
        for (auto& n : s.count) n.waiting = false; // a count still out is read into nothing: its query is begun anew
        g_cover_small.store(0, std::memory_order_relaxed);
        g_cover_whole.store(0, std::memory_order_relaxed);
        g_cover_mixed.store(0, std::memory_order_relaxed);
    }
    CoverPoll(c, frame);
    const uint64_t key = PipelineKey(c, x);
    s.ledger.Seen(key, frame);
    if (!s.refused && s.ledger.WantsMeasure(key, frame)) x->cover_key = key;
    return s.ledger.Of(key);
}

// Whether a scissor or a stencil test may hide part of the coming draw (core/small_draw_cover.hpp ScissorCuts).
bool DrawIsCut(ID3D11DeviceContext* c)
{
    Inside in;
    ComPtr<ID3D11DepthStencilState> ds;
    UINT ref = 0;
    c->OMGetDepthStencilState(&ds, &ref);
    if (ds) {
        D3D11_DEPTH_STENCIL_DESC d{};
        ds->GetDesc(&d);
        const auto cuts = [&](const D3D11_DEPTH_STENCILOP_DESC& face) {
            return neural_alias::StencilCuts(d.StencilEnable && face.StencilFunc != D3D11_COMPARISON_ALWAYS,
                                             d.StencilWriteMask && face.StencilPassOp != D3D11_STENCIL_OP_KEEP);
        };
        if (cuts(d.FrontFace) || cuts(d.BackFace)) return true;
    }
    ComPtr<ID3D11RasterizerState> rs;
    c->RSGetState(&rs);
    if (!rs) return false; // the default state does not scissor
    D3D11_RASTERIZER_DESC r{};
    rs->GetDesc(&r);
    if (!r.ScissorEnable) return false;
    D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT n = UINT(std::size(rects));
    c->RSGetScissorRects(&n, rects);
    return !n || neural_alias::ScissorCuts(rects[0].left, rects[0].top, rects[0].right, rects[0].bottom,
                                           g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed));
}
} // namespace

int CoverBefore(ID3D11DeviceContext* c, Ctx* x)
{
    if (!x || x->deferred || !x->cover_key) return -1;
    auto& s = g_cover;
    const uint64_t key = x->cover_key;
    x->cover_key = 0;
    if (s.open >= 0) return -1; // a draw inside a draw (our own work): not counted
    for (int i = 0; i < int(CoverCounts::kCounts); ++i) {
        auto& n = s.count[i];
        if (n.waiting) continue;
        Inside in;
        if (!n.query) {
            ComPtr<ID3D11Device> dev;
            c->GetDevice(&dev);
            const D3D11_QUERY_DESC d{D3D11_QUERY_PIPELINE_STATISTICS, 0};
            if (!dev || FAILED(dev->CreateQuery(&d, &n.query))) { s.refused = true; return -1; }
        }
        n.key = key;
        n.frame = g_exact_frame.load(std::memory_order_relaxed);
        n.blocks = x->coarse_rate ? 4 : 1; // at most 2x2: counting too many errs towards "covers the screen", which stays still
        c->Begin(n.query.Get());
        s.open = i;
        return i;
    }
    g_cover_busy.fetch_add(1, std::memory_order_relaxed);
    return -1;
}

void CoverAfter(ID3D11DeviceContext* c, int at)
{
    if (at < 0) return;
    auto& s = g_cover;
    Inside in;
    c->End(s.count[at].query.Get());
    s.count[at].waiting = true;
    s.open = -1;
}

void CoverPipelines(uint32_t* small_ones, uint32_t* whole, uint32_t* mixed)
{
    *small_ones = g_cover_small.load(std::memory_order_relaxed);
    *whole = g_cover_whole.load(std::memory_order_relaxed);
    *mixed = g_cover_mixed.load(std::memory_order_relaxed);
}

// A scene can write a depth-like texture as colour and test against that
// same raster later in its mesh shaders, with hardware depth testing off.
// Move these readers only when their producer actually took this sample.
void VpjBeforeDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices)
{
    const uint64_t sample = g_vpj_sample.load(std::memory_order_acquire);
    const bool on = sample != 0;
    x->vpj_shader_depth = x->vpj_still_mesh = false;
    x->vpj_want = false;
    x->vpj_screen_pass = false;
    if (!on && !x->vpj_applied) return;
    Id scene_depth = g_sel_depth.load(std::memory_order_relaxed);
    // VARIANT: scene/after-layers-second-depth
    // The scene goes on with a second depth buffer: draws tested against it take the same sample.
    if (const Id second = g_sel_depth2.load(std::memory_order_relaxed); second && x->depth == second && scene_depth) scene_depth = second;
    // Every depth-tested draw into the scene depth moves, whatever colour target is bound: a depth
    // prepass (no colour target) and the colour passes tested against it must rasterise at the same
    // sub-pixel position, or the later passes fail their depth test over whole surfaces
    // (p42728: triangles dropped to black, differently for each sample).
    const auto& layer = x->raster_depth_layer;
    if (on && !x->deferred && !x->depth_test && vertices > kFullScreenPassVertices &&
        x->material_layer_target && x->rt_count > 1 && scene_depth && x->depth == scene_depth &&
        layer.depth == scene_depth && layer.sample == sample && layer.pixel_reads.any() &&
        layer.frame == g_exact_frame.load(std::memory_order_relaxed)) {
        x->vpj_shader_depth = x->vp_n == 1 && x->vp_x == 0.f && x->vp_y == 0.f &&
            x->vp_w == float(x->target_width) && x->vp_h == float(x->target_height) &&
            x->target_width == g_sel_depth_w.load(std::memory_order_relaxed) &&
            x->target_height == g_sel_depth_h.load(std::memory_order_relaxed) &&
            layer.min_depth == x->vps[0].MinDepth && layer.max_depth == x->vps[0].MaxDepth;
    }
    // VARIANT: referee/sample-locked-dropout
    // The Referee saw pixels drop out on some samples: while it asks, a scene mesh no rule above
    // moved takes the full sample as well (any target; never a full-screen pass). Immediate context
    // only: there the sample is cleared the moment the picture is handed over, so nothing after the
    // scene moves; a deferred recording has no such order until it is executed.
    if (on && !x->deferred && !x->vpj_shader_depth && g_vpj_still_asked.load(std::memory_order_relaxed)) {
        neural_alias::StillMesh mesh;
        mesh.asked = mesh.active = true;
        mesh.tests_depth = x->depth_test;
        mesh.scene_depth_bound = scene_depth && x->depth == scene_depth;
        mesh.mesh = vertices > kFullScreenPassVertices;
        mesh.scene_viewport = x->vp_n == 1 && x->vp_x == 0.f && x->vp_y == 0.f &&
            x->vp_w == float(g_sel_depth_w.load(std::memory_order_relaxed)) &&
            x->vp_h == float(g_sel_depth_h.load(std::memory_order_relaxed));
        x->vpj_still_mesh = neural_alias::StillMeshTakesJitter(mesh);
    }
    // VARIANT: jitter/scene-overlays: An untested mesh drawn into the scene's own colour picture through
    // the scene viewport, while the sample is in force (immediate context: the sample is cleared at the
    // hand-over), is scene content laid over the terrain: it takes the sample like the depth-tested draws.
    x->vpj_overlay = false;
    x->vpj_still_class = kStillNone;
    if (vertices) x->cover_key = 0; // asked for again below, for this draw alone
    if (on && !x->depth_test && !x->vpj_shader_depth && !x->vpj_still_mesh && scene_depth && x->depth == scene_depth && vertices) {
        const bool few = vertices <= kFullScreenPassVertices;
        neural_alias::SceneOverlay o;
        o.enabled = g_vpj_overlays.load(std::memory_order_relaxed);
        o.active = !x->deferred;
        o.scene_depth_bound = true;
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        o.scene_colour = colour && x->rt0 == colour;
        o.reads_stationary_layer = x->stationary.frame == g_exact_frame.load(std::memory_order_relaxed) && x->stationary.pixel_reads.any();
        o.scene_viewport = x->vp_n == 1 && x->vp_x == 0.f && x->vp_y == 0.f &&
            x->vp_w == float(g_sel_depth_w.load(std::memory_order_relaxed)) &&
            x->vp_h == float(g_sel_depth_h.load(std::memory_order_relaxed));
        // VARIANT: jitter/small-scene-overlays, jitter/small-overlays-by-cover: a draw of two triangles or fewer is a mesh
        // when it reads no picture of the frame, or reads one and its pipeline's draws were measured small.
        auto taken = neural_alias::SmallDraw::Moves;
        const bool placed = o.enabled && o.active && o.scene_colour && o.scene_viewport;
        if (few && placed && !o.reads_stationary_layer) {
            const bool reads = ReadsFramePicture(c, x);
            const bool cut = reads && DrawIsCut(c);
            taken = neural_alias::SmallDrawIs(reads, reads && !cut ? CoverOf(c, x) : neural_alias::Cover::Unknown, cut);
        }
        o.mesh = !few || (placed && neural_alias::SmallDrawMoves(taken));
        x->vpj_overlay = neural_alias::SceneOverlayTakesJitter(o);
        if (few) {
            // WHY (log native11_small_draws): each small draw is counted under what was decided for it.
            if (x->vpj_overlay) {
                g_vpj_small_overlays.fetch_add(1, std::memory_order_relaxed);
                if (taken == neural_alias::SmallDraw::MovesMeasured) g_vpj_small_by_cover.fetch_add(1, std::memory_order_relaxed);
            } else if (o.scene_colour) {
                (!placed ? g_vpj_small_other_place : o.reads_stationary_layer ? g_vpj_small_stationary
                 : taken == neural_alias::SmallDraw::StillCut ? g_vpj_small_cut
                 : taken == neural_alias::SmallDraw::StillWhole ? g_vpj_small_whole : g_vpj_small_unmeasured).fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (!x->vpj_overlay && !few)
            x->vpj_still_class = x->deferred ? kStillDeferred : !o.scene_colour ? kStillOtherTarget : !o.scene_viewport ? kStillOwnViewport
                               : !o.enabled ? kStillRuleOff : o.reads_stationary_layer ? kStillStationarySource : kStillOther;
    }
    // A full-screen pass into the scene colour while the sample is in force (before the hand-over): left still by
    // design; the Referee's coverage trial may try it, last.
    bool force = false;
    if (on && !x->depth_test && !x->vpj_shader_depth && !x->vpj_still_mesh && !x->vpj_overlay && vertices && vertices <= kFullScreenPassVertices) {
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        if (colour && x->rt0 == colour) x->vpj_still_class = kStillFullScreen;
    }
    // VARIANT: referee/depth-reading-screen-pass (core/screen_depth_reader.hpp): a full-screen pass with no scene depth
    // tested that reads the scene depth onto a side picture (fog, atmosphere), and the pass that copies that picture
    // back into the scene colour. Two Referee classes try them: the game's real depth, or the sample.
    x->side_real_depth = false;
    if (on && !x->deferred && !x->vpj_shader_depth && !x->vpj_still_mesh && !x->vpj_overlay && vertices &&
        vertices <= kFullScreenPassVertices) {
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
        if (g_side_pictures_frame != frame) { g_side_pictures_frame = frame; for (auto& p : g_side_pictures) p = 0; }
        na::referee::ScreenDepthReader r;
        r.sample_live = r.screen_pass = true;
        r.tests_scene_depth = scene_depth && x->depth == scene_depth && x->depth_test;
        r.reads_scene_depth = x->depth_reads.slots[static_cast<size_t>(DepthStage::Pixel)].any();
        r.writes_scene_colour = colour && x->rt0 == colour;
        r.has_target = x->rt0 != 0;
        r.scene_size = x->target_width && x->target_width == g_sel_depth_w.load(std::memory_order_relaxed) &&
                       x->target_height == g_sel_depth_h.load(std::memory_order_relaxed);
        const bool reader = na::referee::IsSideDepthReader(r);
        bool copy_back = false;
        if (!reader && r.writes_scene_colour && g_side_pictures[0]) {
            na::referee::SideCopyBack cb;
            cb.sample_live = cb.screen_pass = cb.writes_scene_colour = true;
            constexpr UINT kSlots = 16;
            ID3D11ShaderResourceView* views[kSlots] = {};
            Inside in;
            c->PSGetShaderResources(0, kSlots, views);
            for (auto* view : views) {
                if (!view) continue;
                const Id id = ResourceOfView(view);
                view->Release();
                for (const Id p : g_side_pictures) cb.reads_side_picture = cb.reads_side_picture || (p && p == id);
            }
            copy_back = na::referee::IsSideCopyBack(cb);
        }
        if (reader) {
            bool known = false;
            for (const Id p : g_side_pictures) known = known || p == x->rt0;
            for (auto& p : g_side_pictures) if (!known && !p) { p = x->rt0; known = true; }
        }
        if (reader || copy_back) {
            using L = na::referee::LeftClass;
            const uint32_t mask = g_cov_mask.load(std::memory_order_acquire);
            const int trial = g_cov_trial.load(std::memory_order_relaxed);
            bool real = (mask >> unsigned(L::DepthReaderRealDepth)) & 1u, sample_on = (mask >> unsigned(L::DepthReaderOnSample)) & 1u;
            // Put back by an earlier trial: that pass stays as the game drew it, the class goes on for the others.
            const auto still = [&](L cls) {
                const uint64_t sig = CoverageSignature(x->pixel_shader, vertices, uint8_t(0x40u + unsigned(cls)));
                std::lock_guard<std::mutex> lock(g_cov_m);
                if (g_cov_still_sigs.count(sig)) { g_cov_kept_still.fetch_add(1, std::memory_order_relaxed); return true; }
                if (trial == int(cls)) g_cov_trial_sigs.insert(sig);
                return false;
            };
            if (real && still(L::DepthReaderRealDepth)) real = false;
            if (sample_on && still(L::DepthReaderOnSample)) sample_on = false;
            const auto act = na::referee::SideReaderActs(real, sample_on, copy_back);
            x->side_real_depth = act.real_depth;
            if (act.on_sample) {
                force = true;
                x->vpj_still_class = kStillNone;
                g_cov_moved.fetch_add(1, std::memory_order_relaxed);
                g_side_on_sample.fetch_add(1, std::memory_order_relaxed);
            } else if (reader) {
                g_side_frame_left.fetch_add(1, std::memory_order_relaxed);
            }
            if (act.real_depth) g_side_real_depth.fetch_add(1, std::memory_order_relaxed);
            (reader ? g_side_readers : g_side_copy_backs).fetch_add(1, std::memory_order_relaxed);
        }
    }
    // WHY log scene_laid_over: on the frame a minute that is named, what the game lays over its scene, in order.
    if (on && vertices && !x->deferred && g_left_name_frame.load(std::memory_order_relaxed)) {
        const Id colour = g_sel_color.load(std::memory_order_relaxed);
        if (colour && x->rt0 == colour) {
            if (x->depth_test) {
                Inside in;
                ComPtr<ID3D11BlendState> blend;
                FLOAT factor[4];
                UINT mask = 0;
                c->OMGetBlendState(&blend, factor, &mask);
                D3D11_BLEND_DESC d{};
                if (blend) blend->GetDesc(&d);
                using C = neural_alias::LaidOverCensus;
                const bool writes = x->depth_writes && !x->depth_read_only, blended = blend && d.RenderTarget[0].BlendEnable;
                g_laid_over.Tested(blended ? writes ? C::BlendedWrites : C::BlendedOnly : writes ? C::OpaqueWrites : C::OpaqueOnly);
            } else g_laid_over.Laid(PipelineKey(c, x), vertices, [&] {
                Inside in;
                neural_alias::LaidOverFacts f;
                ComPtr<ID3D11VertexShader> vs;
                ComPtr<ID3D11BlendState> blend;
                ComPtr<ID3D11DepthStencilState> ds;
                FLOAT factor[4];
                UINT mask = 0, ref = 0;
                c->VSGetShader(&vs, nullptr, nullptr);
                c->OMGetBlendState(&blend, factor, &mask);
                c->OMGetDepthStencilState(&ds, &ref);
                f.pixel_shader = reinterpret_cast<uintptr_t>(x->pixel_shader);
                f.vertex_shader = reinterpret_cast<uintptr_t>(vs.Get());
                if (blend) {
                    D3D11_BLEND_DESC d{};
                    blend->GetDesc(&d);
                    if (d.RenderTarget[0].BlendEnable) { f.blend = uint8_t(1 + d.RenderTarget[0].SrcBlend); f.blend_dest = uint8_t(d.RenderTarget[0].DestBlend); }
                }
                if (ds) {
                    D3D11_DEPTH_STENCIL_DESC d{};
                    ds->GetDesc(&d);
                    if (d.StencilEnable) f.stencil = uint8_t(d.FrontFace.StencilFunc);
                    f.stencil_marks = d.StencilEnable && d.StencilWriteMask && d.FrontFace.StencilPassOp != D3D11_STENCIL_OP_KEEP;
                }
                f.moved = x->vpj_overlay || x->vpj_still_mesh || x->vpj_shader_depth;
                return f;
            });
        }
    }
    // VARIANT: referee/coverage-trial: the classes the Referee moves onto the sample, draw signature by draw signature.
    if (on && x->vpj_still_class != kStillNone) {
        const uint32_t mask = g_cov_mask.load(std::memory_order_acquire);
        const int cls = CoverageClassOf(x->vpj_still_class);
        if (cls >= 0 && (mask >> unsigned(cls)) & 1u) {
            const uint64_t sig = CoverageSignature(x->pixel_shader, vertices, x->vpj_still_class);
            std::lock_guard<std::mutex> lock(g_cov_m);
            if (g_cov_still_sigs.count(sig)) {
                g_cov_kept_still.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (g_cov_trial.load(std::memory_order_relaxed) == cls) g_cov_trial_sigs.insert(sig);
                g_cov_moved.fetch_add(1, std::memory_order_relaxed);
                if (x->vpj_still_class == kStillFullScreen) force = true;
                else x->vpj_overlay = true;
                x->vpj_still_class = kStillNone;
            }
        }
    }
    const bool tests_scene_depth = x->depth_test || x->vpj_shader_depth || x->vpj_still_mesh || x->vpj_overlay;
    const bool scene = on && scene_depth && x->depth == scene_depth && tests_scene_depth;
    if (scene && !x->vp_n) g_vpj_unknown.fetch_add(1, std::memory_order_relaxed);
    // It reads the scene depth in its pixel shader (bound for reading, or tested through a read-only view):
    // that is what makes it a pass over the scene's pictures and not a small mesh such as a pane of glass.
    const bool reads_scene_depth = x->depth_read_only || x->depth_reads.slots[static_cast<size_t>(DepthStage::Pixel)].any();
    const bool screen_pass = on && x->depth_test && !x->depth_writes && reads_scene_depth && !x->vpj_shader_depth && !x->vpj_still_mesh && !force && vertices &&
        vertices <= kFullScreenPassVertices && scene_depth && x->depth == scene_depth &&
        g_vpj_screen_pass_rule.load(std::memory_order_relaxed);
    if (screen_pass) g_vpj_screen_pass_still.fetch_add(1, std::memory_order_relaxed);
    x->vpj_screen_pass = screen_pass;
    const bool want = (!screen_pass && WantsViewportJitter(on, x->depth, scene_depth, tests_scene_depth, x->vp_n)) ||
                      (on && x->vp_n && (force || (x->vpj_overlay && x->depth != scene_depth)));
    x->vpj_want = want;
    const UINT n = x->vp_n;
    if (want) {
        g_vpj_draws.fetch_add(1, std::memory_order_relaxed);
    } else if (!x->vpj_applied) {
        return;
    }
    if (want && x->vpj_applied && x->vpj_sample == sample) return;
    float offset[2]{};
    static_assert(sizeof(offset) == sizeof(sample));
    std::memcpy(offset, &sample, sizeof(offset));
    D3D11_VIEWPORT v[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    if (want) {
        ViewportRect r[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        for (UINT i = 0; i < n; ++i) r[i] = {x->vps[i].TopLeftX, x->vps[i].TopLeftY, x->vps[i].Width, x->vps[i].Height};
        x->vpj_border = JitterViewports(r, n, offset[0], offset[1],
            g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed),
            g_vpj_border.load(std::memory_order_relaxed));
        for (UINT i = 0; i < n; ++i) {
            v[i] = x->vps[i];
            v[i].TopLeftX = r[i].x;
            v[i].TopLeftY = r[i].y;
            v[i].Width = r[i].w;
            v[i].Height = r[i].h;
        }
        x->vpj_applied = true;
        x->vpj_sample = sample;
        g_vpj_sets.fetch_add(1, std::memory_order_relaxed);
    } else {
        x->vpj_applied = false;
        if (!n) return; // nothing known to hand back; the game sets its own before relying on them
        for (UINT i = 0; i < n; ++i) v[i] = x->vps[i];
        g_vpj_restores.fetch_add(1, std::memory_order_relaxed);
    }
    x->world_bound.vp_stale = true;
    O(c, x).rs_vp(c, n, v); // the original: not a change of the game's viewports
}

// The ranges of large no-overwrite buffers this draw binds, read now. A range is read once it has
// stayed bound for a second scene draw (per-object constants change every draw and are left alone;
// the constants a whole view shares stay), and again after a discard or a new frame.
ExactSet ExactForDraw(ID3D11DeviceContext* c, Ctx* x)
{
    if (x->large.empty()) return {};
    const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
    bool changed = false;
    int want[kCbBindSlots];
    int wanted = 0;
    for (int s = 0; s < kCbBindSlots; ++s) {
        Ctx::ExactSlot& k = x->exact[s];
        const Id id = x->cb[s];
        const uint32_t first = x->cb_first[s], count = x->cb_num[s];
        const auto it = id ? x->large.find(id) : x->large.end();
        if (it == x->large.end() || !it->second.no_overwrite || !count || count > kExactMaxConstants ||
            first > UINT16_MAX || (uint64_t(first) + count) * 16 > it->second.size || x->mapped.count(id)) {
            if (k.id) { changed = changed || k.bytes; k = {}; }
            continue;
        }
        if (k.id == id && k.first == first && k.count == count && k.epoch == it->second.epoch && k.frame == frame) {
            if (k.bytes) continue;
            if (++k.repeats >= 1) want[wanted++] = s;
            continue;
        }
        changed = changed || k.bytes;
        k = {};
        k.id = id; k.first = first; k.count = count; k.epoch = it->second.epoch; k.frame = frame;
    }
    // One mapping per buffer per draw serves every slot that waits on it.
    for (int i = 0; i < wanted; ++i) {
        Ctx::ExactSlot& k = x->exact[want[i]];
        if (k.bytes) continue;
        auto* buffer = reinterpret_cast<ID3D11Buffer*>(k.id); // bound on this context now, so alive
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = E_FAIL;
        {
            Inside in;
            // The object at this address must still be the buffer the game mapped (same kind and size).
            D3D11_BUFFER_DESC d{};
            buffer->GetDesc(&d);
            const auto known = x->large.find(k.id);
            if (known != x->large.end() && d.Usage == D3D11_USAGE_DYNAMIC && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) &&
                d.ByteWidth == known->second.size)
                hr = O(c, x).map(c, buffer, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m);
        }
        if (FAILED(hr) || !m.pData) {
            g_exact_failed.fetch_add(1, std::memory_order_relaxed);
            x->large.erase(k.id); // this context cannot map it this way now; the kept windows remain
            k = {};
            continue;
        }
        const auto* base = static_cast<const uint8_t*>(m.pData);
        for (int j = i; j < wanted; ++j) {
            Ctx::ExactSlot& o = x->exact[want[j]];
            if (o.id != k.id || o.bytes) continue;
            o.bytes = std::make_shared<const std::vector<uint8_t>>(base + size_t(o.first) * 16,
                                                                 base + (size_t(o.first) + o.count) * 16);
            g_exact_reads.fetch_add(1, std::memory_order_relaxed);
            changed = true;
        }
        {
            Inside in;
            O(c, x).unmap(c, buffer, 0);
        }
    }
    if (changed) {
        auto set = std::make_shared<std::vector<ExactRange>>();
        for (int s = 0; s < kCbBindSlots; ++s) {
            const Ctx::ExactSlot& k = x->exact[s];
            if (k.bytes) set->push_back({s, CameraUpload{0, k.bytes, k.first, true}});
        }
        if (set->empty()) x->exact_set.reset(); else x->exact_set = std::move(set);
    }
    if (x->exact_set) g_exact_draws.fetch_add(1, std::memory_order_relaxed);
    return x->exact_set;
}

// Coarse shading before a game draw (SetSceneCoarseShading): the draws that take the scene's sample are
// the draws shaded in blocks, one rule with the DX12 route (observe/producers.cpp); with no sample this
// frame, the depth-tested draws into the scene depth until the scene is handed over.
void CoarseApply(ID3D11DeviceContext* c, Ctx* x, uint32_t rate)
{
    Inside in;
    ID3D11Device* dev = g_device_raw.load(std::memory_order_acquire);
    if (coarse::Apply(c, dev, rate, x->vp_n, g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed))) {
        x->coarse_rate = rate;
        (rate ? g_coarse_sets : g_coarse_restores).fetch_add(1, std::memory_order_relaxed);
    } else {
        g_coarse_failures.fetch_add(1, std::memory_order_relaxed);
        if (!rate) x->coarse_rate = 0; // nothing more can be done about it
    }
}

void CbUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, const void* bytes, size_t size, const CaptureWindows* windows)
{
    Ctx* x = Get(c);
    if (!x) return;
    const Id id = IdOf(r);
    const bool keep = bytes && size && IsCandidate(id);
    uint64_t inc = 0;
    if (keep) {
        Inside in;
        inc = IncarnationOf(r);
    }
    const auto remember_lifetime = [&] {
        if (g_cb_incarnation.size() > 256) g_cb_incarnation.clear();
        g_cb_incarnation[id] = inc;
    };
    // Lean records: a small immediate write has no draw or read boundary, so only its version (in order, also for
    // writes with no bytes kept) and its bytes are filed, in reusable storage that no one else holds any more.
    if (!x->deferred && !windows && size <= CameraCopies::kMaxBytes && g_lean_records.load(std::memory_order_relaxed)) {
        std::lock_guard<ModelMutex> l(g_mu);
        const uint32_t v = g_model.FeedCbUpdate(id);
        if (keep) {
            remember_lifetime();
            CameraUploads uploads;
            uploads.primary.bytes = g_camera_scratch.Copy(bytes, size, g_copy_counts);
            SaveCameraUpload(id, v, std::move(uploads));
        }
        return;
    }
    Event e;
    e.kind = Kind::CbUpdate;
    e.resource = id;
    if (keep) {
        std::lock_guard<ModelMutex> l(g_mu);
        remember_lifetime();
    }
    CameraUploads uploads;
    if (keep && windows) {
        const auto* data = static_cast<const uint8_t*>(bytes);
        for (size_t i = 0; i < windows->count; ++i) {
            const auto window = windows->ranges[i];
            if (window.begin >= size) continue;
            CameraUpload upload = CaptureUpload(data + window.begin, std::min<size_t>(window.size, size - window.begin),
                                                window.begin / 16, true);
            if (!uploads.primary.bytes) uploads.primary = std::move(upload);
            else uploads.additional.push_back(std::move(upload));
        }
    } else if (keep) {
        uploads.primary = CaptureUpload(bytes, std::min(size, kMaxCbBytes), 0, false);
    }
    Emit(x, c, e, std::move(uploads));
}

bool IsConstantBuffer(ID3D11Resource* r, UINT* size)
{
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
    *size = d.ByteWidth;
    return true;
}

// Jitter (B3): rewrites the main camera's ViewProjection (and its inverse) in the game's own upload,
// before the GPU sees it. Only the camera whose aspect matches the scene (not shadow or reflection
// cameras). The sample comes from SetNextJitter (the backend's sequence).
bool JitterUpload(void* bytes, size_t size, Id cb)
{
    if (!bytes) return false;
    CameraPick learned;
    uint32_t w = 0, h = 0, first = 0, count = 0;
    neural_alias::JitterSample sample{0, 0};
    {
        std::lock_guard<ModelMutex> l(g_mu);
        if (g_vpj_route.load(std::memory_order_relaxed)) return false; // jitter goes through the viewports; never both
        if (!CameraTracking()) return false;
        const auto& selection = g_model.Current();
        // A PS-only pose can reconstruct camera motion. Rewriting it cannot
        // move the scene's raster samples and must not be reported as jitter.
        if (!g_jitter_active || cb != selection.camera_cb || !g_camera.found || !g_camera.raster_jitter_qualified ||
            selection.camera_slot < 0 || selection.camera_slot >= kPsCbBase) return false;
        first = g_camera_first;
        count = g_camera_num;
        learned = g_camera;
        w = g_model.Current().color_info.width;
        h = g_model.Current().color_info.height;
        sample = g_jitter;
    }
    if (!w || !h) return false;
    size = std::min(size, kMaxCbBytes);
    const auto v = BoundCameraBytes(static_cast<const uint8_t*>(bytes), size, first, count);
    CameraPick now;
    wwii::SceneCamera relative;
    if (learned.camera_relative) {
        if (!wwii::DecodeSceneCamera(v, static_cast<uint32_t>(v.size()), w, h, relative) ||
            !relative.raster_jitter_qualified) return false;
        now = learned;
        now.offset = relative.vp_offset;
        now.layout = na::camera::Layout::ColumnMajor;
        now.vp = relative.vp;
    } else if (!CheckLearned(v, learned, &now)) {
        return false;
    }
    na::camera::VpGeometry geo{};
    if (!na::camera::DecomposeViewProjection(now.vp, geo)) return false;
    const double aspect = geo.sy / geo.sx, screen = double(w) / h;
    if (std::fabs(aspect - screen) > 0.01 * screen) return false; // not the main camera
    const auto jittered = neural_alias::jitter_projection(now.vp, sample, w, h);
    auto* dst = static_cast<uint8_t*>(bytes) + size_t(first) * 16;
    size = v.size();
    if (now.camera_relative) {
        // Only the witnessed current projection(s). Leave the previous camera,
        // depth reconstruction matrices and world origin as the game wrote them.
        StoreMatrix(dst, size, now.offset, now.layout, jittered);
        if (relative.vp_duplicate) StoreMatrix(dst, size, relative.vp_duplicate, now.layout, jittered);
    } else {
        na::camera::Matrix inv{};
        if (!na::camera::Invert(jittered, inv)) return false;
        StoreMatrix(dst, size, now.offset, now.layout, jittered);
        const int64_t io = static_cast<int64_t>(now.offset) + now.inverse_delta;
        if (!now.derived_inverse && io >= 0) StoreMatrix(dst, size, static_cast<uint64_t>(io), now.layout, inv);
    }
    std::lock_guard<ModelMutex> l(g_mu);
    ++g_stats.jitter_written;
    g_jitter_written = true;
    return true;
}

// ---------------------------------------------------------------- detours
// Constant-buffer binds of one stage (`base` = 0 for VS, kPsCbBase for PS).
void NoteCbs(Ctx* x, int base, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first, const UINT* num)
{
    if (!x) return;
    const uint64_t watched = g_taa_blocks.On() ? g_taa_blocks.Slots() : 0;
    for (UINT i = 0; i < n && start + i < static_cast<UINT>(kCbSlots); ++i) {
        const int s = base + static_cast<int>(start + i);
        const Id id = b ? IdOf(b[i]) : 0;
        const uint32_t from = b && first ? first[i] : 0, count = b && first && num ? num[i] : 0;
        if ((watched >> s & 1) && (x->cb[s] != id || x->cb_first[s] != from || x->cb_num[s] != count)) x->taa_looks.Changed();
        x->cb[s] = id;
        x->cb_first[s] = from;
        x->cb_num[s] = count;
    }
}
} // namespace provider11

} // namespace na::native11
