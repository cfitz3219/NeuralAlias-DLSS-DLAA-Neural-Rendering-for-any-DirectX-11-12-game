// Watching DirectX 11 games: handing scene, depth and camera to DLAA at the right moment of the frame.
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace {
uint64_t g_last_lit_generation = 0;
uint64_t g_stream = 0;                    // SceneFrame::stream; bumps when any input object changes
uint64_t g_stream_key[4] = {};            // colour and depth lifetime ids, camera buffer id and its lifetime id (0 = untagged)
uint64_t g_scene_key[2] = {};             // colour and depth lifetime ids

// VARIANT: camera11/held
// The last camera delivered, kept so a frame or two on which the game's camera could not be read
// still gets DLAA with that camera instead of a gap (a gap resets the temporal history, which shows
// as a flash of the unprocessed picture). The DX12 host holds its camera the same way.
constexpr uint64_t kHoldFrames = 3;

Selection g_last_selection;
void OneSampleWhole(Ctx* x, ID3D11Resource* r); // referee/one-sample, below

// The hand-over left the finished picture in every sample of `r`: the read that caused it copies nothing.
void OneSampleWhole(Ctx* x, ID3D11Resource* r)
{
    OneSampleCounted(x); // the hand-over's own passes
    if (!centred::TakeWhole(r) || !x || !g_one_any.load(std::memory_order_acquire)) return;
    const Id id = IdOf(r);
    if (std::find(x->one_even.begin(), x->one_even.end(), id) == x->one_even.end()) x->one_even.push_back(id);
}
} // namespace

