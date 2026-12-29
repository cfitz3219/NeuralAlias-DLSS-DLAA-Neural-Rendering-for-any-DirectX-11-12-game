// DLAA for DirectX 12 games: recording one frame's DLSS work, from the scene the game drew to the finished picture.
#include "core/picture_handover.hpp"
#include "core/asked_for.hpp"
#include "host_dx12/j2/live_dlaa_parts.hpp"
#include "host_dx12/j2/late_overlays12.hpp"

namespace na::j2 {

namespace {
// The team audit item 3: the game's original depth (SE5: format 19 read through view 21) and
// its R32_FLOAT snapshot are the same single-sample 32-bit plane-0 representation after the
// existing conversion. Switching between them must not rebuild the temporal working textures
// (and reset history); only genuinely different depth formats key the working set.
inline DXGI_FORMAT depth_working_key(DXGI_FORMAT f, uint32_t samples) {
    if (na::depth::IsDepth24(f)) return DXGI_FORMAT_R24G8_TYPELESS;
    return samples == 1 && na::depth::PlaneZeroCopiesToR32F(f) ? DXGI_FORMAT_R32_FLOAT : f;
}

// ---- Fold the shading ---------------------
// The game draws at full size with its scene shaded once per block (coarse shading, set on the
// scene's draws by na::observe::SetSceneCoarseShading). Here one pixel of every block is kept from
// colour, depth and motion, DLSS gets that smaller picture and writes the full-size one into the
// same output DLAA uses, so everything after DLSS is unchanged. Each folded mode has its own DLSS
// view (history); DLAA's view is never released by a mode change.
constexpr uint64_t kFoldViewId = kViewId + 0x10; // + mode

bool fold_init() { const bool ok = g_fold.pass.Init(g.device.Get(), kRing); g_fold.pass.Tag("dx12"); return ok; }

// The folded planes of one mode and the unseen output (fold/fold_pass.hpp).
bool fold_targets(na::fold::Mode m, uint32_t w, uint32_t h, DXGI_FORMAT color_format, uint32_t ow, uint32_t oh, DXGI_FORMAT out_format)
{
    return g_fold.pass.Targets(m, w, h, color_format, ow, oh, out_format);
}

void fold_done(ID3D12GraphicsCommandList* l, na::fold::Mode m) { g_fold.pass.Done(l, m); }
void fold_why(const char* text) { g_fold.st.Why("fold", text); }

// Retained for the standalone NIS test helper; the live slider uses NeuralAlias Sharpening only.
bool sharpen_record(ID3D12GraphicsCommandList* l, na::sharpness::Strength strength, DXGI_FORMAT fmt, ID3D12Resource* target, bool keep_alpha)
{
    return target && sharpen_dispatch(l, g.output.Get(), target, g.ow, g.oh, strength.total, fmt, g.slot, sharpen::Values::AsStored, keep_alpha, strength.color);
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
} // namespace

namespace dlaa12 {
bool record(ID3D12CommandList* const* lists, UINT scene, na_object_id depth_id, na_object_id color_id,
            ID3D12GraphicsCommandList** out_list, PendingHistory& pending, ID3D12GraphicsCommandList* inl,
            bool* touched, const SceneInput* saved, UINT prefix,
            na::j2::flow::Ticket* flow_ticket, bool flow_pair_ok, bool repeat_only)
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
    ComPtr<ID3D12Resource> color, depth;
    color.Attach(na::observe::AcquireResource(color_id));
    if (saved && saved->native_depth_snapshot) depth=saved->native_depth_snapshot;
    else depth.Attach(na::observe::AcquireResource(depth_id));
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
    if (game_aa) { reason(na::game_msaa::Why()); return false; }
    if (cd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        reason("The scene colour or depth is not a 2D texture.");
        return false;
    }
    // The subresources (mip + slice) the scene pass rendered into, from its views:
    // arrays and mip chains are fine, J2 works on exactly that one through its own copies.
    uint32_t csub = 0, dsub = 0;
    if (saved) { csub = saved->color_sub; dsub = saved->depth_sub; }
    if ((!saved && !na::observe::ListSceneSubresource(lists[scene], color_id, depth_id, &csub, &dsub)) || csub == 0xFFFFFFFFu || dsub == 0xFFFFFFFFu) {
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
    // I1.4: the Present-time source never touches the scene colour (DLSS reads the presented
    // picture), so its state at Present is not needed.
    const bool skip_color = saved && saved->at_present;
    const bool late_input = inl && saved && saved->late_input;
    const bool have_sc = late_input ? true : skip_color ? true : state_of(place_input ? na_object_id(place->input_id) : color_id, csub, &sc);
    bool have_sd = saved && saved->native_depth_snapshot ? (sd = D3D12_RESOURCE_STATE_COPY_DEST, true) :
        state_of(depth_id, dsub, &sd);
    // Never replace missing state provenance with a state learned on old frames.
    // Private completion bookkeeping must preserve the real carried state instead.
    if(have_sd && !pending.depth_source)pending.depth_source=4u;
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
    // Our copies' format. A picture the game made with an sRGB format holds the same stored values as its plain sibling,
    // and DLSS can write only the plain one: carried as stored, nothing is converted (the DX11 route's rule).
    const DXGI_FORMAT cf = na::color::ViewFormat(cd.Format);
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
    if (up.dest || up.resource) {
        if (up.resource) dest = up.resource;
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
            else if (na::color::ViewFormat(od.Format) != cf)
                refuse_upscale("The upscale destination's format differs from the scene colour (no conversion yet).");
            else if (dw < erw || dh < erh)
                refuse_upscale("The upscale destination is smaller than the render extent.");
            else {
                rw = erw; rh = erh; ow = dw; oh = dh; dsub_out = up.dest_sub;
            }
        }
    }
    if (dest && up.resource) sdest = up.state; // private: its state is ours
    else {
        if (dest && up.dest == color_id) refuse_upscale("The upscale destination is the scene colour itself.");
        // The destination may be untouched by the game until after J2's insertion: then the
        // state all submitted work left it in.
        if (dest && !state_of(up.dest, dsub_out, &sdest) && (up.require_delivery || !na::observe::KnownSubStateOnQueueNow(g.queue.Get(),up.dest, dsub_out, &sdest))) refuse_upscale("Waiting: the upscale destination's state is not established.");
    }
    if (up.require_delivery && !dest) {
        reason(g.stats.upscale_note[0] ? g.stats.upscale_note : "Waiting for a valid full-output DLSS destination.");
        return false;
    }
    const bool upscaling = dest != nullptr;
    // Projection window: this frame's scene was drawn into the top-left corner of the
    // scene colour/depth (J1 wrote the windowed camera). DLSS reads that corner and the
    // full-size output is written back into the scene colour exactly like DLAA.
    const bool windowed = !upscaling && g.jit.windowed && g.jit.frame == g.frame && g.win.last_frame == g.frame &&
                          g.jit.ew && g.jit.eh && g.jit.ew <= w && g.jit.eh <= h && w == g.win.w && h == g.win.h;
    // Render-small: the scene is the game's own (render-size) frame; DLSS runs at Present.
    const bool deferred = g_render_small.load(std::memory_order_relaxed) && na::present::Scaling() && !upscaling && !windowed;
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
        if (of != cf && of != g.out_format && !uav_store(of)) return taa_refuse(na::taa::RouteLedger::kNoSuchFormat);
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
    bool no_camera = missing_pose;
    const char* cannot_measure = !g.arbiter_ok ? "the motion pass is unavailable" : windowed ? "projection window" :
        // An upscaled frame whose small picture fills its own texture is measured on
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
        // A multisampled picture is resolved and written back through views of its own format, which has no plain sibling's.
        if (color_msaa && cf != typed(cd.Format)) { reason("This multisampled scene colour is stored with an sRGB format: not supported yet."); return false; }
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
        if (!texture(w, h, DXGI_FORMAT_R32_FLOAT, true, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g.depth32) ||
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
    double with_game[2] = {matrix_ours[0] + taa.held[0], matrix_ours[1] + taa.held[1]};
    if (taa.in_camera) injected = with_game;
    if (taa.other_camera && camera_use == 1 && !cannot_measure) no_camera = true; // camera/of-this-picture (core/temporal_aa.hpp MotionCamera)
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
    pending.selection_version = na::observe::LiveSelectionVersion();
    const bool same_epoch = g.eval_selection_version && g.eval_selection_version == pending.selection_version;
    const uint64_t max_gap = same_epoch ? diagnostics::kSameSceneGap : diagnostics::kSceneGap;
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
    // Per-frame motion limits over the whole step.
    auto lim = na::camera::CameraTracker::Limits::Over(g.submitted_frame && g.frame > g.submitted_frame ? g.frame - g.submitted_frame : 1, max_gap);
    lim.confirm_cuts = !world_camera.writes; // a verified scene-pose cut belongs to the current frame
    if (same_epoch && g.submitted_frame && g.frame > g.submitted_frame + diagnostics::kSceneGap && !tracker_restart) ++g.stats.gap_bridged;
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
    const bool camera_jump = !no_camera && na::handover::CameraJumpSpeaks(cam.jumped, camera_decision == CameraDecision::Measured,
                                                                          ranked_pair && g_ballot.withhold && !scene_changed);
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
    if ((measured || na::j2::flow::Enabled()) && g.color_in) {
        const auto picture = g.color_in->GetDesc();
        if (!na::j2::compute_flow::Warm(g.device.Get(), g.queue.Get(), static_cast<unsigned>(picture.Width), picture.Height)) {
            if (!viewport_measure) {
                ++g.stats.busy; reason("DLAA is getting ready (first-time set-up runs beside the game; the game keeps drawing)."); return false;
            }
            measured = flow_ready = false;
        }
    }
    // Not ready yet is not a failure. DLSS starts beside the game for a few seconds (dlss_on), and the passes that build
    // the motion arrive with it. A frame recorded meanwhile found no motion pass and was latched as "motion vectors could
    // not be built": DLAA then waited 5 s, and 15 more when DLSS was still starting at the second try. Asked here, once
    // the motion's working set has been asked for (above), so both are made side by side.
    if (!g.dlss_ready || !g.passes_made) {
        ++g.stats.busy; reason("DLAA is getting ready (DLSS is starting beside the game; the game keeps drawing)."); return false;
    }
    if (viewport) {
        cam.jitter_px_x = vx; cam.jitter_px_y = vy; cam.jitter_known = true;
    }
    const double ours_px[2] = {viewport ? double(vx) : matrix_ours[0], viewport ? double(vy) : matrix_ours[1]};
    if (taa.way != na::taa::Way::None) { // the picture's sample is both together, whatever the camera path took out of its matrix
        cam.jitter_px_x = ours_px[0] + taa.told(0); cam.jitter_px_y = ours_px[1] + taa.told(1); cam.jitter_known = true;
        // Where the two came out together, beside the place ours was chosen for.
        const auto& plan = g.vpj[g.frame % 8];
        // (A picture that comes out of the game's own pass has no shift of the game's left in it: it says nothing here.)
        if (viewport && viewport_sample_known && plan.frame == g.frame && plan.fills && taa.in_constants && !taa.resolved)
            taa12_landed(ours_px[0] - plan.x + taa.told(0) - plan.game[0], ours_px[1] - plan.y + taa.told(1) - plan.game[1]);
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
    const bool recover = na::asked::RepairsMayRun(settings::Get().referee_enabled.load(std::memory_order_relaxed) != 0, smear) && g.recovery_swapchain &&
        !upscaling && !deferred && !windowed && !repeat && !skip_color &&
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
    const auto base_quality = na::dlss::QualityForScale(rw, rh, ow, oh);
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
    const auto shown_quality = fold::ShownQuality(base_quality, g_fold.pass.hand.shown);
    if (tool != Tool::None && g.recovery.Configuration() != current_configuration(PresetFor(preset_setting, shown_quality,
            g_fold.pass.hand.shown != fold::Mode::Off ? PresetRoute::Fold : PresetRoute::InFrame)))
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
        else if (!cam.cut_deferred) g.cam_u1 = taa.in_camera ? na::camera::UnjitterViewProjection(vp, taa.held[0], taa.held[1], rw, rh) : vp;
        g.cam_f1 = g.frame; g.cam_rev = reversed;
    }
    pending.cut = cam.camera_cut && !measured;
    camera_trust::NoteLens(na::j2::compute_flow::CameraLane::Dx12, no_camera || held ? 0 : cam.fov_y, !measured, g.frame);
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
    // An upscaled frame (the game's own smaller scene) is measured on its own small picture, exactly as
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
    if (!inl && (FAILED(s.alloc->Reset()) || FAILED(s.list->Reset(s.alloc.Get(), nullptr)))) { reason("Could not reset the DLAA command list."); return false; }
    // Our own list starts a new recording here. The game's lists tell the recording tracker so
    // through the Reset hook; ours do not pass through it, so the slot's list kept the token of its
    // previous use, and from the second time round the ring (frame 7) the measuring pass refused
    // it as "already belongs to this executable recording" (the R4, 2026-11-16, shown by
    // applying and removing exactly this line). Never for a game-owned inline recording.
    if (!inl) na::recordings::Reset(s.list.Get());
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
    if (g.world_kept.frame == g.frame && g.world_kept.depth == depth_id && g.world_kept.sub == dsub) {
        add(b, g.depth32.Get(), NPSR, UAV);
        flush(l, b);
        g.world_depth.Run(l, g.depth32.Get(), reversed, g.slot, kRing);
        b.push_back(uav_barrier(g.depth32.Get()));
        add(b, g.depth32.Get(), UAV, NPSR);
        flush(l, b);
        g.world_kept.frame = 0;
    }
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
            frame.rank_camera = ranked_pair && (frame.verify_stillness || na::camera::scene::LookNow(g.frame, g_ballot.withhold));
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
            bool nvidia_measured = false; // this pair's vectors are NVIDIA's (the engine ladder judges only what it chose)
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
                        nvidia_measured = true;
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
                if (na::j2::flow::TakeGrid(*flow_ticket, &nv, l)) { nvidia_measured = true; frame.engine_grid = nv.grid; frame.engine_block = nv.block; frame.engine_scale = nv.scale; }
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
                // The line names the shading blocks, so a change of level writes it again (see the DX11 twin).
                static uint32_t last_blocks = 0;
                const uint32_t blocks = (static_cast<uint32_t>(frame.block_x) << 16) | static_cast<uint32_t>(frame.block_y);
                if ((why != last_why || (!why[0] && blocks != last_blocks)) && (!last_change || g.frame >= last_change + 120 || !last_why)) {
                    last_why = why; last_change = g.frame; last_blocks = blocks;
                    if (!why[0]) na::eventlog::Emit("flow_engine", "api=dx12 measured motion: NVIDIA optical flow supplies the vectors (picture shaded in blocks of %ux%u)",
                                                    static_cast<unsigned>(frame.block_x), static_cast<unsigned>(frame.block_y));
                    else if (fsr) na::eventlog::Emit("flow_engine", "api=dx12 FSR selects AMD optical flow for measured motion");
                    else na::eventlog::Emit("flow_engine", "measured motion: AMD optical flow supplies the vectors, because %s (%s)", why, na::j2::flow::GetStats().reason);
                }
            }
            na::flow_pairs::Frame("dx12");
            na::flow_ladder::Frame(true, nvidia_measured);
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
            static const uint32_t kWideFormats[] = {DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT};
            na_object_id ids[8] = {};
    if(t_ic) t_ic->mark(kIcTextures);
            uint32_t found_n = na::observe::FindTextures(kMotionFormats, uint32_t(std::size(kMotionFormats)), w, h, ids, 6);
            // The ones the game's temporal pass reads come first, read as that pass reads them (as on DX11). Their identity
            // is their place in that pass: a game may write two in turn, and what one's values mean holds for the other.
            uint32_t view_formats[8] = {};
            uint64_t seats[8] = {};
            {
                std::lock_guard<std::mutex> tl(g_taa12.m);
                const bool of_now = g_taa12.motion_frame == g.frame || (!g_taa12.motion_turns && g_taa12.motion_frame + 2 > g.frame);
                // At 32 bits most are our own (measured motion, what is left of it, the last sum): taken for the game's, they would
                // feed on themselves. Only one the game's pass reads counts.
                na_object_id wide[32] = {};
                const uint32_t wide_n = of_now ? na::observe::FindTextures(kWideFormats, uint32_t(std::size(kWideFormats)), w, h, wide, 32) : 0;
                for (uint32_t i = 0; i < wide_n && found_n < std::size(ids); ++i)
                    if (std::any_of(std::begin(g_taa12.motion), std::end(g_taa12.motion), [&](const auto& m) { return m.id && m.id == uint64_t(wide[i]); })) ids[found_n++] = wide[i];
                uint32_t first = 0;
                for (uint32_t k = 0; of_now && k < std::size(g_taa12.motion); ++k)
                    for (uint32_t i = first; g_taa12.motion[k].id && i < found_n; ++i) {
                        if (uint64_t(ids[i]) != g_taa12.motion[k].id) continue;
                        std::swap(ids[first], ids[i]);
                        view_formats[first] = g_taa12.motion[k].view_format;
                        seats[first] = (uint64_t(1) << 63) | (uint64_t(k) << 61) | (uint64_t(view_formats[first]) << 48) | (uint64_t(w) << 24) | h;
                        ++first;
                        break;
                    }
            }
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
                cands[nc].id = seats[i] ? seats[i] : uint64_t(ids[i]);
                cands[nc].view_format = static_cast<DXGI_FORMAT>(view_formats[i]);
                ++nc;
            }
            g.game_motion.SetForce(smear_mode() == 5);
            const auto permit = na::referee_ledger::Permission(na::referee::Control::GameMotion, 1);
            // Its values lead to the picture right before this one: after a picture without DLSS they are not DLSS's pair.
            const bool next_picture = g.game_motion_frame && g.game_motion_frame + 1 == g.frame;
            // The blocks the scene is shaded in, as for the measured motion above.
            const auto shaded = fold_frame_mode() != na::fold::Mode::Off && g_fold.rate_set != 0 && g.frame > g_fold.rate_frame ? na::fold::BlockFor(fold_frame_mode()) : na::fold::Block{1, 1};
            const auto gm = g.game_motion.Record(l, g.slot, cands, nc, g.color_in.Get(), rw, rh, hist_reset || !next_picture, g.frame, g.game_motion_used, permit, in.jitter_current_px, shaded.x, shaded.y);
            g.game_motion_frame = g.frame;
            if (gm.motion && next_picture) { // the game's own vectors come before a measured field, and keep their own label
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
                if (used != g.game_motion_used) na::sharpness::Doubt(); // DLAA's picture gets sharper or softer with it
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
        if (g.replay_ok && !unstable_viewport && !(saved && saved->at_present)) {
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
                                            na::handover::ReplayStartsOver(hist_reset, measured_no_pair, measured_cut) || in_tier1_fed ||
                                            depth_msaa || !vpj_mode() || (g.jitter_on && !sample_known), viewport_jitter, &learn,
                                            raster_border, !inl, held_px, g.frame);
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
        na::sharpness::g_used.store(na::sharpness::kUnknown, std::memory_order_relaxed);
        if (!skip_color && !late_input) addsub(b, color.Get(), csub, color_source, sc);
        add(b, g.motion.Get(), NPSR, UAV);
        if (place) taa12_deliver(l, b, *place, g.color_in.Get(), NPSR); // the picture as drawn: DLSS smooths it at Present
        flush(l, b);
        if (!inl && FAILED(l->Close())) { reason("Render-small: could not close the depth and motion list."); g.latched = true; note_retryable_latch("the render-small depth and motion list was rejected"); return false; }
        const bool carry = g.def.valid && g.def.reset; // a reset whose frame never reached DLSS still applies
        if (g.def.valid && g.def.frame != g.frame) { // not shown yet, perhaps: kept by its number (present_upscale asks for it)
            g.def_before = g.def;
            g.def_before.scene_color = g.def_before.flow_residual = g.def_before.flow_valid = g.def_before.flow_mask = nullptr;
            g.def_before.flow_ran = false; // for the evidence only; the next picture writes into them
        }
        g.def.valid = true;
        g.def.frame = g.frame;
        ++g.def.count;
        // With the game's own TAA running, the finished picture has the game's shift resolved already.
        g.def.jx = static_cast<float>(cam.jitter_px_x - (place ? 0.0 : taa.told(0)));
        g.def.jy = static_cast<float>(cam.jitter_px_y - (place ? 0.0 : taa.told(1)));
        // The smaller window measures its motion like DLAA when the frame has no camera (or the pictures contradict
        // it), so the resets of a measured pair apply here too: its first picture, and a cut the pictures show.
        if (measured_no_pair) { ++g.stats.measured_no_pair; g.stats.measured_last_no_pair = pending.compute_flow.no_pair; }
        if (measured_cut) ++g.stats.measured_cut_resets;
        g.def.reset = hist_reset || measured_no_pair || measured_cut || carry;
        g.def.carried = carry && !(hist_reset || measured_no_pair || measured_cut);
        if (hist_reset) g.def.why = restart_why;
        else if (measured_cut) g.def.why = RestartWhy::SceneCut;
        else if (measured_no_pair) g.def.why = RestartWhy::NoPair;
        else if (!carry) g.def.why = RestartWhy::Unsaid;
        g.def.camera_valid = !no_camera;
        pending.reset = g.def.reset; // the measuring stage counts a restart as answered from this frame on
        g.def.reversed = reversed;
        g.def.w = w; g.def.h = h;
        g.def.vp_cur = cam.view_proj_current_row; g.def.vp_prev = cam.view_proj_previous_row; g.def.inv_cur = cam.inv_view_proj_current_row;
        g.def.eye = cam.position; g.def.forward = cam.forward;
        g.def.camera_source = pending.camera_source; g.def.camera_age = pending.camera_age;
        g.def.selection_version = pending.selection_version;
        g.def.tracker_restart = tracker_restart; g.def.cut_reason = cam.cut_reason;
        g.def.camera_jump = camera_jump;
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
    g.def.reversed = reversed; // kept for the smaller window: DLSS for a new size is made before that size has its first depth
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
        const Mode asked = na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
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
        const auto step = g_fold.pass.hand.Begin(asked, !why, ready);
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
    na::memory_watch::Tick(g.device.Get()); // the card's memory budget, once a second (diag/memory_watch.hpp)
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
    const auto sharpen_strength = debug_shown || smear == 3 ? na::sharpness::Strength{} // VARIANT: sharpening/in-the-place-of-the-games-taa (native_d3d11/live_dlaa.cpp)
        : na::sharpness::Of(na::settings::Get().j2_sharpness.load(std::memory_order_relaxed), tool == Tool::Sharpen);
    na::sharpness::g_used.store(debug_shown || smear >= 0 || tool == Tool::Sharpen ? na::sharpness::kUnknown : sharpen_strength.total, std::memory_order_relaxed);
    const bool sharpen_keeps_alpha = fsr && sharpen_strength.total && !windowed && !skip_color && of == cf &&
        sharpen::CanKeepAlpha(g.device.Get(), g_sharpen, 2 * kRing, g.color_in.Get(), g.ow, g.oh, cf);
    if (sharpen_keeps_alpha) e.keep_scene_alpha = false;
    na::level_change::BeforeFrame(g.queue.Get(), g.device.Get(), {e.view_id, static_cast<uint32_t>(e.quality), e.out_w, e.out_h}, "dx12");
    e.load_beside = true;
    const bool evaluated = na::dlss::Evaluate(l, e, &history_reset);
    const bool loading = !evaluated && na::dlss::Loading(); // left as the game drew it, the feature is being made beside the game
    if (loading) na::game_msaa::StillLoading();
    if (inl) na::gputime::End(l);
    {   // One DLSS feature at a time (the fold block above): the view the old mode used is released on the
        // frame the new one is shown, and the next mode's feature is started now, right after this Evaluate.
        if (g_fold.release_view_after) { na::dlss::ReleaseView(g_fold.release_view_after); g_fold.release_view_after = 0; }
        // (DLSS <-> FSR 3.1 being switched, or a model still loading, refuses frames for a moment: not the level's fault.)
        if (evaluated) g_fold.pass.hand.EvaluationSucceeded();
        else if (fold_shown != na::fold::Mode::Off && !loading && !na::dlss::Resting() && !na::dlss::UpscalerSwitchPending()) {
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
    if (!evaluated || e.reset) na::sharpness::Doubt();
    pending.reset = e.reset;
    // The Referee's account: once for every frame DLSS was given with a restart. One the route gave no reason
    // for is DLSS's own working set made anew (its first frame, a level, a size, DLSS | FSR 3.1).
    if (evaluated && e.reset) na::history::StartedOver({na::nr::FrameSource::Dx12, g.frame}, restart_why);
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
        fin.camera_near = e.camera_near; fin.camera_far = e.camera_far;
        fin.vertical_fov = e.vertical_fov; fin.infinite_depth = e.infinite_depth;
        fin.camera_free = true;
        if (measured && pending.compute_flow.pair)
            fin.cut_word = [cut = na::j2::compute_flow::CutShowOf(pending.compute_flow)](ID3D12GraphicsCommandList* list, ID3D12Resource* into) {
                return na::j2::compute_flow::RecordCutWord(list, cut, into);
            };
        fin.camera_jump = camera_jump;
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
    // What moves and was told to stand still (cloth in the wind) keeps its detail (core/unseen_motion.hpp).
    if (!upscaling && !taa_scales && smear < 0 && evaluated && fold_shown == na::fold::Mode::Off && e.render_w == e.out_w && e.render_h == e.out_h &&
        !debug_shown && tool == Tool::None) {
        b.push_back(uav_barrier(g.output.Get()));
        flush(l, b);
        unseen::Record({g.device.Get(), l, e.color, e.motion, g.output.Get(), e.mv_scale_x, e.mv_scale_y, e.jitter_x, e.jitter_y,
                        e.out_w, e.out_h, g.frame, e.hdr, e.reset, g.slot, kRing, "dx12"});
    }
    if (t_ic) t_ic->mark(kIcFinish);
    if (!evaluated && !loading) ++g.stats.dlss_failed;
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
        } else if (sharpen_strength.total) {
            b.push_back(uav_barrier(g.output.Get()));
            add(b, g.output.Get(), UAV, NPSR);
            if (sharpen_keeps_alpha) add(b, g.color_in.Get(), NPSR, UAV);
            flush(l, b);
            ID3D12Resource* const sharpened = sharpen_keeps_alpha ? g.color_in.Get() : g.sharp.Get();
            if (sharpen_record(l, sharpen_strength, of, sharpened, sharpen_keeps_alpha)) {
                recorded(Tool::Sharpen);
                result = sharpened;
                ++g.stats.sharpened_frames;
            } else na::sharpness::Doubt();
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
        late_overlays12::HandedOver(l, nullptr, 0, {});
    } else if (evaluated && place) {
        late_overlays12::HandedOver(l, nullptr, 0, {});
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
        // VARIANT: overlays/drawn-after-dlss: the pieces the game laid over its scene go over this result.
        flush(l, b);
        const auto cd_now = color->GetDesc();
        late_overlays12::HandedOver(l, inl ? nullptr : lists, inl ? 0u : scene + 1u,
            {color.Get(), color_id, sc, depth.Get(), depth_id, sd, !color_msaa && !windowed && !late_input && !dsub && cd_now.MipLevels == 1 && cd_now.DepthOrArraySize == 1 && w == cd_now.Width && h == cd_now.Height});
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
        std::snprintf(why, sizeof why, "%s%s", loading ? "" : "DLSS refused the frame: ", na::dlss::GetStats().reason[0] ? na::dlss::GetStats().reason : "no reason given.");
        reason(why);
        return false; // nothing useful to submit; retried next frame
    }
    if (inl && !place && vpj_mode() && !upscaling && !windowed && !deferred && !skip_color &&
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
    pending.folded = fold_shown != na::fold::Mode::Off;
    *out_list = l;
    return true;
}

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
                saved.judged = true; // a refusal counts too (camera_interloper.hpp)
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
} // namespace dlaa12

} // namespace na::j2
