// Watching DirectX 11 games: finding the camera in the constant buffers the scene's draws read.
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace provider11 {
uint64_t g_uploads_added = 0;
FrameSplit g_split;
} // namespace provider11

namespace {
constexpr uint32_t kLargeCbDriftBytes = 2 * 1024; // adjacent offsets in a reused upload ring
uint64_t g_places_reused = 0, g_places_found = 0;
uint32_t g_rel_silent = 0;   // consecutive scene frames on which no draw voted under the layout
uint32_t g_rel_wait = 0;     // scene frames before the next learning attempt
PairVisitor g_pair_visitor; // under g_mu
camera::NoInverseCamera g_no_inverse; // the shared start and continue rules (the same ones the DX12 host uses)

camera::LastFrameCopy g_late_camera;

// VARIANT: camera/last-frame-copy (the rule is providers/camera/last_frame_copy.hpp)
// The matrix at the learned place turns out to be the game's copy of last frame's camera: the pick moves on to the live one in
// the same range, with its inverse where the range holds it.
void TakeLiveCamera(const FrameModel::CameraBinding& b, const std::vector<uint8_t>& bytes, CameraPick& pick)
{
    const uint64_t place = (static_cast<uint64_t>(b.slot) << 32) | b.count;
    const size_t copy = static_cast<size_t>(pick.offset);
    const size_t live = g_late_camera.Judge(place, g_frame, bytes.data(), bytes.size(), copy);
    if (live == camera::LastFrameCopy::kNone) return;
    camera::Candidate c;
    CameraPick now = pick;
    now.offset = live;
    now.vp = camera::LoadMatrix(bytes, live, pick.layout);
    if (!camera::ViewProjection(now.vp, c)) {
        g_late_camera.Forget(place, copy);
        return;
    }
    now.reversed = c.reversed;
    camera::Candidate paired;
    now.derived_inverse = !camera::FindPairedViewProjection(bytes, paired, [&](const camera::Candidate& vp) {
        return vp.byte_offset == live && vp.layout == pick.layout; });
    now.inverse_delta = now.derived_inverse ? 0 : static_cast<int64_t>(paired.inverse_byte_offset) - static_cast<int64_t>(live);
    pick = now;
    na::eventlog::Emit("camera_last_frame_copy", "api=dx11 frame=%llu slot=%d count=%u copy=%zu live=%zu inverse=%d",
                       static_cast<unsigned long long>(g_frame), b.slot, b.count, copy, live, now.derived_inverse ? 0 : 1);
}

// `learned_binding`: these bytes are the range the learned camera was found at.
CameraPick PickForScene(const std::vector<uint8_t>& bytes, const CameraPick& learned, bool learned_binding,
                        uint32_t width, uint32_t height, uint64_t frame, PoseCheck& check)
{
    // The general rules first: the learned place re-read, then a view-projection with its inverse.
    // A camera learned without an inverse stays the camera only while it still fills the scene picture.
    CameraPick pick;
    const bool viewport_pair = CameraSetting() == CameraUse::Optional && g_vpj_route.load(std::memory_order_relaxed);
    if (CheckLearned(bytes, learned, &pick, learned_binding) &&
        (!viewport_pair || camera::scene::Fits(pick.vp, width, height)) &&
        (!pick.derived_inverse || camera::MatchesSceneAspect(pick.vp, width, height))) {
        // VARIANT: camera/positioned-twin (the rule is providers/camera/camera_admission.hpp)
        camera::Candidate twin;
        if (pick.derived_inverse && camera::IsCameraRelative(pick.vp) &&
            camera::PositionedTwin(bytes.data(), bytes.size(), pick.vp, width, height, twin)) {
            pick.offset = twin.byte_offset;
            pick.layout = twin.layout;
            pick.vp = twin.matrix;
            pick.reversed = twin.reversed;
        }
        pick.withhold = false;
        check = pick.derived_inverse ? PoseCheck::NoInverse : PoseCheck::Generic;
        return pick;
    }
    pick = FindCamera(bytes, frame, viewport_pair ? width : 0, viewport_pair ? height : 0);
    if (pick.found) {
        check = PoseCheck::Generic;
        return pick;
    }
    // VARIANT: camera11/packed
    // Then the known packed layouts (adapters/wwii): a camera-relative packet that carries the
    // world origin and redundant witnesses instead of an inverse. An adapter only adds a
    // candidate the general rules could not prove; it never replaces one they found.
    wwii::SceneCamera scene;
    const char* why = nullptr;
    if (wwii::DecodeSceneCamera(bytes, static_cast<uint32_t>(bytes.size()), width, height, scene, &why)) {
        pick = {};
        pick.found = pick.reversed = pick.camera_relative = true;
        pick.vp = scene.vp;
        pick.raster_jitter_qualified = scene.raster_jitter_qualified;
        check = scene.raster_jitter_qualified ? PoseCheck::Legacy : PoseCheck::Native;
        return pick;
    }
    if (std::strcmp(why, "vp_shape") == 0) check = PoseCheck::Shape;
    else if (std::strcmp(why, "vp_repeat") == 0) check = PoseCheck::Repeat;
    else if (std::strncmp(why, "origin", 6) == 0 || std::strcmp(why, "empty_origin") == 0) check = PoseCheck::Origin;
    else if (std::strcmp(why, "extent") == 0) check = PoseCheck::Extent;
    return {};
}

// Large-buffer snapshots must contain the entire shader-visible range.
// Normal uploads retain their existing range semantics.
bool UploadRange(const CameraUpload& upload, uint32_t first, uint32_t count, size_t& start, size_t& length)
{
    if (!upload.bytes || first < upload.first_constant) return false;
    if (!SplitBoundRange(upload.bytes->size(), first - upload.first_constant, count, start, length)) return false;
    return !upload.windowed || (count && length == size_t(count) * 16);
}

const CameraUpload* UploadFrom(const CameraUploads& uploads, uint32_t version, uint32_t first, uint32_t count);

const CameraUpload* UploadForDraw(Id id, uint32_t first, uint32_t count)
{
    const auto found = g_cb_latest.find(id);
    if (found == g_cb_latest.end()) return nullptr;
    return UploadFrom(found->second, g_model.CbVersion(id), first, count);
}

const CameraUpload* UploadFrom(const CameraUploads& uploads, uint32_t version, uint32_t first, uint32_t count)
{
    if (uploads.primary.version != version) return nullptr;
    if (!uploads.primary.windowed) return &uploads.primary;
    size_t start = 0, length = 0;
    if (UploadRange(uploads.primary, first, count, start, length)) return &uploads.primary;
    for (const auto& upload : uploads.additional)
        if (UploadRange(upload, first, count, start, length)) return &upload;
    return &uploads.primary; // retains provenance for diagnostics, but range admission will reject it
}

bool SplitCamera(uint32_t w, uint32_t h, CameraPick& pick, const CameraUpload*& upload,
                 uint64_t& version, std::optional<CameraFacts::RelativePose>& pose)
{
    // VARIANT: camera/relative (the rule itself is providers/camera/relative_camera.hpp)
    auto chosen = g_split_votes.cend();
    camera::Matrix vp{};
    const auto draws = [](const SplitVote& vote) { return vote.draws; };
    SplitVerdict verdict = ChooseSplitCamera(g_rel_layout, g_split_votes, draws, w, h, g_model.SceneDrawsThisFrame(), chosen, vp);
    // VARIANT: camera/relative-goes-on (RelativeFollower)
    const SplitVerdict full = verdict;
    if (g_rel_follow.GoesOn(verdict, g_rel_layout, g_split_votes, draws, w, h, g_frame, chosen, vp)) {
        verdict = SplitVerdict::Chosen;
        ++g_stats.split_followed;
    }
    if (verdict == SplitVerdict::Chosen && (full != SplitVerdict::Chosen) != g_rel_following) {
        g_rel_following = !g_rel_following;
        static uint32_t said = 0;
        if (said++ < 200)
            na::eventlog::Emit("native11_relative", "%s frame=%llu full_vote=%s draws=%u scene_draws=%u places=%zu place=%.3f,%.3f,%.3f why=\"%s\"",
                               g_rel_following ? "camera_followed" : "camera_voted", static_cast<unsigned long long>(g_frame),
                               SplitVerdictName(full), chosen->second.draws, g_model.SceneDrawsThisFrame(), g_split_votes.size(),
                               chosen->first.second[0], chosen->first.second[1], chosen->first.second[2],
                               g_rel_following ? "few things are drawn, so the full vote fails, but the proven camera's own place is still voted for"
                                               : "the full vote gives the camera again");
    }
    if (chosen != g_split_votes.cend()) pick.vp = vp;
    switch (verdict) {
    case SplitVerdict::Chosen: break;
    case SplitVerdict::NoVotes: ++g_stats.split_no_votes; break;
    case SplitVerdict::NoProjection: ++g_stats.split_no_projection; break;
    case SplitVerdict::FewDraws: ++g_stats.split_few_draws; break;
    case SplitVerdict::NoMajority: ++g_stats.split_no_majority; break;
    case SplitVerdict::SmallShare: ++g_stats.split_small_share; break;
    }
    if (verdict != SplitVerdict::Chosen) return false;
    const SplitKey* best_key = &chosen->first;
    const SplitVote* best = &chosen->second;
    g_rel_follow.Proven(best_key->second, pick.vp, g_frame);
    const auto& b = best->projection;
    pose = CameraFacts::RelativePose{pick.vp, {best_key->second[0], best_key->second[1], best_key->second[2]}};
    pick.found = pick.camera_relative = true;
    pick.reversed = g_rel_layout.reversed;
    pick.raster_jitter_qualified = false;
    g_camera = pick;
    g_model.SetCamera(b.buffer, b.slot);
    g_camera_first = b.first;
    g_camera_num = b.count;
    g_split_world = best->world_buffer;
    upload = &best->projection_upload;
    version = b.version;
    return true;
}

// VARIANT: camera/no-inverse
// The game uploads no inverse beside its camera, so the inverse-pair rule can never find it. The
// shared rules (providers/camera/camera_admission.hpp, the same ones the DX12 host uses) admit a
// view-projection that continues the last main camera, or one that keeps its place and moves like
// one camera over consecutive scene frames. Only the list of bound ranges is DX11's own.
// The ranges this scene's draws bound, as the shared camera rules take them (best-ranked first).
void SceneBlocks(const std::vector<FrameModel::CameraBinding>& bindings, std::vector<camera::AdmissionBlock>& blocks,
                 std::vector<size_t>& source, std::vector<const CameraUpload*>& uploads)
{
    for (size_t i = 0; i < bindings.size() && blocks.size() < camera::NoInverseCamera::kMaxBlocks; ++i) {
        const auto& b = bindings[i];
        const auto it = g_scene_uploads.find({b.buffer, b.slot, b.first, b.count});
        if (it == g_scene_uploads.end() || it->second.version != b.version || !it->second.bytes) continue;
        size_t start = 0, length = 0;
        if (!UploadRange(it->second, b.first, b.count, start, length)) continue;
        camera::AdmissionBlock block;
        // The place as the shaders see it: stage and slot, and the bound range. Never the buffer.
        block.slot.binding = static_cast<uint64_t>(b.slot);
        block.slot.range = (uint64_t(b.first) << 32) | b.count;
        block.slot.size = length;
        block.bytes = it->second.bytes->data() + start;
        block.size = length;
        block.draws = b.draws;
        blocks.push_back(block);
        source.push_back(i);
        uploads.push_back(&it->second);
    }
}

bool AdmitWithoutInverse(const std::vector<FrameModel::CameraBinding>& bindings, uint32_t w, uint32_t h, CameraPick* out,
                         const CameraUpload** upload_out, uint64_t* version_out, PoseCheck& result)
{
    std::vector<camera::AdmissionBlock> blocks;
    std::vector<size_t> source;                       // blocks[i] came from bindings[source[i]]
    std::vector<const CameraUpload*> uploads; // ... and these kept bytes
    SceneBlocks(bindings, blocks, source, uploads);
    const camera::Admission a = g_no_inverse.Admit(blocks, w, h, g_frame);
    if (a.how == camera::Admitted::None) {
        switch (a.why) {
        case camera::NotAdmitted::Admitted: break;
        case camera::NotAdmitted::PositionGame: ++g_stats.start_position_game; break;
        case camera::NotAdmitted::NoCandidate: ++g_stats.start_no_candidate; break;
        case camera::NotAdmitted::InverseGame: ++g_stats.start_inverse_game; break;
        case camera::NotAdmitted::Waiting: ++g_stats.start_waiting; g_camera_proving = true; break;
        }
        return false;
    }
    const auto& b = bindings[source[a.block]];
    CameraPick pick;
    pick.found = pick.derived_inverse = true;
    pick.offset = a.candidate.byte_offset; // inside the bound range, as CheckLearned re-reads it
    pick.layout = a.candidate.layout;
    pick.vp = a.candidate.matrix;
    pick.reversed = a.candidate.reversed;
    TakeLiveCamera(b, {blocks[a.block].bytes, blocks[a.block].bytes + blocks[a.block].size}, pick);
    result = a.how == camera::Admitted::Started ? PoseCheck::Started : PoseCheck::Continued;
    if (a.zoomed) ++g_stats.start_zoomed;
    g_camera = pick;
    g_model.SetCamera(b.buffer, b.slot);
    g_camera_first = b.first;
    g_camera_num = b.count;
    *out = pick;
    *upload_out = uploads[a.block];
    *version_out = b.version;
    return true;
}

// The camera for this frame (under g_mu): the learned block re-read, else a search of the candidates.
bool CameraSearch(CameraPick* out, const CameraUpload** upload_out, uint64_t* version_out,
                  PoseCheck& result, std::optional<CameraFacts::RelativePose>& split_pose)
{
    g_cam_at_learned = g_cam_twin_look = false;
    const Selection& s = g_model.Current();
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : s.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : s.color_info.height;
    // Prefer the stable split source when viewport jitter owns raster positioning.
    const auto split = [&] {
        if (g_derive_down) return false; // native11/camera-derive-standdown: no votes were taken this frame
        if (!SplitCamera(w, h, *out, *upload_out, *version_out, split_pose)) return false;
        result = PoseCheck::Native;
        g_split_won = true;
        return true;
    };
    const bool viewport = g_vpj_route.load(std::memory_order_relaxed);
    if (viewport && split()) return true;
    auto bindings = g_model.SceneCameraBindings();
    // Best-ranked first: the ranges most scene draws read.
    std::stable_sort(bindings.begin(), bindings.end(), [](const auto& l, const auto& r) { return l.draws > r.draws; });
    // Prefer the learned place, but never substitute its last frame's bytes.
    // VARIANT: camera/learned-place (the rule is providers/camera/camera_admission.hpp)
    std::vector<camera::BoundRange> ranges;
    ranges.reserve(bindings.size());
    for (const auto& b : bindings) ranges.push_back({b.buffer, b.slot, b.first, b.count, b.draws});
    const int learned_index = camera::LearnedRange(ranges, s.camera_cb, s.camera_slot, g_camera_first, g_camera_num);
    uint32_t learned_first = 0, learned_count = 0;
    Id learned_buffer = 0;
    int learned_slot = -1;
    if (learned_index >= 0) {
        const auto& b = bindings[static_cast<size_t>(learned_index)];
        learned_buffer = b.buffer; learned_slot = b.slot; learned_first = b.first; learned_count = b.count;
    }
    const auto is_learned = [&](const auto& b) {
        return learned_index >= 0 && b.buffer == learned_buffer && b.slot == learned_slot &&
               b.first == learned_first && b.count == learned_count;
    };
    // Where every frame fills another buffer no range is the learned one: the same slot and size come first then.
    if (learned_index >= 0) std::stable_partition(bindings.begin(), bindings.end(), is_learned);
    else std::stable_partition(bindings.begin(), bindings.end(), [&](const auto& b) { return b.slot == s.camera_slot && b.count == g_camera_num; });
    // VARIANT: camera/one-block-one-name
    // Games bind the block that holds the camera to the vertex and to the pixel stage. Where every frame fills another buffer
    // there is no learned range, and which of the two slots is looked at first changes from frame to frame; taken for two
    // cameras, each change dropped the camera's motion for a frame (half of the frames in one game's log). The same matrix is
    // one camera: it keeps the slot it was last read from while it is bound there too, as the same block or as a copy.
    struct Found { CameraPick pick; const FrameModel::CameraBinding* binding; const CameraUpload* upload; PoseCheck check; };
    const int last_slot = s.camera_slot;
    const auto same_block = [](const FrameModel::CameraBinding& l, const FrameModel::CameraBinding& r) {
        return l.buffer == r.buffer && l.first == r.first && l.count == r.count && l.version == r.version;
    };
    const auto named = [&](Found f) {
        const auto matrix = [&](const FrameModel::CameraBinding& b, const CameraUpload& upload) -> const uint8_t* {
            size_t start = 0, length = 0;
            return UploadRange(upload, b.first, b.count, start, length) && f.pick.offset + 64 <= length ? upload.bytes->data() + start + f.pick.offset : nullptr;
        };
        if (f.binding->slot == last_slot) return f;
        for (const auto& o : bindings) {
            if (o.slot != last_slot || o.count != f.binding->count) continue;
            const auto it = g_scene_uploads.find({o.buffer, o.slot, o.first, o.count});
            const bool kept = it != g_scene_uploads.end() && it->second.version == o.version && it->second.bytes;
            if (!same_block(o, *f.binding)) {
                if (f.pick.camera_relative) continue; // its matrix alone does not name it
                const uint8_t* const here = matrix(*f.binding, *f.upload);
                const uint8_t* const there = kept ? matrix(o, it->second) : nullptr;
                if (!here || !there || std::memcmp(here, there, 64)) continue;
            }
            f.binding = &o;
            if (kept) f.upload = &it->second;
            break;
        }
        return f;
    };
    const bool lone_before = g_camera.found && g_camera.derived_inverse;
    // A pair was found: does the camera without one go on at its own place (PairVisitor)?
    const auto visitor = [&] {
        if (!g_pair_visitor.AskOwnPlace(lone_before)) return false;
        if (!AdmitWithoutInverse(bindings, w, h, out, upload_out, version_out, result) || result != PoseCheck::Continued) return false;
        g_pair_visitor.Stayed();
        ++g_stats.pair_visits;
        return true;
    };
    const auto accept = [&](const Found& found) {
        g_pair_visitor.Gone();
        const Found f = named(found);
        const auto& at = *f.binding;
        g_cam_at_learned = is_learned(at);
        g_cam_twin_look = (f.check == PoseCheck::Generic || f.check == PoseCheck::NoInverse) && camera::IsCameraRelative(f.pick.vp);
        result = f.check;
        g_camera = f.pick;
        g_model.SetCamera(at.buffer, at.slot);
        g_camera_first = at.first;
        g_camera_num = at.count;
        *out = f.pick;
        *upload_out = f.upload;
        *version_out = at.version;
    };
    // VARIANT: camera/scene-pair-ranking
    // Always keep the verified split path and the positioned-twin search.
    // Compare up to four ordinary candidates, bounded even in draw-heavy games.
    const bool rank = viewport && CameraSetting() == CameraUse::Optional && g_rank_scene.load(std::memory_order_relaxed);
    std::array<Found,4> finalists{};
    std::array<camera::scene::Choice,4> choices{};
    unsigned n = 0, extra = 0;
    const bool discover = !g_camera.found || g_camera.withhold || g_frame % 60 == 0;
    const auto enter = [&](const Found& found) {
        const Found f = named(found);
        const auto& b = *f.binding;
        for (unsigned i = 0; i < n; ++i) if (finalists[i].binding == f.binding && finalists[i].pick.offset == f.pick.offset) return; // a copy of it
        finalists[n] = f;
        choices[n++] = {{static_cast<uint64_t>(b.slot), b.first, b.count, f.pick.offset}, f.pick.vp, b.draws,
                        is_learned(b) && g_camera.found && g_camera.offset == f.pick.offset};
    };
    std::optional<Found> relative_first;
    bool late_judged = false;
    for (const auto& b : bindings) {
        if (std::any_of(finalists.begin(), finalists.begin() + n, [&](const Found& f) { return same_block(*f.binding, b); })) continue;
        if (n && (n == choices.size() || ++extra > 6)) break;
        const auto in_range = [&](const PairSlot& prior) {
            return prior.pick.found && prior.key.slot == static_cast<uint64_t>(b.slot) &&
                   prior.key.start == b.first && prior.key.count == b.count;
        };
        if (n && !discover && std::none_of(g_scene_pairs.begin(), g_scene_pairs.end(), in_range)) continue;
        const auto it = g_scene_uploads.find({b.buffer, b.slot, b.first, b.count});
        if (it == g_scene_uploads.end() || it->second.version != b.version || !it->second.bytes) continue;
        const auto& upload = it->second;
        size_t start = 0, length = 0;
        if (!UploadRange(upload, b.first, b.count, start, length)) continue;
        const std::vector<uint8_t> bound(upload.bytes->data() + start, upload.bytes->data() + start + length);
        PoseCheck check = PoseCheck::NoPacket;
        CameraPick p = PickForScene(bound, g_camera, is_learned(b), w, h, g_frame + 1, check);
        if (!late_judged && p.found && !p.camera_relative && b.slot == s.camera_slot && b.count == g_camera_num && p.offset == g_camera.offset) {
            late_judged = true; // the best-ranked range of the learned shape, whichever buffer it is in
            TakeLiveCamera(b, bound, p);
            if (p.derived_inverse) check = PoseCheck::NoInverse;
        }
        if (!p.found) {
            if (!relative_first) result = std::max(result, check);
            continue;
        }
        if (rank && !relative_first && check == PoseCheck::Generic && !camera::IsCameraRelative(p.vp)) {
            enter({p, &b, &upload, check});
            // A different offset in the same binding can be the world view.
            if (n < choices.size() && bound.size() >= 256) {
                CameraPick other{};
                for (const auto& prior : g_scene_pairs)
                    if (in_range(prior) && prior.pick.offset != p.offset &&
                        CheckLearned(bound, prior.pick, &other)) break;
                if (!other.found && (discover || !is_learned(b)))
                    other = FindCamera(bound, g_frame + 1, w, h, p.offset);
                if (other.found && camera::scene::Fits(other.vp, w, h) && !camera::IsCameraRelative(other.vp))
                    enter({other, &b, &upload, check});
            }
            continue;
        }
        if (n) continue;
        // VARIANT: camera/positioned-twin (across ranges)
        // A game may upload its camera twice in different ranges: once with its position and once
        // relative to the camera. Which range most draws read changes with what is on screen, so
        // the first one found can flip between the two from frame to frame, and each flip looks
        // like a camera cut (p45020: 754 cuts in 55 s, history reset on two frames of every three).
        // A position-less camera found by the general rules is therefore kept aside while the rest
        // of the scene's ranges are looked through for the same camera with its position.
        const bool general = check == PoseCheck::Generic || check == PoseCheck::NoInverse;
        if (!relative_first && general && g_frame >= g_twin_wait_until && camera::IsCameraRelative(p.vp)) {
            relative_first = Found{p, &b, &upload, check};
            continue;
        }
        if (relative_first) {
            if (!camera::IsPositionedTwin(p.vp, relative_first->pick.vp)) continue;
            ++g_stats.twin_across_ranges;
        }
        if (check == PoseCheck::Generic && visitor()) return true;
        accept(Found{p, &b, &upload, check});
        return true;
    }
    if (n && visitor()) return true;
    if (n) {
        const auto decision = g_scene_selector.Pick(camera::scene::Retired(true), g_scene_stream, g_frame, w, h, choices.data(), n);
        g_scene_pairs = {};
        for (unsigned i = 0; i < n; ++i) g_scene_pairs[i] = {choices[i].key, finalists[i].pick};
        auto winner = finalists[decision.index];
        winner.pick.withhold = decision.withhold;
        if (decision.withhold != g_camera.withhold || decision.index)
            na::eventlog::Emit("camera_scene_vote", "api=dx11 frame=%llu candidates=%u selected=%u sites=%u withheld=%d",
                               (unsigned long long)g_frame, n, decision.index, decision.sites, decision.withhold ? 1 : 0);
        accept(winner);
        return true;
    }
    if (relative_first) {
        // No range holds it with a position: the game has only the relative one. Not looked for
        // again for a while, so such a game pays for the wider search about once a second.
        g_twin_wait_until = g_frame + 64;
        if (relative_first->check == PoseCheck::Generic && visitor()) return true;
        accept(*relative_first);
        return true;
    }
    if (!viewport && split()) return true;
    g_pair_visitor.Gone();
    if (AdmitWithoutInverse(bindings, w, h, out, upload_out, version_out, result)) return true;
    g_camera = {};
    g_model.SetCamera(0, -1);
    return false;
}

// VARIANT: camera/relative (learning where the two ranges sit)
// At the scene boundary. Runs only while the game lacks a camera position and the layout in use has
// given no vote for several scene frames, so a game whose layout works pays nothing here.
void LearnRelativeLayout(bool found, const CameraPick& cam)
{
    if (g_derive_down) return; // the votes stood down: their silence says nothing about the layout
    g_rel_silent = g_split_votes.empty() ? g_rel_silent + 1 : 0;
    if (g_rel_learner.armed()) {
        camera::RelativeLayout learned;
        if (g_rel_learner.Finish(g_model.SceneDrawsThisFrame(), learned)) {
            g_rel_layout = learned;
            g_rel_follow.Forget();
            g_rel_learned = true;
            g_rel_silent = 0;
            ++g_stats.relative_learned;
            na::eventlog::Emit("native11_relative",
                               "learned frame=%llu world{slot=%d places=%u at=%u,%u form=%d} projection{slot=%d size=%u at=%u copies=%u layout=%s reversed=%d}",
                               static_cast<unsigned long long>(g_frame), static_cast<int>(learned.world_binding), learned.witnesses,
                               learned.witness[0].offset, learned.witness[1].offset, static_cast<int>(learned.witness[0].form),
                               static_cast<int>(learned.projection_binding), learned.projection_size, learned.projection_offset,
                               learned.projection_copies, learned.projection_layout == camera::Layout::RowMajor ? "row" : "column",
                               learned.reversed ? 1 : 0);
        } else {
            ++g_stats.relative_learn_failed; // a projection, but no world range witnessed a position on enough draws
            g_rel_wait = 64;
        }
        return;
    }
    if (g_rel_wait) { --g_rel_wait; return; }
    const bool lacks_position = !found || (cam.derived_inverse && camera::IsCameraRelative(cam.vp));
    if (!lacks_position) return;
    if (g_rel_learned) {
        // A learned layout that stops giving votes: back to the seed first. It costs nothing to
        // try, and learning starts again from it if it stays silent too.
        if (g_rel_silent < 2) return;
        g_rel_layout = wwii::RelativeSeedLayout();
        g_rel_follow.Forget();
        g_rel_learned = false;
        g_rel_silent = 0;
        return;
    }
    if (g_rel_silent < 8) return;
    const Selection& s = g_model.Current();
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : s.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : s.color_info.height;
    std::vector<camera::AdmissionBlock> blocks;
    std::vector<size_t> source;
    std::vector<const CameraUpload*> uploads;
    SceneBlocks(g_model.SceneCameraBindings(), blocks, source, uploads);
    if (g_rel_learner.FindProjection(blocks, w, h)) return;
    g_rel_wait = 64; // not a camera-relative scene, or no block that says which matrix is this frame's
    if (g_rel_learner.ambiguous()) {
        ++g_stats.relative_ambiguous;
        na::eventlog::Emit("native11_relative", "projection_ambiguous frame=%llu: blocks hold several different camera-relative scene projections and none holds exactly one",
                           static_cast<unsigned long long>(g_frame));
    }
}

// Diagnostics for a camera miss (under g_mu), at most every 5 s: what the scene draws read and why
// each candidate was turned down, so one run names the failing link.
// One summary event, plus one event per candidate with the first 1 KB of its bound bytes in hex
// for the first four rounds and then once a minute (offline match against the WWII layouts).
uint64_t g_cam_diag_tick = 0;

uint32_t g_cam_diag_rounds = 0;
constexpr uint32_t kSplitRuns = 120;       // frames timed in one run of the game
constexpr uint64_t kSplitFirstMs = 8000;   // after the scene is first known, and after the level changes
constexpr uint64_t kSplitApartMs = 10000;

// native11_cpu_frame_split: one line every 10 s, from the totals since the line before.
struct CpuSplitMark {
    uint64_t tick = 0, present = 0, frame = 0, frames = 0, driver = 0, ours = 0, camera = 0, timed = 0;
    uint64_t calls[uint32_t(CallKind::Count)]{}, ticks[uint32_t(CallKind::Count)]{};
    uint64_t asked[uint32_t(RepeatKind::Count)]{}, same[uint32_t(RepeatKind::Count)]{};
} g_cpu_mark;

// Every 10 s: where the game's Present thread spends a frame, from the totals since the last line.
void CpuSplitLine()
{
    auto& k = g_cpu_mark;
    const uint64_t now = GetTickCount64();
    if (!k.tick) { k.tick = now; return; }
    if (now - k.tick < kSplitApartMs) return;
    const double tsc_ms = TscPerMs();
    const uint64_t present = g_cpu_present_tsc.load(), frame = g_cpu_frame_tsc.load(), frames = g_cpu_frames.load();
    const uint64_t driver = g_tsc_draw_driver.load(), ours = g_tsc_draw_ours.load(), camera = g_tsc_camera.load(), timed = g_timed_frames.load();
    if (tsc_ms > 0 && frames > k.frames && timed > k.timed) {
        const double n = double(frames - k.frames), nt = double(timed - k.timed);
        const double frame_ms = double(frame - k.frame) / tsc_ms / n, present_ms = double(present - k.present) / tsc_ms / n;
        const double driver_ms = double(driver - k.driver) / tsc_ms / nt, ours_ms = double(ours - k.ours) / tsc_ms / nt;
        const double camera_ms = double(camera - k.camera) / tsc_ms / nt;
        const double rest = frame_ms - present_ms - driver_ms - ours_ms - camera_ms;
        char other[320];
        double other_ms = 0;
        for (uint32_t i = 0, at = 0; i < std::size(k.calls); ++i) {
            const double kind_ms = double(g_call_totals[i].ticks.load(std::memory_order_relaxed) - k.ticks[i]) / tsc_ms / nt;
            other_ms += kind_ms;
            const int w = std::snprintf(other + at, sizeof other - at, "%s%s=%.0f/%.3f", i ? " " : "", kCallNames[i],
                                        double(g_call_totals[i].calls.load(std::memory_order_relaxed) - k.calls[i]) / nt, kind_ms);
            if (w > 0) at = (std::min)(at + uint32_t(w), uint32_t(sizeof other) - 1);
        }
        char repeats[160];
        for (uint32_t i = 0, at = 0; i < std::size(k.asked); ++i) {
            const int w = std::snprintf(repeats + at, sizeof repeats - at, "%s%s=%.0f/%.0f", i ? " " : "", kRepeatNames[i],
                                        double(g_repeat_totals[i].same.load(std::memory_order_relaxed) - k.same[i]) / nt,
                                        double(g_repeat_totals[i].asked.load(std::memory_order_relaxed) - k.asked[i]) / nt);
            if (w > 0) at = (std::min)(at + uint32_t(w), uint32_t(sizeof repeats) - 1);
        }
        na::eventlog::Emit("native11_cpu_frame_split",
            "block_rate=%u scene=%ux%u frames=%llu frame_ms=%.3f fps=%.1f in_present_ms=%.3f draw_calls_driver_ms=%.3f our_draw_hooks_ms=%.3f "
            "our_camera_ms=%.3f game_and_other_calls_ms=%.3f our_other_hooks_ms=%.3f other_calls{%s} repeats{%s} timed_frames=%llu present_clock=%s proxy_frames=%llu "
            "why=\"the game's Present thread per frame, averaged over the last 10 s: frame_ms and in_present_ms (blocked inside the real Present) "
            "from every frame; draw_calls_driver_ms (inside the game's draw calls), our_draw_hooks_ms and our_camera_ms from one frame in eight; "
            "game_and_other_calls_ms is the rest: the game's own work plus every non-draw D3D11 call (state, Map, copies) and our hooks on them; "
            "our_other_hooks_ms is our work in front of those calls and other_calls{kind=calls a frame/ms} its parts, from the same frames "
            "(uploads hold the camera's part too while a camera is looked for); repeats{kind=same/all a frame} says how many of the textures, "
            "targets and depth states bound were in that place already, so that the driver was asked again for a known answer\"",
            g_coarse.load(std::memory_order_relaxed), g_sel_depth_w.load(std::memory_order_relaxed), g_sel_depth_h.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(frames - k.frames), frame_ms, frame_ms > 0 ? 1000.0 / frame_ms : 0.0, present_ms, driver_ms, ours_ms,
            camera_ms, rest, other_ms, other, repeats, static_cast<unsigned long long>(timed - k.timed),
            g_proxy_clock_frames.load(std::memory_order_relaxed) ? "dx11_proxy_overlay" : "present_hook",
            static_cast<unsigned long long>(g_proxy_clock_frames.load(std::memory_order_relaxed)));
    }
    k = {now, present, frame, frames, driver, ours, camera, timed, {}, {}, {}, {}};
    for (uint32_t i = 0; i < std::size(k.calls); ++i) {
        k.calls[i] = g_call_totals[i].calls.load(std::memory_order_relaxed);
        k.ticks[i] = g_call_totals[i].ticks.load(std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < std::size(k.asked); ++i) {
        k.asked[i] = g_repeat_totals[i].asked.load(std::memory_order_relaxed);
        k.same[i] = g_repeat_totals[i].same.load(std::memory_order_relaxed);
    }
}

// `ws` and `ps`: the slots the relative layout names for the world range and the projection range.
void RememberSplitDraw(const Event& e, int ws, int ps, const CameraUpload& world, const CameraUpload& projection)
{
    const BindingKey world_binding{e.cb[ws], ws, e.cb_first[ws], e.cb_count[ws]};
    const BindingKey projection_binding{e.cb[ps], ps, e.cb_first[ps], e.cb_count[ps]};
    if (world.bytes != g_split_draw.world || projection.bytes != g_split_draw.projection ||
        world_binding != g_split_draw.world_binding || projection_binding != g_split_draw.projection_binding) {
        g_split_draw = {world.bytes, projection.bytes, world_binding, projection_binding, nullptr};
        SplitKey key{};
        size_t start = 0, length = 0;
        if (!UploadRange(world, e.cb_first[ws], e.cb_count[ws], start, length) ||
            !UploadRange(projection, e.cb_first[ps], e.cb_count[ps], start, length)) return;
        if (!MakeSplitKey(g_rel_layout, world.bytes->data(), world.bytes->size(), e.cb_first[ws] - world.first_constant, e.cb_count[ws],
                          projection.bytes->data(), projection.bytes->size(), e.cb_first[ps] - projection.first_constant, e.cb_count[ps], key)) return;
        auto [it, inserted] = g_split_votes.try_emplace(key);
        if (inserted) {
            it->second.projection = {e.cb[ps], ps, e.cb_first[ps], e.cb_count[ps], projection.version, 0};
            it->second.projection_upload = projection;
            it->second.world_buffer = e.cb[ws];
        }
        g_split_draw.vote = &it->second;
    }
    if (g_split_draw.vote) ++g_split_draw.vote->draws;
}
} // namespace

namespace provider11 {
void LearnLargeCbWindows()
{
    if (g_large_cb_windows.empty()) return;
    decltype(g_large_cb_windows) next;
    const auto& selection = g_model.Current();
    auto bindings = g_model.SceneCameraBindings();
    // Prefer the binding that supplied a qualified camera. Remaining ranges
    // must be used by a meaningful share of scene draws, not one object draw.
    const auto camera = [&](const auto& binding) {
        return binding.buffer == selection.camera_cb && binding.slot == selection.camera_slot &&
               binding.first == g_camera_first && binding.count == g_camera_num;
    };
    std::stable_partition(bindings.begin(), bindings.end(), camera);
    for (const auto& binding : bindings) {
        if (next.size() >= kMaxCandidates && !next.count(binding.buffer)) continue;
        if (!binding.count || binding.count > kLargeCbWindowBytes / 16 ||
            binding.first > UINT32_MAX / 16 - binding.count ||
            !g_large_cb_windows.count(binding.buffer) ||
            (!camera(binding) && binding.draws * uint64_t{4} < g_model.SceneDrawsThisFrame())) continue;
        const uint32_t begin = binding.first * 16;
        const uint32_t length = binding.count * 16;
        const uint32_t padding = std::min(kLargeCbDriftBytes, (kLargeCbWindowBytes - length) / 2);
        const uint32_t window_begin = begin > padding ? begin - padding : 0;
        const uint32_t trailing = std::min(padding, UINT32_MAX - begin - length);
        next[binding.buffer].Remember({window_begin, begin + length + trailing - window_begin});
    }
    // The same ring can alternate between disjoint regions. Keep recent
    // windows behind this frame's strongest evidence, within the copy budget.
    for (auto& [id, windows] : next) {
        const auto& previous = g_large_cb_windows.at(id);
        for (size_t i = 0; i < previous.count; ++i) windows.Remember(previous.ranges[i]);
    }
    g_large_cb_windows.swap(next);
}

// VARIANT: camera11/held (when it applies)
// True when this frame's scene draws bound the held camera's buffer at that slot with at least one
// range that could not be read here. That is the only miss a held camera covers: the game drew
// with constants we could not see, at the place its camera comes from. A frame on which every such
// range was read and none gave a camera (contradicting positions, a matrix that does not fit the
// picture) is evidence, and stays a miss.
bool HeldCameraUnreadable(Id buffer, int slot)
{
    for (const auto& b : g_model.SceneCameraBindings()) {
        if (b.buffer != buffer || b.slot != slot) continue;
        const auto it = g_scene_uploads.find({b.buffer, b.slot, b.first, b.count});
        if (it == g_scene_uploads.end() || it->second.version != b.version || !it->second.bytes) return true;
        size_t start = 0, length = 0;
        if (!UploadRange(it->second, b.first, b.count, start, length)) return true;
    }
    return false;
}

bool CameraNow(CameraPick* out, const CameraUpload** upload_out, uint64_t* version_out,
               PoseCheck& result, std::optional<CameraFacts::RelativePose>& split_pose)
{
    const bool found = CameraSearch(out, upload_out, version_out, result, split_pose);
    LearnRelativeLayout(found, *out);
    if (!found) return false;
    // What the shared rules need to know about this game, whichever rule found the camera.
    if (out->camera_relative) g_no_inverse.PositionWitnessed(); // the game shows where the camera is
    g_no_inverse.Remember(out->vp, result == PoseCheck::Generic, g_frame);
    return true;
}

void CountPoseCheck(PoseCheck result)
{
    switch (result) {
    case PoseCheck::NoPacket: ++g_stats.pose_no_packet; break;
    case PoseCheck::Extent: ++g_stats.pose_extent; break;
    case PoseCheck::Repeat: ++g_stats.pose_repeat; break;
    case PoseCheck::Origin: ++g_stats.pose_origin; break;
    case PoseCheck::Shape: ++g_stats.pose_shape; break;
    case PoseCheck::Native: ++g_stats.pose_native; break;
    case PoseCheck::Legacy: ++g_stats.pose_legacy; break;
    case PoseCheck::Generic: ++g_stats.pose_generic; break;
    case PoseCheck::NoInverse: ++g_stats.pose_no_inverse; break;
    case PoseCheck::Started: ++g_stats.pose_started; break;
    case PoseCheck::Continued: ++g_stats.pose_continued; break;
    }
}

void DiagnoseCameraMiss()
{
    const uint64_t now = GetTickCount64();
    if (g_cam_diag_tick && now - g_cam_diag_tick < 5000) return;
    g_cam_diag_tick = now;
    const bool dump = g_cam_diag_rounds < 4 || g_cam_diag_rounds % 12 == 0;
    ++g_cam_diag_rounds;
    const Selection& s = g_model.Current();
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : s.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : s.color_info.height;
    const auto cands = g_model.SceneCameraBindings();
    na::eventlog::Emit("native11_cam",
                       "frame=%llu colour=%ux%u fmt=%u depth=%ux%u fmt=%u scene_vp=%.0fx%.0f+%.0f+%.0f decode_wh=%ux%u scene_draws=%u "
                       "cb_bindings=%zu ranked=%zu searched=%zu kept_buffers=%zu draw_snapshots=%zu learned_cb=%d large_mapped_buffers=%zu",
                       static_cast<unsigned long long>(g_frame), s.color_info.width, s.color_info.height, s.color_info.format,
                       s.depth_info.width, s.depth_info.height, s.depth_info.format, g_scene_vp_w, g_scene_vp_h, g_scene_vp_x,
                       g_scene_vp_y, w, h, g_model.SceneDrawsThisFrame(), g_model.CbSceneBindings(), g_model.RankedCandidates(),
                       cands.size(), g_cb_latest.size(), g_scene_uploads.size(), s.camera_cb ? 1 : 0, g_large_cb_windows.size());
    { // the relative vote (camera/relative): how the scene's draws spread over the places they were drawn from
        uint32_t cast = 0, most = 0, second = 0;
        const SplitKey* leader = nullptr;
        for (const auto& [key, vote] : g_split_votes) {
            cast += vote.draws;
            if (vote.draws > most) { second = most; most = vote.draws; leader = &key; }
            else second = (std::max)(second, vote.draws);
        }
        na::eventlog::Emit("native11_cam", "votes=%zu draws_that_vote=%u leader=%u second=%u scene_draws=%u leader_place=%.3f,%.3f,%.3f needed=an eighth of the scene's draws",
                           g_split_votes.size(), cast, most, second, g_model.SceneDrawsThisFrame(), leader ? leader->second[0] : 0.0,
                           leader ? leader->second[1] : 0.0, leader ? leader->second[2] : 0.0);
    }
    int rank = 0;
    for (const auto& c : cands) {
        if (++rank > 12) break;
        const uint32_t first = c.first, count = c.count, draws = c.draws, versions = 1;
        const uint32_t version = c.version;
        const bool used = true;
        const auto latest = g_cb_latest.find(c.buffer);
        const size_t kept = latest == g_cb_latest.end() ? 0 : (latest->second.primary.bytes ? latest->second.primary.bytes->size() : 0);
        const uint32_t latest_version = latest == g_cb_latest.end() ? 0 : latest->second.primary.version;
        const CameraUpload* upload = nullptr;
        const char* source = "no_draw_snapshot";
        const auto snap = g_scene_uploads.find({c.buffer, c.slot, c.first, c.count});
        if (snap != g_scene_uploads.end() && snap->second.version == version && snap->second.bytes) {
            upload = &snap->second; source = "scene_draw";
        }
        const char* why = "-";
        const char* generic = "-";
        size_t bound_len = 0;
        std::vector<uint8_t> bound;
        if (upload) {
            size_t start = 0, length = 0;
            if (UploadRange(*upload, first, count, start, length))
                bound.assign(upload->bytes->data() + start, upload->bytes->data() + start + length);
            bound_len = bound.size();
            if (bound.empty()) why = "range_outside_kept_bytes";
            else {
                wwii::SceneCamera scene;
                wwii::DecodeSceneCamera(bound, static_cast<uint32_t>(bound.size()), w, h, scene, &why);
                const CameraPick p = FindCamera(bound, g_frame + 1);
                generic = p.found ? "vp+inverse" : "none";
            }
        }
        const int stage_ps = c.slot >= kPsCbBase;
        na::eventlog::Emit("native11_cam",
                           "cand=%d cb=%llx stage=%s slot=%d draws=%u versions=%u used=%d bind_first=%u bind_count=%u kept=%zu "
                           "version=%u latest_version=%u bytes=%s bound=%zu wwii_decode=%s generic=%s captured_first=%u",
                           rank, static_cast<unsigned long long>(c.buffer), stage_ps ? "ps" : "vs",
                           stage_ps ? c.slot - kPsCbBase : c.slot, draws, versions, used ? 1 : 0, first, count, kept, version,
                           latest_version, source, bound_len, why, generic, upload ? upload->first_constant : 0u);
        if (dump && !bound.empty()) {
            static const char hex[] = "0123456789abcdef";
            const size_t n = (std::min)(bound.size(), size_t(1024));
            std::string text(n * 2, '0');
            for (size_t i = 0; i < n; ++i) { text[2 * i] = hex[bound[i] >> 4]; text[2 * i + 1] = hex[bound[i] & 15]; }
            na::eventlog::Emit("native11_cam_bytes", "cand=%d cb=%llx len=%zu hex=%s", rank,
                               static_cast<unsigned long long>(c.buffer), bound.size(), text.c_str());
        }
    }
}

// Hands this frame's scene to the consumer, before the game's first read of the scene colour (or
// before the list / HUD draw that holds it). Under g_mu (`lk`), on the immediate context's thread,
// before the read is forwarded. g_mu is let go during the callback so the game's other threads never
// wait behind it; the facts handed over are copies or references we hold.
void ReadWorldProbe(ID3D11DeviceContext* c, WorldProbe& probe)
{
    Inside own;
    uint64_t tag = 0;
    referee::WorldGrid cells;
    if (!probe.Poll(c, tag, cells)) return;
    using V = referee::WorldCheck::Verdict;

    const V verdict = g_route.check.Sampled(tag, cells, GetTickCount64());
    if (verdict == V::None) return;
    if (g_route.check.WithdrewChoice())
        referee_ledger::WorldInquiry(g_route.check, false, "choice withdrawn", "the delivered world failed its comparison");
    if (verdict == V::Passed) {
        g_route.steady_frame = g_frame;
        referee_ledger::WorldInquiry(g_route.check, false, "settled", "the world matched its reference pictures");
    } else if (verdict == V::NextInputs) {
        referee_ledger::WorldInquiry(g_route.check, false, "check chosen", "try the next remaining input recipe with the same comparison");
    }

    na::eventlog::Emit("native11_world_check", "frame=%llu verdict=%s inputs=%s differs=%.3f moved=%.3f looks=%u",
        (unsigned long long)g_frame,
        verdict == V::Passed ? (g_route.check.Coarse() ? "right(coarse comparison, view moving)" : "right") :
        verdict == V::Inconclusive ? "waiting-for-comparable-pictures" :
        verdict == V::Retry ? "look-again" : verdict == V::NextInputs ? "wrong:next-inputs" : "wrong:every-way",
        referee::Name(g_route.check.Inputs()), g_route.check.LastFraction(), g_route.check.LastMotion(), g_route.check.Looks());
}

gpu_split::Part SplitPartOf(const Ctx* x)
{
    using gpu_split::Part;
    if (g_split.handed) return Part::AfterDraws;
    const Id depth = g_sel_depth.load(std::memory_order_relaxed), second = g_sel_depth2.load(std::memory_order_relaxed);
    const bool scene_depth = x->depth && (x->depth == depth || (second && x->depth == second));
    if (!x->rt0) return scene_depth ? Part::SceneDepth : Part::Shadow;
    if (x->depth && !scene_depth) return Part::Shadow;
    if (x->coarse_rate || (!g_coarse.load(std::memory_order_relaxed) && x->vpj_want)) return Part::Scene;
    if (!x->depth_test && x->draw_vertices && x->draw_vertices <= kFullScreenPassVertices) return Part::Screen;
    if (x->rt_count > 1) return Part::SeveralTargets;
    if (x->rt0 != g_sel_color.load(std::memory_order_relaxed)) return Part::OtherTarget;
    return x->depth_test ? Part::OtherScene : Part::NoDepthTest;
}

// At the game's Present, before anything of ours: the timed frame ends, or an earlier one is read.
void SplitPresent(ID3D11Device* device)
{
    auto& s = g_split;
    if (s.device != device) { s.split.Forget(); s.device = device; }
    if (s.split.Idle()) return;
    Inside in;
    ComPtr<ID3D11DeviceContext> c;
    device->GetImmediateContext(&c);
    if (s.split.Active()) { s.split.End(c.Get()); return; }
    gpu_split::Split::Result r;
    if (!s.split.Poll(c.Get(), r)) return;
    if (r.failed) {
        na::eventlog::Emit("native11_gpu_frame_split", "frame=%llu not measured why=\"%s\"", static_cast<unsigned long long>(s.frame), r.failed);
        return;
    }
    na::eventlog::Emit("native11_gpu_frame_split",
        "frame=%llu block_rate=%u scene=%ux%u whole_ms=%.3f frame_apart_ms=%.3f marks=%u %s "
        "why=\"the parts add up to the card's whole frame; scene_in_blocks is what the level makes cheaper (at DLAA: what it would), "
        "other_target, no_depth_test, several_targets and other_scene are scene work still shaded per pixel, by reason; many corners and few pixels "
        "means geometry, which no level changes; a part also holds the copies, clears and idle moments that follow it\"",
        static_cast<unsigned long long>(s.frame), s.level, s.width, s.height, r.whole_ms, r.apart_ms, r.marks, gpu_split::Describe(r).c_str());
    const auto m = [](uint64_t v) { return double(v) / 1e6; };
    na::eventlog::Emit("native11_pipeline_stats",
        "frame=%llu block_rate=%u scene=%ux%u whole{ia_vertices_m=%.3f ia_primitives_m=%.3f vs_m=%.3f ps_m=%.3f clip_in_m=%.3f clip_out_m=%.3f cs_m=%.3f} "
        "scene_in_blocks{ia_vertices_m=%.3f ia_primitives_m=%.3f vs_m=%.3f ps_m=%.3f clip_in_m=%.3f clip_out_m=%.3f} "
        "why=\"the card's own counters (D3D11 pipeline statistics) over the same timed frame as native11_gpu_frame_split; vs below ia_vertices "
        "means vertices reused from the card's cache; clip_out well below clip_in means most triangles are thrown away before any pixel\"",
        static_cast<unsigned long long>(s.frame), s.level, s.width, s.height, m(r.counters.ia_vertices), m(r.counters.ia_primitives), m(r.counters.vs),
        m(r.counters.ps), m(r.counters.c_invocations), m(r.counters.c_primitives), m(r.counters.cs), m(r.scene.ia_vertices), m(r.scene.ia_primitives),
        m(r.scene.vs), m(r.scene.ps), m(r.scene.c_invocations), m(r.scene.c_primitives));
}

// At the end of the same Present: maybe time the next frame.
void SplitFrame(ID3D11Device* device, bool scene_known)
{
    auto& s = g_split;
    s.handed = false;
    if (s.on.load(std::memory_order_relaxed) && scene_known) CpuSplitLine();
    if (!s.on.load(std::memory_order_relaxed) || !scene_known || s.runs >= kSplitRuns || !s.split.Idle()) return;
    const uint64_t now = GetTickCount64();
    const uint32_t level = g_coarse.load(std::memory_order_relaxed);
    if (level != s.seen_level) { s.seen_level = level; s.next_tick = now + kSplitFirstMs; return; }
    if (now < s.next_tick) return;
    s.next_tick = now + kSplitApartMs;
    ++s.runs;
    s.frame = g_frame;
    s.level = level;
    s.width = g_sel_depth_w.load(std::memory_order_relaxed);
    s.height = g_sel_depth_h.load(std::memory_order_relaxed);
    Inside in;
    ComPtr<ID3D11DeviceContext> c;
    device->GetImmediateContext(&c);
    if (!s.split.Begin(device, c.Get()))
        na::eventlog::Emit("native11_gpu_frame_split", "frame=%llu not measured why=\"the graphics card gave no timestamp queries\"", static_cast<unsigned long long>(s.frame));
}

// WHY log, once per frame under g_mu: how often a scene draw's records were where the draw before it had left them.
void SayDrawRecords()
{
    static uint32_t frames = 0, windows = 0;
    if (++frames < 600) return;
    frames = 0;
    const auto [reused, found] = g_model.TakeRecordCounts();
    const bool on = g_quick_records.load(std::memory_order_relaxed);
    if (windows < 2 || windows % 30 == 0 || (g_copy_counts.copied && windows % 5 == 0))
        na::eventlog::Emit("native11_draw_records", "on=%d frames=600 binding_records{reused=%llu looked_up=%llu} upload_records{reused=%llu looked_up=%llu} "
                           "native11_lean_records{on=%d empty_tables_skipped=%llu driver_size_asks_skipped=%llu small_immediate_copies{total=%llu reused_storage=%llu}} "
                           "native11_lean_draw_events{on=%d viewports_in_event_lock=%llu sampler_asks_skipped=%llu} why=\"%s\"",
                           on ? 1 : 0, static_cast<unsigned long long>(reused), static_cast<unsigned long long>(found),
                           static_cast<unsigned long long>(g_places_reused), static_cast<unsigned long long>(g_places_found),
                           g_lean_records.load(std::memory_order_relaxed) ? 1 : 0,
                           static_cast<unsigned long long>(g_lean_tables_skipped.load(std::memory_order_relaxed)),
                           static_cast<unsigned long long>(g_lean_desc_skipped.load(std::memory_order_relaxed)),
                           static_cast<unsigned long long>(g_copy_counts.copied), static_cast<unsigned long long>(g_copy_counts.reused),
                           g_lean_events.load(std::memory_order_relaxed) ? 1 : 0,
                           static_cast<unsigned long long>(g_lean_vp_folded.load(std::memory_order_relaxed)),
                           static_cast<unsigned long long>(g_lean_policy_skipped.load(std::memory_order_relaxed)),
                           on ? "a scene draw with the same buffer and range in a slot as the draw before it updates the same record without searching for it; any other binding is looked up in full"
                              : "switched off ([diagnostics] dx11_quick_draw_records=0): every slot of every scene draw is looked up");
    if (windows < 3 || windows % 5 == 0) {
        const auto take = [](std::atomic<uint64_t>& n) { return static_cast<unsigned long long>(n.exchange(0, std::memory_order_relaxed)); };
        na::eventlog::Emit("native11_draw_runs", "on=%d draws_counted_only=%llu in_runs=%llu full_records=%llu "
                           "full_because{facts_changed=%llu something_else_looked=%llu another_thread_looked=%llu} not_offered_camera_search_on=%llu "
                           "why=\"since the last line: a draw with the same targets, depth use, viewport and jitter as the draw before it is only counted, "
                           "and the run is filed before anything reads the frame's record\"",
                           g_draw_runs.load(std::memory_order_relaxed) ? 1 : 0, take(g_runs_draws), take(g_runs_filed), take(g_runs_full),
                           take(g_runs_changed), take(g_runs_locked), take(g_runs_disturbed), take(g_runs_camera));
    }
    ++windows;
    g_places_reused = g_places_found = 0;
    g_copy_counts = {};
}

// Pin the immutable upload actually used by each scene range. A later upload
// or a different binding in the same ring cannot erase this draw's evidence.
void RememberSceneUploads(const Event& e, const std::vector<ExactRange>* exact)
{
    if (e.kind != Kind::Draw || !CameraTracking() || !g_model.IsSceneDraw(e)) return;
    TscScope timed(g_tsc_camera);
    const bool quick = g_quick_records.load(std::memory_order_relaxed);
    // Ranges read at this very draw stand for the draw's own upload version. The table (28 entries, each holding a
    // shared pointer) is built only for a draw that has exact ranges: built and torn down on every scene draw it cost
    // about a twentieth of the game thread's time on the 1,800-draw stand-in, and an empty table answers nothing.
    std::optional<std::array<CameraUpload, kCbBindSlots>> exact_upload;
    if ((exact && !exact->empty()) || !g_lean_records.load(std::memory_order_relaxed)) exact_upload.emplace();
    else g_lean_tables_skipped.fetch_add(1, std::memory_order_relaxed);
    if (exact && exact_upload) {
        for (const auto& r : *exact) {
            if (r.slot < 0 || r.slot >= kCbBindSlots || !r.upload.bytes || !e.cb[r.slot] ||
                r.upload.first_constant != e.cb_first[r.slot] ||
                r.upload.bytes->size() != size_t(e.cb_count[r.slot]) * 16) continue;
            (*exact_upload)[r.slot] = r.upload;
            (*exact_upload)[r.slot].version = g_model.CbVersion(e.cb[r.slot]);
        }
    }
    const auto upload_for = [&](int slot) -> const CameraUpload* {
        if (exact_upload && (*exact_upload)[slot].bytes) return &(*exact_upload)[slot];
        if (!quick) return UploadForDraw(e.cb[slot], e.cb_first[slot], e.cb_count[slot]);
        UploadPlace& p = g_upload_place[slot];
        if (p.cb != e.cb[slot]) { p = {}; p.cb = e.cb[slot]; }
        if (!p.latest && !(p.absent && p.added == g_uploads_added)) {
            const auto it = g_cb_latest.find(p.cb);
            p.absent = it == g_cb_latest.end();
            p.added = g_uploads_added;
            if (!p.absent) p.latest = &it->second;
        }
        return p.latest ? UploadFrom(*p.latest, g_model.CbVersionAt(slot, p.cb), e.cb_first[slot], e.cb_count[slot]) : nullptr;
    };
    const CameraUpload* split[2]{};
    const int ws = static_cast<int>(g_rel_layout.world_binding), ps = static_cast<int>(g_rel_layout.projection_binding);
    // While the layout is being learned: this draw takes part if it binds the projection range found.
    const bool learning = g_rel_learner.armed();
    const int lp = learning ? static_cast<int>(g_rel_learner.projection_binding()) : -1;
    bool learn_draw = false;
    for (int slot = 0; slot < kCbBindSlots; ++slot) {
        if (!e.cb[slot]) continue;
        const auto* upload = upload_for(slot);
        if (!upload || !upload->bytes) continue;
        UploadPlace& p = g_upload_place[slot];
        if (quick && p.kept && p.cb == e.cb[slot] && p.first == e.cb_first[slot] && p.count == e.cb_count[slot]) {
            CameraUpload& kept = *p.kept;
            if (kept.version != upload->version || kept.bytes != upload->bytes || kept.first_constant != upload->first_constant ||
                kept.windowed != upload->windowed) kept = *upload;
            ++g_places_reused;
        } else {
            CameraUpload& kept = g_scene_uploads[{e.cb[slot], slot, e.cb_first[slot], e.cb_count[slot]}];
            kept = *upload;
            if (quick) {
                if (p.cb != e.cb[slot]) { p = {}; p.cb = e.cb[slot]; }
                p.first = e.cb_first[slot];
                p.count = e.cb_count[slot];
                p.kept = &kept;
            }
            ++g_places_found;
        }
        if (slot == ws) split[0] = upload;
        else if (slot == ps) split[1] = upload;
        if (slot == lp) {
            size_t start = 0, length = 0;
            learn_draw = UploadRange(*upload, e.cb_first[slot], e.cb_count[slot], start, length) &&
                         length == g_rel_learner.projection_size();
        }
    }
    if (split[0] && split[1] && !g_derive_down) RememberSplitDraw(e, ws, ps, *split[0], *split[1]);
    if (!learn_draw) return;
    for (int slot = 0; slot < kCbSlots; ++slot) { // vertex ranges: a world transform is a vertex input
        if (slot == lp || !e.cb[slot]) continue;
        const auto* upload = upload_for(slot);
        size_t start = 0, length = 0;
        if (!upload || !UploadRange(*upload, e.cb_first[slot], e.cb_count[slot], start, length)) continue;
        g_rel_learner.NoteDraw(static_cast<uint64_t>(slot), upload->bytes->data() + start, length);
    }
}
} // namespace provider11

} // namespace na::native11