namespace provider11 {
void Fire(ID3D11DeviceContext* immediate, std::unique_lock<ModelMutex>& lk, Boundary boundary, bool verified_reader,
          ID3D11Resource* lit_color, ViewUse lit_view, uint64_t lit_proof, ScaledReaderFacts scaled)
{
    g_fires.fetch_add(1, std::memory_order_relaxed);
    diag::handover::Scope split; // log only: where this call's time goes (diag/handover_split.hpp)
    // Log only: the hand-over's share of the draw parts, and what it is to take off the bind that set it off.
    struct InDraw {
        const uint64_t t0 = g_time_frame.load(std::memory_order_relaxed) ? __rdtsc() : 0;
        ~InDraw()
        {
            if (!t0) return;
            const uint64_t all = __rdtsc() - t0;
            t_call_aside += all;
            if (t_draw_hook == DrawHook::Timed) g_tsc_part_handover.fetch_add(Weighed(all), std::memory_order_relaxed);
        }
    } in_draw;
    // VARIANT: overlays/drawn-after-dlss: whatever comes of the hand-over, the pieces kept out of it are laid over the
    // scene when it ends, before the draw or read that set it off.
    struct LayOn {
        ID3D11DeviceContext* c;
        const bool ordinary;
        ~LayOn()
        {
            late_overlays::HandedOver(ordinary && g_frame_delivered);
            if (!late_overlays::Open() || !c) return;
            Inside own;
            if (auto it = g_ctx.find(c); it != g_ctx.end() && it->second->coarse_rate) CoarseApply(c, it->second.get(), 0);
            late_overlays::Compose(c);
        }
    } lay_on{immediate, !lit_color && !TaaHoldsHandover()};
    ++g_stats.fired;
    SetSceneHanded(true); // whatever the outcome below, the game's scene draws for this frame are over
    if (g_split.split.Active() && immediate) SplitMark(immediate, gpu_split::Part::Ours);
    g_split.handed = true;
    if (!g_cb) return SetReason("No consumer is attached.");
    if (g_model.Current().screen_region && !verified_reader)
        return SetReason("Waiting for the active scene rectangle to reach the screen.");
    // CameraNow may learn the camera for this very callback.
    const Selection& sel = g_model.Current();
    if (boundary == Boundary::BeforeHud && IdOf(g_color_ref.Get()) != sel.color && immediate) {
        // A picture drawn straight onto the screen is not held between frames (see OnPresent). The
        // draw about to happen is into the picture, so the context has it bound: take it from there.
        if (auto held = g_ctx.find(immediate); held != g_ctx.end()) ReleaseWorldBinding(immediate, held->second.get());
        Inside in;
        ComPtr<ID3D11RenderTargetView> bound;
        immediate->OMGetRenderTargets(1, &bound, nullptr);
        ComPtr<ID3D11Resource> picture;
        if (bound) bound->GetResource(&picture);
        if (picture && IdOf(picture.Get()) == sel.color) g_color_ref = picture;
    }
    if ((!lit_color && (!g_color_ref || IdOf(g_color_ref.Get()) != sel.color)) || !g_depth_ref || IdOf(g_depth_ref.Get()) != sel.depth) {
        ++g_stats.missed;
        return SetReason("The scene colour or depth is not held from a live game view yet.");
    }
    CameraPick cam;
    const CameraUpload* upload = nullptr;
    uint64_t version = 0;
    PoseCheck pose_check = PoseCheck::NoPacket;
    std::optional<CameraFacts::RelativePose> split_pose;
    // VARIANT: camera/optional
    // A camera is looked for exactly as before unless the host said never to (Off). What changes is
    // what a frame without one means: Required, a miss (as before); Optional and Off, the frame is
    // handed over all the same with camera_known = false, and nothing below reads a camera.
    const auto use = CameraTracking() ? CameraSetting() : CameraUse::Off;
    bool found = false;
    if (use != CameraUse::Off) {
        found = CameraNow(&cam, &upload, &version, pose_check, split_pose);
        CountPoseCheck(pose_check);
    }
    g_frame_fired = true;
    g_frame_found = found;
    g_frame_no_bytes = use != CameraUse::Off && !found && pose_check == PoseCheck::NoPacket;
    bool held = false;
    bool have_camera = found;
    if (use == CameraUse::Off) {
        g_held.valid = false;
        ++g_stats.camera_off;
    } else if (!found) {
        DiagnoseCameraMiss();
        // At most kHoldFrames in a row, and only for the same scene textures.
        if (!g_held.valid || g_frame <= g_held.frame || g_frame - g_held.frame > kHoldFrames ||
            g_held.color != sel.color || g_held.depth != sel.depth ||
            !HeldCameraUnreadable(g_held.cb, g_held.slot)) {
            g_held.valid = false;
            ++g_stats.camera_missing;
            if (use == CameraUse::Required)
                return SetReason("No supported camera was found in the scene's constant buffers.");
            ++g_stats.camera_absent; // handed over without one
        } else {
            held = true;
            have_camera = true;
            ++g_stats.camera_held;
            cam = g_held.cam;
            upload = &g_held.upload;
            version = g_held.version;
            split_pose = g_held.split;
            // The learned place stays learned: the next frame re-reads it first.
            g_camera = cam;
            g_model.SetCamera(g_held.cb, g_held.slot);
            g_camera_first = g_held.first;
            g_camera_num = g_held.num;
        }
    } else {
        ++g_stats.camera_found;
    }
    if (split_pose) ++g_stats.pose_split;
    const Selection cam_sel = g_model.Current(); // CameraNow may have just chosen (or changed) the camera buffer
    if (have_camera) {
        // WHY log: one line whenever the kind of camera in use changes (which rule, which place in
        // the block, with or without a position), so a run that alternates between cameras shows it.
        static uint64_t last_signature = ~uint64_t{0};
        static uint32_t logged = 0;
        const bool relative = camera::IsCameraRelative(cam.vp);
        const uint64_t signature = (uint64_t(static_cast<int>(pose_check)) << 48) ^ (uint64_t(cam.offset) << 8) ^
                                   (uint64_t(cam_sel.camera_slot + 1) << 2) ^ (relative ? 2u : 0u) ^ (held ? 1u : 0u);
        if (signature != last_signature && logged < 2000) {
            last_signature = signature;
            ++logged;
            camera::VpGeometry geo{};
            camera::DecomposeViewProjection(cam.vp, geo);
            na::eventlog::Emit("native11_pick",
                               "frame=%llu rule=%d held=%d slot=%d first=%u count=%u offset=%llu relative=%d position=%.1f,%.1f,%.1f exact=%d",
                               static_cast<unsigned long long>(g_frame), static_cast<int>(pose_check), held ? 1 : 0,
                               cam_sel.camera_slot, g_camera_first, g_camera_num, static_cast<unsigned long long>(cam.offset),
                               relative ? 1 : 0, geo.position[0], geo.position[1], geo.position[2],
                               upload->windowed && upload->first_constant == g_camera_first ? 1 : 0);
        }
    }
    if (have_camera && !held) {
        g_held.valid = true;
        g_held.cam = cam;
        g_held.upload = *upload;
        g_held.version = version;
        g_held.split = split_pose;
        g_held.cb = cam_sel.camera_cb;
        g_held.slot = cam_sel.camera_slot;
        g_held.first = g_camera_first;
        g_held.num = g_camera_num;
        g_held.color = sel.color;
        g_held.depth = sel.depth;
        g_held.frame = g_frame;
    }
    SceneFrame f;
    f.presentation_source = g_swap;
    f.frame = g_frame;
    const auto texture = [](TextureFacts& t, ID3D11Resource* r, const ResourceInfo& info, const ViewUse& view) {
        const float vx = g_scene_vp_x, vy = g_scene_vp_y, vw = g_scene_vp_w, vh = g_scene_vp_h;
        t.resource = IdOf(r);
        {
            Inside in;
            t.incarnation = IncarnationOf(r);
        }
        t.d3d11_resource = r;
        t.width = info.width;
        t.height = info.height;
        t.format = info.format;
        t.samples = info.samples;
        t.view_format = view.format ? view.format : info.format;
        t.mip = view.mip;
        t.array_slice = view.slice;
        const uint32_t mw = std::max(1u, info.width >> view.mip), mh = std::max(1u, info.height >> view.mip);
        t.active_x = vx > 0.f ? std::min(mw - 1, static_cast<uint32_t>(vx + 0.5f)) : 0;
        t.active_y = vy > 0.f ? std::min(mh - 1, static_cast<uint32_t>(vy + 0.5f)) : 0;
        t.active_w = vw >= 1.f ? std::min(mw - t.active_x, static_cast<uint32_t>(vw + 0.5f)) : mw - t.active_x;
        t.active_h = vh >= 1.f ? std::min(mh - t.active_y, static_cast<uint32_t>(vh + 0.5f)) : mh - t.active_y;
    };
    // Our own references for the callback's duration (nothing another thread does can free them).
    const ComPtr<ID3D11Resource> color(lit_color ? lit_color : g_color_ref.Get()), depth = g_depth_ref;
    texture(f.color, color.Get(), sel.color_info, lit_color ? lit_view : g_color_view);
    texture(f.depth, depth.Get(), sel.depth_info, g_depth_view);
    f.world_depth = KeptWorldDepth();
    {
        // VARIANT: depth/direction-from-depth-writes
        // Which end of the depth is near. The evidence of the depth's own writes is weighed on every
        // frame; a frame with a camera keeps the camera's answer (as before), a frame without one
        // uses what the writes have proven, and is not handed over while nothing is proven.
        DepthVerdict verdict = DepthVerdict::NoWrites;
        const DepthCompare proven = g_depth_dir.Decide(f.depth.incarnation, &verdict);
        const DepthEvidence& ev = g_depth_dir.Last();
        {
            // WHY log: one line whenever the answer or the reason for it changes, with the evidence.
            static uint64_t last_signature = ~uint64_t{0};
            static uint32_t logged = 0;
            const uint64_t signature = (f.depth.incarnation << 8) ^ (uint64_t(static_cast<int>(proven)) << 4) ^
                                       uint64_t(static_cast<int>(verdict)) ^ (have_camera ? 0x80u : 0u) ^
                                       (have_camera && cam.reversed ? 0x40u : 0u);
            if (signature != last_signature && logged < 400) {
                last_signature = signature;
                ++logged;
                na::eventlog::Emit("native11_depth",
                                   "frame=%llu direction=%s verdict=%s writes{near_is_less=%u near_is_greater=%u equal=%u other=%u} "
                                   "clears=%u clear=%.6g clear_mixed=%d flips=%llu camera=%s",
                                   static_cast<unsigned long long>(g_frame),
                                   proven == DepthCompare::NearIsLess ? "near_is_less" : proven == DepthCompare::NearIsGreater ? "near_is_greater" : "unproven",
                                   DepthVerdictName(verdict), ev.less, ev.greater, ev.equal, ev.other, ev.clears, ev.clear,
                                   ev.clear_mixed ? 1 : 0, static_cast<unsigned long long>(g_depth_dir.Flips()),
                                   !have_camera ? "none" : cam.reversed ? "says_near_is_greater" : "says_near_is_less");
            }
        }
        if (have_camera) {
            f.reversed_depth = cam.reversed;
            if (proven != DepthCompare::None && (proven == DepthCompare::NearIsGreater) != cam.reversed)
                ++g_stats.depth_camera_disagrees;
        } else if (proven == DepthCompare::None) {
            ++g_stats.depth_unproven;
            ++g_stats.missed;
            static char why[192];
            std::snprintf(why, sizeof why,
                          "No camera, and the depth direction is not proven yet from the scene's own depth writes (%s: %u and %u writing draws either way, %u clears).",
                          DepthVerdictName(verdict), ev.less, ev.greater, ev.clears);
            return SetReason(why);
        } else {
            f.reversed_depth = proven == DepthCompare::NearIsGreater;
        }
    }
    f.camera_known = have_camera;
    std::vector<uint8_t> camera_bytes; // the callback runs without g_mu
    if (have_camera) {
        camera_bytes = *upload->bytes;
        f.camera.buffer = cam_sel.camera_cb;
        f.camera.vs_slot = cam_sel.camera_slot >= 0 && cam_sel.camera_slot < kPsCbBase ? cam_sel.camera_slot : -1;
        f.camera.ps_slot = cam_sel.camera_slot >= kPsCbBase ? cam_sel.camera_slot - kPsCbBase : -1;
        f.camera.first_constant = g_camera_first;
        f.camera.held = held;
        f.camera.num_constants = g_camera_num;
        f.camera.version = version;
        f.camera.bytes_first_constant = upload->first_constant;
        f.camera.split_pose = split_pose;
        if (cam.derived_inverse) f.camera.no_inverse_pose = cam.vp;
        else if (!cam.camera_relative && !split_pose && g_vpj_route.load(std::memory_order_relaxed) && use == CameraUse::Optional) {
            f.camera.paired_pose = cam.vp;
            f.camera.paired_offset = cam.offset;
            f.camera.withhold_pair = !held && cam.withhold && g_rank_scene.load(std::memory_order_relaxed);
        }
        f.camera.bytes = camera_bytes.data();
        f.camera.size = static_cast<uint32_t>(camera_bytes.size());
    }
    const bool vpj_route = g_vpj_route.load(std::memory_order_relaxed);
    const auto& raster = g_vpj_executed.Result();
    if (vpj_route && (raster.mixed_translation || raster.mixed_border)) ++g_vpj_mixed_frames;
    // The raster sample is a fact about how the scene was drawn. Only the matrix route needs a camera
    // (it writes the sample into one); the viewport route never does.
    f.raster.viewport = vpj_route;
    f.raster.shader_depth_aligned = vpj_route && g_vpj_frame_shader_depth != 0;
    f.raster.still_meshes_moved = vpj_route ? g_vpj_frame_still_moved : 0;
    f.raster.qualified = vpj_route || (have_camera && f.camera.vs_slot >= 0 && cam.raster_jitter_qualified);
    f.raster.border = vpj_route ? raster.border : 0.f;
    f.raster.mixed_translation = vpj_route && raster.mixed_translation;
    f.raster.applied = vpj_route ? raster.packed != 0 : (f.raster.qualified && g_jitter_written);
    if (vpj_route) {
        static_assert(sizeof(f.raster.jitter_px) == sizeof(raster.packed));
        std::memcpy(f.raster.jitter_px, &raster.packed, sizeof(f.raster.jitter_px));
        std::memcpy(f.raster.viewport_px, f.raster.jitter_px, sizeof(f.raster.viewport_px));
    } else if (f.raster.applied) {
        f.raster.jitter_px[0] = f.raster.camera_px[0] = static_cast<float>(g_jitter.x_pixels);
        f.raster.jitter_px[1] = f.raster.camera_px[1] = static_cast<float>(g_jitter.y_pixels);
        f.raster.in_positions = true;
    }
    // The same facts where the camera's readers have always found them.
    f.camera.raster_jitter_qualified = f.raster.qualified;
    f.camera.viewport_jitter = f.raster.viewport;
    f.camera.viewport_border = f.raster.border;
    f.camera.jitter_applied = f.raster.applied;
    std::memcpy(f.camera.jitter_px, f.raster.jitter_px, sizeof(f.camera.jitter_px));
    if (!lit_color && immediate) TaaSceneBoxes(immediate, color.Get(), f.color, f.raster);
    // DLAA with the game's own TAA (TaaAtFire). In or over the pass's place, a frame that cannot take it hands nothing
    // over: the game's own pass runs on its own picture, exactly as the game draws it.
    TaaPlace* const taa_place = t_taa_place;
    const char* const taa_why = lit_color ? "the scene picture is a lighting picture" : TaaAtFire(f, have_camera ? &cam : nullptr, held);
    if (taa_why && TaaHoldsHandover()) {
        g_taa_ledger.Refused(g_taa_frame + 1, taa_why);
        static char taa_reason[240];
        std::snprintf(taa_reason, sizeof taa_reason, "The game's own TAA runs this frame: %s.", taa_why);
        return SetReason(taa_reason);
    }
    ComPtr<ID3D11Resource> game_motion; // alive for the callback
    if (!lit_color) TaaGiveMotion(f, game_motion);
    {
        // WHY log: what the consumer is told the jitter was, beside what the scene draws carried.
        // The first frames of a session, then a burst of sixteen about every ten seconds, so one
        // whole jitter cycle is on record each time.
        // After the first 1,500 lines, one a minute for the rest of the run (owed 2026-11-27: the 0f63301 run's
        // detail stopped at 19:55, three and a half hours before the end).
        static uint32_t logged = 0;
        static uint64_t burst_tick = 0, burst_left = 48, late_tick = 0;
        const uint64_t now = GetTickCount64();
        if (!burst_left && now - burst_tick >= 10000) burst_left = 16;
        const bool late = logged >= 1500 && now - late_tick >= 60000;
        if (((burst_left && logged < 1500) || late) && (f.camera.jitter_applied || vpj_route)) {
            if (late) late_tick = now;
            else if (!--burst_left) burst_tick = now;
            ++logged;
            float shift[2]{};
            std::memcpy(shift, &raster.packed, sizeof shift);
            na::eventlog::Emit("native11_jitter",
                               "frame=%llu route=%s told_px=%.4f,%.4f viewport_shift_px=%.4f,%.4f applied=%d shifted_draws=%u "
                               "unshifted_colour_draws=%u scene_draws=%u held=%d scene=%.0fx%.0f depth=%ux%u "
                               "shifted_vertices=%llu still_meshes{draws=%u untested=%u vertices=%llu} aligned_shader_depth_draws=%u "
                               "referee_still_meshes{asked=%d moved_draws=%u} variant=%s overlays_moved=%u "
                               "still_by{deferred=%u other_target=%u own_viewport=%u rule_off=%u stationary_source=%u tested_or_other=%u} small_overlays_moved_in_all=%llu",
                               static_cast<unsigned long long>(g_frame), vpj_route ? "viewport" : "matrix",
                               f.camera.jitter_px[0], f.camera.jitter_px[1], shift[0], shift[1], f.camera.jitter_applied ? 1 : 0,
                               g_vpj_frame_draws, g_vpj_frame_unshifted, g_model.SceneDrawsThisFrame(), held ? 1 : 0,
                               g_scene_vp_w, g_scene_vp_h, g_sel_depth_w.load(std::memory_order_relaxed),
                               g_sel_depth_h.load(std::memory_order_relaxed),
                               static_cast<unsigned long long>(g_vpj_frame_shifted_vertices), g_vpj_frame_still_meshes,
                               g_vpj_frame_still_untested, static_cast<unsigned long long>(g_vpj_frame_still_vertices),
                               g_vpj_frame_shader_depth, g_vpj_still_asked.load(std::memory_order_relaxed) ? 1 : 0,
                               g_vpj_frame_still_moved,
                               g_vpj_overlays.load(std::memory_order_relaxed) ? "jitter/scene-overlays" : "jitter/depth-tested-only",
                               g_vpj_frame_overlay_moved, g_vpj_frame_still_by[kStillDeferred], g_vpj_frame_still_by[kStillOtherTarget],
                               g_vpj_frame_still_by[kStillOwnViewport], g_vpj_frame_still_by[kStillRuleOff], g_vpj_frame_still_by[kStillStationarySource],
                               g_vpj_frame_still_by[kStillNone] + g_vpj_frame_still_by[kStillOther],
                               static_cast<unsigned long long>(g_vpj_small_overlays.load(std::memory_order_relaxed)));
            // WHY log (jitter/small-overlays-by-cover): what became of the draws of two triangles or fewer, and for which reason.
            uint32_t cover_small = 0, cover_whole = 0, cover_mixed = 0;
            CoverPipelines(&cover_small, &cover_whole, &cover_mixed);
            const uint64_t small_moved = g_vpj_small_overlays.load(std::memory_order_relaxed);
            const uint64_t by_cover = g_vpj_small_by_cover.load(std::memory_order_relaxed);
            na::eventlog::Emit("native11_small_draws",
                               "frame=%llu what=\"draws of two triangles or fewer into the scene without a depth test, counted since the start\" "
                               "moved_reads_no_frame_picture=%llu moved_measured_small=%llu still_not_measured_yet=%llu "
                               "still_pipeline_covers_the_screen=%llu still_scissor_or_stencil_cuts_it=%llu still_reads_layer_on_game_grid=%llu still_other_viewport_or_recorded_list=%llu "
                               "pipelines{small=%u full_screen=%u small_then_full_screen=%u} pixel_counts_read=%llu pixel_counts_skipped_busy=%llu",
                               static_cast<unsigned long long>(g_frame),
                               static_cast<unsigned long long>(small_moved >= by_cover ? small_moved - by_cover : 0),
                               static_cast<unsigned long long>(by_cover),
                               static_cast<unsigned long long>(g_vpj_small_unmeasured.load(std::memory_order_relaxed)),
                               static_cast<unsigned long long>(g_vpj_small_whole.load(std::memory_order_relaxed)),
                               static_cast<unsigned long long>(g_vpj_small_cut.load(std::memory_order_relaxed)),
                               static_cast<unsigned long long>(g_vpj_small_stationary.load(std::memory_order_relaxed)),
                               static_cast<unsigned long long>(g_vpj_small_other_place.load(std::memory_order_relaxed)),
                               cover_small, cover_whole, cover_mixed,
                               static_cast<unsigned long long>(g_cover_measured.load(std::memory_order_relaxed)),
                               static_cast<unsigned long long>(g_cover_busy.load(std::memory_order_relaxed)));
        }
        uint64_t told = 0;
        std::memcpy(&told, f.camera.jitter_px, sizeof told);
        g_vpj_told.store(told, std::memory_order_relaxed);
    }
    if (have_camera) {
        // WHY log: the delivered camera's path. A camera read from one source moves smoothly; one
        // that hops between two sources steps back and forth.
        static bool have = false;
        static double last_pos[3]{}, last_step[3]{};
        camera::VpGeometry geo{};
        if (camera::DecomposeViewProjection(cam.vp, geo)) {
            if (have) {
                double step[3], len2 = 0, prev2 = 0, dot = 0;
                for (int j = 0; j < 3; ++j) {
                    step[j] = geo.position[j] - last_pos[j];
                    len2 += step[j] * step[j];
                    prev2 += last_step[j] * last_step[j];
                    dot += step[j] * last_step[j];
                }
                if (len2 > 2500.0) ++g_stats.camera_jumps;
                else if (len2 > 1e-6) {
                    ++g_stats.camera_steps;
                    if (prev2 > 1e-6 && dot < -0.5 * std::sqrt(len2 * prev2)) ++g_stats.camera_reversals;
                }
                for (int j = 0; j < 3; ++j) last_step[j] = len2 > 2500.0 ? 0.0 : step[j];
            }
            for (int j = 0; j < 3; ++j) last_pos[j] = geo.position[j];
            have = true;
        }
    }
    f.boundary = boundary;
    f.screen_proof = lit_color ? lit_proof : verified_reader ? g_screen.Proof() : 0;
    f.scaled_reader = scaled;
    if (scaled.target && f.screen_proof) {
        static uint64_t reported = 0;
        if (reported != f.screen_proof) {
            reported = f.screen_proof;
            na::eventlog::Emit("native11_scaled_reader",
                "frame=%llu proof=%llu scene=%ux%u target=%llu extent=%ux%u display_size=%u shader=%llu ps_slot=%u",
                (unsigned long long)f.frame, (unsigned long long)f.screen_proof, sel.color_info.width, sel.color_info.height,
                (unsigned long long)scaled.target, scaled.width, scaled.height, unsigned(scaled.display_size),
                (unsigned long long)scaled.shader, scaled.slot);
        }
    }
    if (g_trial_reader && g_screen_enabled.load(std::memory_order_relaxed)) {
        const auto lighting = LightingScope();
        const bool trial = g_placement.Matches(lighting);
        if (trial && !g_placement.AllowsStageRecovery()) {
            if (g_placement.UsesCandidate() == bool(lit_color)) f.trial_ticket = g_placement.Ticket(g_frame);
        } else if (bool(lit_color) == trial) {
            referee::StageRecovery::Scene scene{lit_color ? lighting.color : f.color.incarnation,
                f.depth.incarnation, f.color.active_w, f.color.active_h,
                f.color.mip, f.depth.mip, f.color.array_slice, f.depth.array_slice, f.color.active_x, f.color.active_y};
            if (lit_color) scene.generation = lighting.generation;
            g_recovery.SetScene(scene);
            f.trial_ticket = g_recovery.Ticket(g_frame);
            f.recovery_tool = g_recovery.ToolInUse();
            f.recovery_configuration = g_recovery.Configuration();
            if (lit_color) {
                f.recovery_region = g_placement.RecoveryRegion();
                f.recovery_floor = g_placement.RecoveryFloor();
            }
        }
    }
    f.scene_draws = g_model.SceneDrawsThisFrame();
    // The camera buffer is only named by pointer here (it may be gone), so its lifetime id is the one
    // tagged when the game last uploaded to it.
    // A buffer selected before its first candidate upload has no tag yet: its first tag is not a change.
    uint64_t cam_inc = 0;
    if (have_camera && cam_sel.camera_cb) {
        auto it = g_cb_incarnation.find(cam_sel.camera_cb);
        if (it != g_cb_incarnation.end()) cam_inc = it->second;
    }
    // The scene's own identity (colour and depth objects). A camera buffer that changes, appears or
    // goes is not a change of scene: it moves `stream` below, which only the camera's consumer reads.
    const uint64_t lit_generation = lit_color ? g_lit.generation : 0;
    const uint64_t history_color = lit_color ? 0 : f.color.incarnation;
    f.scene_changed = !g_scene_stream || g_last_lit_generation != lit_generation ||
                      history_color != g_scene_key[0] || f.depth.incarnation != g_scene_key[1];
    g_last_lit_generation = lit_generation;
    if (f.scene_changed) ++g_scene_stream;
    g_scene_key[0] = history_color;
    g_scene_key[1] = f.depth.incarnation;
    f.scene_stream = g_scene_stream;
    // VARIANT: camera11/all-uploads-when-buffers-rotate
    // A game that binds a different buffer object every frame gives a new camera buffer on every
    // frame; that says nothing about the scene, and counting it as a change of inputs made DLSS
    // drop its history each frame (p40940: reset on 30 of 30 captured frames). A real cut is
    // still found from the camera's own path.
    // A frame handed over without a camera neither changes nor forgets the camera's key: the same
    // camera buffer met again afterwards is not a change of inputs.
    const bool camera_changed = have_camera && !g_collect_all &&
        (cam_sel.camera_cb != g_stream_key[2] || (cam_inc && g_stream_key[3] && cam_inc != g_stream_key[3]));
    f.selection_changed = !g_stream || f.scene_changed || history_color != g_stream_key[0] || f.depth.incarnation != g_stream_key[1] ||
                          camera_changed;
    if (f.selection_changed) ++g_stream;
    g_stream_key[0] = history_color;
    g_stream_key[1] = f.depth.incarnation;
    if (have_camera) {
        g_stream_key[2] = cam_sel.camera_cb;
        if (cam_inc || f.selection_changed) g_stream_key[3] = cam_inc;
    }
    f.stream = g_stream;
    g_last_selection = cam_sel;
    std::shared_ptr<Ctx::WorldJob> world;
    auto world_ctx = g_ctx.find(immediate);
    if (!lit_color && !taa_place && world_ctx != g_ctx.end()) {
        auto* x = world_ctx->second.get();
        FinishWorld(immediate, x);
        x->world_closed_frame = g_frame;
        world = x->world;
        // The worker publishes both the raster and the probe together.
        const bool ready = world && world->ready.load(std::memory_order_acquire);
        const bool ours = world && world->proof == f.screen_proof && world->color == f.color.resource && world->depth == f.depth.resource;
        if (ours) world->last_receipt = g_frame;
        // Delivered small: some draw went to the small pictures, or this is the Referee's comparison picture
        // (drawn at full size by plan, its draws all able to go small).
        const bool drawn_small = x->world_small_frame == g_frame && !x->world_inputs_new;
        const bool candidate = g_route.check.PrivateCandidate() && x->world_private_frame == g_frame &&
                               x->world_private_invalid != g_frame;
        if (ready && ours && candidate && world->visible_active) g_route.frame_inputs = x->tally.inputs != 0;
        if (ready && ours && candidate && !world->visible_active) {
            const uint64_t tag = ++g_world_probe_seq;
            if (world->probe.Note(immediate, tag)) {
                g_route.check.Drawn(referee::WorldCheck::Frame::Private, tag, x->tally.inputs != 0);
                x->world_inputs_new = false;
            }
        }
        const bool comparison = !drawn_small && g_world_reference.load(std::memory_order_relaxed) && x->tally_frame == g_frame && x->tally.would;
        if (ready && ours && (drawn_small || comparison) && world->level == g_world_level.load()) {
            Inside own;
            // The full-size pictures are the newer ones (the comparison picture, or full-size draws after the
            // last small one): the small pictures are made from them, so DLSS is given the whole frame.
            if (x->world_frame != g_frame) world->raster.Seed(immediate);
            g_route.frame_small = drawn_small;
            g_route.unqualified_small = drawn_small && !g_route.check.Steady();
            g_route.frame_reference = comparison;
            g_route.frame_inputs = x->tally.inputs != 0;
            if (!world->visible_active && g_route.check.WantsSample() && referee_ledger::MayLook(g_route.check.HasQualified())) {
                const uint64_t tag = ++g_world_probe_seq;
                if (world->probe.Note(immediate, tag)) g_route.frame_tag = tag;
            }
            if (drawn_small) {
                f.world_depth = nullptr; // the small pictures have a depth of their own
                f.native_output = f.color;
                f.game_motion = {}; // of the full-size scene
                f.world_level = world->level;
                f.world_draws = x->world_draws;
                const auto lower = [&](TextureFacts& facts, ID3D11Texture2D* low) {
                    D3D11_TEXTURE2D_DESC desc{};
                    low->GetDesc(&desc);
                    facts.format = desc.Format;
                    facts.resource = IdOf(low);
                    facts.incarnation = IncarnationOf(low);
                    facts.d3d11_resource = low;
                    facts.active_w = facts.width = desc.Width;
                    facts.active_h = facts.height = desc.Height;
                };
                lower(f.color, world->raster.Color());
                lower(f.depth, world->raster.Depth());
                for (int axis = 0; axis < 2; ++axis) {
                    const float ratio = axis ? float(f.color.height) / f.native_output.height : float(f.color.width) / f.native_output.width;
                    f.raster.jitter_px[axis] *= ratio;
                    f.camera.jitter_px[axis] *= ratio;
                }
            }
        }
        if (ready && !world->visible_active) ReadWorldProbe(immediate, world->probe);
    }
    const SceneCallback cb = g_cb;
    void* user = g_cb_user;
    split.draws = f.scene_draws;
    Ctx* const reader = world_ctx != g_ctx.end() ? world_ctx->second.get() : nullptr;
    lk.unlock();
    diag::handover::Lap(diag::handover::Provider);
    bool ok = false;
    {
        Inside in; // the consumer's D3D11 calls on the game's context are not observed
        ok = cb(user, immediate, f);
    }
    OneSampleWhole(reader, color.Get());
    diag::handover::Lap(diag::handover::Rest);
    lk.lock();
    split.delivered = ok;
    if (ok) g_taa_dlaa_frame = g_taa_frame + 1;
    if (taa_place && !taa_why) {
        // Delivered: the pass's output holds DLAA's picture. Refused: the evaluator left the output untouched and the
        // game's own result stands.
        if (ok) t_taa_delivered = g_taa_frame_written = true;
        else g_taa_ledger.EvalRefused(g_taa_frame + 1);
    } else if (ok && !taa_why) g_taa_frame_under = true;
    if (!ok && f.world_level && world) {
        // Restore already placed the spatial result. A rejecting evaluator cannot repeatedly
        // reduce the next frame; the ordinary renderer and the other resolution routes resume.
        if (++world->missed_evaluations >= 3) {
            world->refused.store(true, std::memory_order_release);
            world->ready.store(false, std::memory_order_release);
        }
    }
    if (ok && f.world_level && world) world->missed_evaluations = 0;
    if (!ok) ++g_stats.missed;
    else if (g_frame == f.frame) {
        g_frame_delivered = true;
        g_last_scene_input.store(f.color.resource, std::memory_order_relaxed);
        g_frame_delivered_lit = lit_proof != 0;
        if (g_screen_enabled.load(std::memory_order_relaxed)) {
            if (lit_proof) {
                g_lit.screen.NoteDelivery(true, f.scene_draws);
                const auto deliveries = g_lit.screen.Delivered();
                if (deliveries <= 2 || (deliveries & (deliveries - 1)) == 0)
                    na::eventlog::Emit("native11_lit_role", "frame=%llu role_deliveries=%llu scene_stream=%llu",
                        (unsigned long long)f.frame, (unsigned long long)deliveries, (unsigned long long)f.scene_stream);
            } else g_screen.NoteDelivery(verified_reader, f.scene_draws);
        }
    }
}
} // namespace provider11

} // namespace na::native11
