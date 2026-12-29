// C13: discovery heuristics, checked against
// their claimed sources (2026-10-25):
//  - Depth: ReShade's generic_depth add-on (crosire/reshade,
//    examples/09-depth/generic_depth_addon.cpp, BSD-3), reproduced exactly in
//    its default modes: prefer_vertices ranking, similar_aspect_ratio filter
//    (|aspect delta| <= 0.1 and 0.5 <= screen/buffer ratio <= 1.85 per axis),
//    skip buffers with no draws (or <= 3 vertices and no indirect draws) or
//    first used in the previous frame, skip "frames" with one depth-stencil and
//    <= 8 draws, best clear segment by vertices.
//  - Pre-HUD boundary: NOT from Special K or Luma (both mark HUD shaders by
//    hand / per-game hashes). Our own hint: the first alpha-blended,
//    depth-disabled draw after 3D draws in a recording. Unproven; ranking only.
//  - Per-frame camera block: our own hint (UEVR uses Unreal's reflection,
//    3Dmigoto relies on manual shader hunting): the root CBV range bound while
//    the most draws are issued is the per-frame view block, since object
//    constants change every draw or two.
// Unlike SubmissionEvidence, nothing here rejects a frame or recording outright:
// unknown pipelines, dispatches, copies or truncated ops weaken a candidate's
// reasons, they never zero the ranking. Rankings are acquisition priorities and
// diagnostics, never proof; qualification stays with the classifier checks.
#pragma once
#include "capture_decoder.hpp"
#include "scene_pick.hpp"
#include "core/presentation_extent.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <tuple>
#include <vector>

namespace na::discovery {

struct ExecutionIdentity {
    uint64_t queue{}, ticket{}, list{}, generation{};
    uint64_t first_write{}, last_write{}; // op indices within that recording
    uint64_t scene_end{}, hud_begin{};    // recording boundaries (0 = not observed)
};

struct DepthCandidate {
    uint64_t resource{};
    uint32_t width{}, height{}, format{};
    uint64_t draws{}, vertices{}, clears{}, mid_frame_clears{}, best_segment_draws{};
    bool aspect_match{}, exact_match{}, swapchain_known{};
    bool drew_color{};
    double score{};
    ExecutionIdentity last;
    std::vector<std::string> reasons;
};

struct ColorCandidate {
    uint64_t resource{};
    uint32_t width{}, height{}, format{};
    uint64_t draws{}, vertices{}, hud_draws{};
    bool aspect_match{}, written_before_hud{}, receives_hud{};
    uint64_t paired_depth{};       // depth resource this target was drawn with most
    uint64_t paired_draws{};       // draws into this target with the selected (top-ranked) depth bound
    double score{};
    ExecutionIdentity last;
    std::vector<std::string> reasons;
};

struct CameraBlock {
    uint64_t resource{}, offset{};
    uint64_t draws{};      // draws issued while bound, in the frame
    uint64_t recordings{}; // recordings that bound it, in the frame
    double share{};        // draws / all draws in the frame
};

class UniversalHeuristics {
public:
    struct Metrics { uint64_t frames{}, executions{}, unmatched_lists{}, draws{}, hud_boundaries{}, unknown_pipelines{}; };

    void Consume(const DecodedBatch& b, const na_observe_status& status) {
        if (session_ != status.session || epoch_ != status.epoch) {
            const double max_ratio = max_ratio_;
            const bool camera_enabled = camera_enabled_;
            *this = UniversalHeuristics{};
            max_ratio_ = max_ratio;
            camera_enabled_ = camera_enabled;
            session_ = status.session;
            epoch_ = status.epoch;
        }
        if (!b.valid || b.header.session != session_ || b.header.epoch != epoch_) return;
        for (const auto& item : b.events) {
            const auto* p = b.bytes.data() + item.offset;
            switch (item.header.kind) {
            case NA_EV_RESOURCE_CREATED: {
                const auto e = Load<na_ev_resource_created>(p);
                if (resources_.size() < kMaxResources || resources_.count(e.resource)) resources_[e.resource] = e;
                break;
            }
            case NA_EV_PIPELINE_CREATED: {
                const auto e = Load<na_ev_pipeline_created>(p);
                if (pipelines_.size() < kMaxPipelines || pipelines_.count(e.pipeline))
                    pipelines_[e.pipeline] = {e.depth_enable, e.depth_write, e.blend_enable_mask,
                                              e.pipeline_kind == NA_PIPELINE_COMPUTE ||
                                                  (e.pipeline_kind == NA_PIPELINE_STREAM && e.stage_bytes[NA_STAGE_CS] != 0)};
                break;
            }
            case NA_EV_SWAPCHAIN_CREATED:
            case NA_EV_SWAPCHAIN_RESIZED: {
                uint32_t w = 0, h = 0;
                if (item.header.kind == NA_EV_SWAPCHAIN_CREATED) {
                    const auto e = Load<na_ev_swapchain_created>(p);
                    w = e.width;
                    h = e.height;
                } else {
                    const auto e = Load<na_ev_swapchain_resized>(p);
                    if(e.hresult<0)break; // Failed resize retains the old buffers and aspect.
                    ++resizes_;
                    recent_top_.Clear(); // frames of the old buffers say nothing about the scene pictures made now
                    w = e.width;
                    h = e.height;
                }
                if (w && h && w != NA_UNKNOWN_U32 && h != NA_UNKNOWN_U32) {
                    swap_w_ = w;
                    swap_h_ = h;
                }
                break;
            }
            case NA_EV_OBJECT_RETIRED: {
                const auto id = Load<na_ev_object_retired>(p).object;
                if (resources_.count(id)) {
                    retired_.push_back(id);
                    if (retired_.size() > 256) retired_.erase(retired_.begin());
                }
                resources_.erase(id);
                pipelines_.erase(id);
                recordings_.erase(id); // a command list the game let go: its recording goes with it
                frame_.depth.erase(id);
                frame_.color.erase(id);
                last_.depth.erase(id);
                last_.color.erase(id);
                PurgeCbv(frame_.cbv, id);
                PurgeCbv(last_.cbv, id);
                for (auto& rec : recordings_) {
                    PurgeCbv(rec.second.cbv_draws, id);
                    rec.second.spans.erase(id);
                    for (auto& table : rec.second.root_cbv)
                        for (auto it = table.begin(); it != table.end();)
                            it = it->second.first == id ? table.erase(it) : std::next(it);
                }
                break;
            }
            case NA_EV_LIST_RESET: {
                const auto e = Load<na_ev_list_reset_close>(p);
                Recording& r = recordings_[e.list];
                r = Recording{};
                r.generation = e.recording_generation;
                r.used = ++recording_seq_;
                Trim(e.list);
                break;
            }
            case NA_EV_LIST_OP: Op(Load<na_ev_list_op>(p), p); break;
            case NA_EV_QUEUE_EXECUTE: Execute(Load<na_ev_queue_execute>(p), p); break;
            case NA_EV_PRESENT: EndFrame(); break;
            default: break;
            }
        }
    }

    // ReShade generic_depth (default modes): candidates are depth-stencils used
    // in the scored frame that pass the filters; the best has the highest
    // prefer_vertices rank. Filtered buffers are still listed (score 0) with
    // the reason, for diagnostics.
    std::vector<DepthCandidate> RankDepth(size_t n) const {
        const Frame& f = Scored();
        std::vector<DepthCandidate> out;
        std::vector<size_t> compact;
        bool observed_broad = false;
        for (const auto& kv : f.depth) {
            DepthCandidate c{};
            const auto& t = kv.second;
            c.resource = kv.first;
            Describe(kv.first, c.width, c.height, c.format);
            c.draws = t.draws;
            c.vertices = t.vertices;
            c.clears = t.clears;
            c.mid_frame_clears = t.mid_clears;
            c.best_segment_draws = std::max(t.best_segment, t.segment);
            c.last = t.last;
            c.swapchain_known = swap_w_ && swap_h_;
            c.aspect_match = SimilarAspect(c.width, c.height);
            c.exact_match = c.swapchain_known && c.width == swap_w_ && c.height == swap_h_;
            c.drew_color = t.drew_color;
            bool eligible = true;
            if (t.draws == 0 || (t.vertices <= 3 && t.indirect == 0)) {
                eligible = false;
                c.reasons.emplace_back("No draws (or <= 3 vertices and no indirect draws) this frame");
            }
            const auto first = first_used_.find(kv.first);
            if (have_last_ && first != first_used_.end() && frame_index_ <= first->second + 1) {
                eligible = false;
                c.reasons.emplace_back("First used in the previous frame (generic_depth waits one frame)");
            }
            if (!c.swapchain_known) c.reasons.emplace_back("Swapchain size unknown; aspect filter not applied");
            else if (!c.aspect_match) {
                eligible = false;
                c.reasons.emplace_back("Fails generic_depth similar-aspect filter (shadow/cube/half-res buffer)");
            } else c.reasons.emplace_back(c.exact_match ? "Swapchain-sized depth-stencil" : "Passes generic_depth similar-aspect filter");
            if (c.mid_frame_clears) c.reasons.emplace_back("Cleared after geometry; best segment kept by vertices");
            if (!t.depth_known) c.reasons.emplace_back("Some draws used unobserved pipelines; depth write assumed from bound DSV");
            // prefer_vertices: vertices unless indirect draws are >= a third of draws.
            const bool by_vertices = t.indirect < t.draws / 3;
            c.score = !eligible ? 0.0 : (by_vertices ? static_cast<double>(t.vertices) : static_cast<double>(t.draws)) + 1.0;
            if (eligible && t.compact_draws == t.draws) compact.push_back(out.size());
            observed_broad |= eligible && t.broad_draws > 8;
            out.push_back(std::move(c));
        }
        if (observed_broad) {
            for (const auto index : compact) {
                auto& c = out[index];
                c.score = 0;
                c.reasons.emplace_back("Only a compact viewport with a broader observed candidate");
            }
        }
        // Equal geometry can appear first in a depth-only pass and again
        // with colour. Resource allocation order cannot tell those apart.
        std::stable_sort(out.begin(), out.end(), [](const DepthCandidate& a, const DepthCandidate& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.score > 0 && a.drew_color && !b.drew_color;
        });
        if (out.size() > n) out.resize(n);
        return out;
    }

    // Secondary discovery path. These paired buffers stay provisional until
    // the existing native reader challenge reaches the presented rectangle.
    std::pair<uint64_t, uint64_t> ScreenRegionPair() const {
        const auto& f = Scored();
        std::pair<uint64_t, uint64_t> best{};
        uint64_t best_vertices = 0, best_draws = 0, best_order = 0;
        bool best_float = false;
        const auto single_image = [this](const auto& r) {
            return r.dimension == 3 && (r.sample_count == 1 || take_multisampled_) && r.depth_or_array == 1 && r.mip_levels == 1;
        };
        for (const auto& c : f.color) {
            const auto ci = resources_.find(c.first);
            if (ci == resources_.end() || !single_image(ci->second)) continue;
            const auto& image = ci->second;
            if (SimilarAspect(uint32_t(image.width), image.height) ||
                !PlacedOrStretched(uint32_t(image.width), image.height)) continue;
            const bool float_color = image.format == 2 || image.format == 10 || image.format == 26;
            for (const auto& paired : c.second.with_depth) {
                const auto di = resources_.find(paired.first);
                const auto observed = f.depth.find(paired.first);
                if (paired.second <= 8 && (observed == f.depth.end() || !observed->second.indirect)) continue; // one indirect draw can be a whole scene
                if (di == resources_.end() || observed == f.depth.end() || !single_image(di->second) ||
                    di->second.width != image.width || di->second.height != image.height) continue;
                const auto& depth = observed->second;
                if (depth.vertices <= 3 && !depth.indirect) continue;
                const uint64_t vertices = depth.vertices ? depth.vertices : depth.draws;
                const uint64_t order = c.second.last.ticket;
                if (best.first && vertices < best_vertices) continue;
                if (best.first && vertices == best_vertices &&
                    std::make_tuple(float_color, paired.second, order) <=
                    std::make_tuple(best_float, best_draws, best_order)) continue;
                best = {paired.first, c.first};
                best_vertices = vertices;
                best_draws = paired.second;
                best_float = float_color;
                best_order = order;
            }
        }
        return best;
    }

    // WHY log (the DX12 side of native11's FrameModel::RefusedScene): the biggest pair that is drawn
    // like a scene, is not the screen's shape, and cannot be taken as a picture placed inside the
    // screen, with what stood in the way. No behaviour depends on it.
    struct RefusedRegion {
        enum class Why : uint8_t { None, Multisampled } why = Why::None;
        uint32_t width = 0, height = 0, samples = 1;
        uint64_t vertices = 0;
    };
    // VARIANT: referee/centred-samples (host_dx12/game_msaa.hpp): its samples are drawn at the pixel centre now, so a
    // multisampled picture is as good as a plain one.
    void TakeMultisampled(bool on) { take_multisampled_ = on; }
    RefusedRegion RefusedScreenRegion() const {
        const auto& f = Scored();
        RefusedRegion out;
        if (!swap_w_ || !swap_h_) return out;
        const auto flat = [](const auto& r) { return r.dimension == 3 && r.depth_or_array == 1 && r.mip_levels == 1; };
        for (const auto& c : f.color) {
            const auto ci = resources_.find(c.first);
            if (ci == resources_.end() || !flat(ci->second)) continue;
            const auto& image = ci->second;
            const uint32_t w = uint32_t(image.width), h = image.height;
            if (image.width > swap_w_ || h > swap_h_ || SimilarAspect(w, h)) continue;
            const bool placed = PlacedOrStretched(w, h);
            for (const auto& paired : c.second.with_depth) {
                const auto di = resources_.find(paired.first);
                const auto observed = f.depth.find(paired.first);
                if (paired.second <= 8 && (observed == f.depth.end() || !observed->second.indirect)) continue; // one indirect draw can be a whole scene
                if (di == resources_.end() || observed == f.depth.end() || !flat(di->second) ||
                    di->second.width != image.width || di->second.height != image.height) continue;
                const auto& depth = observed->second;
                if (depth.vertices <= 3 && !depth.indirect) continue;
                const uint32_t samples = (std::max)(uint32_t(image.sample_count), uint32_t(di->second.sample_count));
                const auto why = placed && samples > 1 && !take_multisampled_ ? RefusedRegion::Why::Multisampled : RefusedRegion::Why::None;
                const uint64_t vertices = depth.vertices ? depth.vertices : depth.draws;
                if (why == RefusedRegion::Why::None || (out.why != RefusedRegion::Why::None && vertices <= out.vertices)) continue;
                out = {why, w, h, samples, vertices};
            }
        }
        return out;
    }

    // Scene colour (pre-HUD): render targets written by 3D draws before an
    // observed HUD boundary rank first; the target that receives the HUD is
    // the composite (it holds scene + HUD) and is ranked below them.
    // Scene colour: the render target drawn together with the selected depth
    // buffer is the 3D scene (generic rule; in Anno it separates the HDR scene
    // target from earlier passes and from the UI target). Pre-HUD and HUD
    // composite hints refine it.
    // `depth_for` (nonzero): rank against that depth (the published scene depth) instead of
    // this snapshot's top depth.
    std::vector<ColorCandidate> RankSceneColor(size_t n, uint64_t depth_for = 0) const {
        const Frame& f = Scored();
        std::vector<ColorCandidate> out;
        uint64_t top_depth = depth_for;
        if (!top_depth) {
            const auto d = RankDepth(1);
            if (!d.empty() && d[0].score > 0) top_depth = d[0].resource;
        }
        for (const auto& kv : f.color) {
            ColorCandidate c{};
            const auto& t = kv.second;
            c.resource = kv.first;
            Describe(kv.first, c.width, c.height, c.format);
            c.draws = t.draws;
            c.vertices = t.vertices;
            c.hud_draws = t.hud_draws;
            c.last = t.last;
            c.aspect_match = AspectMatch(c.width, c.height);
            c.written_before_hud = t.before_hud;
            c.receives_hud = t.hud_draws != 0;
            uint64_t most = 0;
            for (const auto& w : t.with_depth) if (w.second > most) { most = w.second; c.paired_depth = w.first; }
            const auto paired = top_depth ? t.with_depth.find(top_depth) : t.with_depth.end();
            c.paired_draws = paired != t.with_depth.end() ? paired->second : 0;
            double s = static_cast<double>(c.vertices) + 1.0;
            if (c.paired_draws) {
                s *= 1e6; // decisive: any target drawn with the selected depth outranks every target that never was
                c.reasons.emplace_back("Drawn together with the selected depth buffer");
            } else if (top_depth) {
                c.reasons.emplace_back("Never drawn with the selected depth buffer");
            }
            if (swap_w_ && !c.aspect_match) {
                s *= 0.05;
                c.reasons.emplace_back("Aspect ratio differs from swapchain");
            }
            if (c.written_before_hud) {
                s *= 4.0;
                c.reasons.emplace_back("Last 3D write precedes an observed HUD boundary");
            }
            if (c.receives_hud) {
                s *= 0.25;
                c.reasons.emplace_back("Receives HUD draws (composite, not pre-HUD scene)");
            }
            if (!c.written_before_hud && !c.receives_hud) c.reasons.emplace_back("No HUD boundary observed for this target");
            c.score = s;
            out.push_back(std::move(c));
        }
        std::stable_sort(out.begin(), out.end(), [](const ColorCandidate& a, const ColorCandidate& b) { return a.score > b.score; });
        if (out.size() > n) out.resize(n);
        return out;
    }

    // Per-frame camera block: most draws while bound (object constants change
    // per draw). Requires at least 8 draws.
    std::vector<CameraBlock> RankCameraBlocks(size_t n) const {
        const Frame& f = Scored();
        std::vector<CameraBlock> out;
        for (const auto& kv : f.cbv) {
            if (kv.second.draws < 8) continue;
            CameraBlock c{kv.first.first, kv.first.second, kv.second.draws, kv.second.recordings,
                          f.draws ? static_cast<double>(kv.second.draws) / static_cast<double>(f.draws) : 0.0};
            out.push_back(c);
        }
        std::stable_sort(out.begin(), out.end(), [](const CameraBlock& a, const CameraBlock& b) { return a.draws > b.draws; });
        if (out.size() > n) out.resize(n);
        return out;
    }
    // Rank (1-based) of a binding among the top camera blocks, 0 if not ranked.
    size_t CameraRank(uint64_t resource, uint64_t offset, size_t top = 8) const {
        if (!top) return 0;
        const auto& blocks = Scored().cbv;
        const auto key = std::make_pair(resource,offset);
        const auto found = blocks.find(key);
        if (found == blocks.end() || found->second.draws < 8) return 0;
        // Most snapshot queries are object constants. Avoid allocating and
        // sorting every block just to discover one binding is unranked.
        // Equal draws retain the map key order, like the existing stable_sort.
        size_t rank = 1;
        for (const auto& block : blocks) {
            if (block.second.draws > found->second.draws ||
                (block.second.draws == found->second.draws && block.first < key))
                if (++rank > top) return 0;
        }
        return rank;
    }

    // Render-small (P4-4): the game's whole scene is drawn at `min_scale` of the swapchain or more
    // (Performance = 0.5, exactly half), so a buffer that small is not a half-res side buffer there.
    // generic_depth's 1.85 limit stays for every other game.
    void AllowRenderScale(double min_scale) {
        if (min_scale > 0.0 && min_scale < 1.0) max_ratio_ = std::max(kGenericMaxRatio, 1.0 / min_scale + 0.01);
    }
    // This ranking is a camera-acquisition consumer only. Scene/depth scoring
    // does not need per-draw constant-buffer tallies when camera search is off.
    void SetCameraDiscovery(bool enabled) {
        if(camera_enabled_==enabled)return;
        camera_enabled_=enabled;
        frame_.cbv.clear();last_.cbv.clear();
        for(auto& pair:recordings_){
            pair.second.cbv_draws.clear();
            for(auto& bindings:pair.second.root_cbv)bindings.clear();
        }
    }
    // Scene-pick evidence (scene_pick.hpp): the top eligible depth of every completed frame.
    const DepthWindow& RecentTopDepths() const { return recent_top_; }
    uint64_t Resizes() const { return resizes_; } // successful changes of the screen's buffers seen
    bool Known(uint64_t id) const { return resources_.count(id) != 0; }
    // Observed retirement (a missed creation event never counts as retired).
    bool Retired(uint64_t id) const { return std::find(retired_.begin(), retired_.end(), id) != retired_.end(); }
    // The scored snapshot used this depth (drew with it), for colour ranking against it.
    bool ScoredUses(uint64_t id) const { const Frame& f = Scored(); const auto it = f.depth.find(id); return it != f.depth.end() && it->second.draws; }
    uint64_t ScoredDraws() const { return Scored().draws; }
    size_t ScoredDepthCount() const { return Scored().depth.size(); }
    uint64_t FramesWithoutDepth() const { return frames_without_depth_; }
    uint32_t SwapchainWidth() const { return swap_w_; }
    uint32_t SwapchainHeight() const { return swap_h_; }
    const Metrics& Stats() const { return metrics_; }

private:
    struct Pipe { uint32_t depth_enable{NA_UNKNOWN_U32}, depth_write{NA_UNKNOWN_U32}, blend{NA_UNKNOWN_U32}; bool compute{}; };
    struct Span {
        uint64_t first{}, last{}, draws{}, indirect{}, vertices{}, clears{}, mid_clears{}, segment{}, best_segment{}, hud_draws{};
        uint64_t segment_vertices{}, best_segment_vertices{};
        uint64_t compact_draws{}, broad_draws{};
        bool depth{}, color{}, depth_known{true}, drew_color{};
        std::map<uint64_t, uint64_t> with_depth; // colour targets: depth resource -> draws drawn with it bound (bounded)
    };
    struct Recording {
        uint64_t generation{}, pipeline{}, last_op{};
        float viewport_w{}, viewport_h{};
        uint64_t scene_end{}, hud_begin{};
        std::vector<na_view_ref> targets;
        std::map<uint64_t, std::pair<uint64_t, uint64_t>> root_cbv[2]; // [graphics/compute]: param -> {resource, offset}
        std::map<uint64_t, Span> spans;
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> cbv_draws;
        uint64_t draws{};
        uint64_t used{}; // when it was last reset or submitted (recording_seq_): the oldest goes first over the cap
    };
    struct DepthStat {
        uint64_t draws{}, indirect{}, vertices{}, clears{}, mid_clears{}, segment{}, best_segment{};
        bool depth_known{true}, drew_color{};
        uint64_t compact_draws{}, broad_draws{};
        ExecutionIdentity last;
    };
    struct ColorStat {
        uint64_t draws{}, vertices{}, hud_draws{};
        bool before_hud{};
        std::map<uint64_t, uint64_t> with_depth;
        ExecutionIdentity last;
    };
    struct CbvStat { uint64_t draws{}, recordings{}; };
    struct Frame {
        std::map<uint64_t, DepthStat> depth;
        std::map<uint64_t, ColorStat> color;
        std::map<std::pair<uint64_t, uint64_t>, CbvStat> cbv;
        uint64_t draws{};
    };

    static constexpr size_t kMaxResources = 32768, kMaxPipelines = 65536, kMaxRecordings = 4096, kMaxSpans = 512, kMaxCbvs = 4096;
    template <class T> static T Load(const unsigned char* p) { T e{}; std::memcpy(&e, p, sizeof(e)); return e; }

    uint64_t session_{}, epoch_{};
    uint32_t swap_w_{}, swap_h_{};
    bool take_multisampled_ = false;
    static constexpr double kGenericMaxRatio = 1.85;
    double max_ratio_ = kGenericMaxRatio; // swapchain / buffer size; see AllowRenderScale
    bool camera_enabled_=true;
    std::map<uint64_t, na_ev_resource_created> resources_;
    std::map<uint64_t, Pipe> pipelines_;
    std::map<uint64_t, Recording> recordings_; // by list: the recording in progress or last closed
    uint64_t recording_seq_{};                 // counts resets and submissions, for Recording::used
    Frame frame_, last_;
    bool have_last_{};
    DepthWindow recent_top_;
    uint64_t resizes_{};
    std::vector<uint64_t> retired_; // last 256 retired resources
    uint64_t frames_without_depth_{};
    uint64_t frame_index_{};
    std::map<uint64_t, uint64_t> first_used_; // depth-stencil -> frame index first used (generic_depth)
    Metrics metrics_;

    const Frame& Scored() const { return have_last_ ? last_ : frame_; }
    void Describe(uint64_t id, uint32_t& w, uint32_t& h, uint32_t& f) const {
        const auto it = resources_.find(id);
        if (it == resources_.end()) return;
        w = it->second.width > UINT32_MAX ? 0 : static_cast<uint32_t>(it->second.width);
        h = it->second.height;
        f = it->second.format;
    }
    bool AspectMatch(uint32_t w, uint32_t h) const { return SimilarAspect(w, h); }
    // A picture no larger than the screen and at least half of it each way: bars on one side pair,
    // bars all round, or a smaller picture the game stretches (native11 FrameModel::PlacedOrStretched).
    bool PlacedOrStretched(uint32_t w, uint32_t h) const {
        return w && h && w <= swap_w_ && h <= swap_h_ && !(w == swap_w_ && h == swap_h_) &&
               uint64_t(w) * 2 >= swap_w_ && uint64_t(h) * 2 >= swap_h_;
    }
    // generic_depth check_aspect_ratio, similar_aspect_ratio mode.
    bool SimilarAspect(uint32_t w, uint32_t h) const {
        if (!swap_w_ || !swap_h_ || !w || !h) return false;
        const double delta = static_cast<double>(swap_w_) / swap_h_ - static_cast<double>(w) / h;
        const double w_ratio = static_cast<double>(swap_w_) / w, h_ratio = static_cast<double>(swap_h_) / h;
        return std::abs(delta) <= 0.1 && w_ratio <= max_ratio_ && w_ratio >= 0.5 && h_ratio <= max_ratio_ && h_ratio >= 0.5;
    }
    // Over the cap, the recording reset or submitted longest ago goes, never `keep` (the recording the caller is
    // holding a reference to). The lowest list ids went first before: the game's own lists, made at its start, were
    // pushed out by lists it made later and let go, and the scene was lost for good (seen past ~4,300 frames).
    void Trim(uint64_t keep) {
        while (recordings_.size() > kMaxRecordings) {
            auto oldest = recordings_.end();
            for (auto it = recordings_.begin(); it != recordings_.end(); ++it)
                if (it->first != keep && (oldest == recordings_.end() || it->second.used < oldest->second.used)) oldest = it;
            if (oldest == recordings_.end()) break;
            recordings_.erase(oldest);
        }
    }
    static bool PayloadHolds(const na_ev_list_op& e, uint64_t at, uint64_t bytes) {
        return at + bytes <= e.payload_bytes && uint64_t{e.payload_offset} + at + bytes <= e.hdr.size_bytes;
    }
    template <class Map> static void PurgeCbv(Map& m, uint64_t resource) {
        for (auto it = m.lower_bound({resource, 0}); it != m.end() && it->first.first == resource;) it = m.erase(it);
    }
    Span* SpanFor(Recording& r, uint64_t resource) {
        if (!resource || resource == NA_UNKNOWN_U64) return nullptr;
        if (r.spans.size() >= kMaxSpans && !r.spans.count(resource)) return nullptr;
        return &r.spans[resource];
    }

    void Op(const na_ev_list_op& e, const unsigned char* p) {
        if (!e.list || e.list == NA_UNKNOWN_U64) return;
        Recording& r = recordings_[e.list];
        if (r.generation != e.recording_generation) {
            r = Recording{};
            r.generation = e.recording_generation;
            r.used = ++recording_seq_;
            Trim(e.list);
        }
        r.last_op = e.op_index;
        switch (e.op) {
        case NA_OP_SET_PIPELINE: r.pipeline = e.a[0]; break;
        case NA_OP_EXECUTE_BUNDLE:
            r.viewport_w = r.viewport_h = 0.f;
            break;
        case NA_OP_RS_VIEWPORT: {
            r.viewport_w = r.viewport_h = 0.f;
            if (e.a[0] == 1 && !(e.hdr.flags & (NA_EVF_TRUNCATED | NA_EVF_METHOD_UNOBSERVED))) {
                float extent[2]{};
                std::memcpy(extent, &e.a[2], sizeof extent);
                r.viewport_w = extent[0];
                r.viewport_h = extent[1];
            }
            break;
        }
        case NA_OP_SET_ROOT_SIGNATURE: {
            r.root_cbv[e.a[1] ? 1 : 0].clear(); // a new signature unbinds all
            break;
        }
        case NA_OP_SET_ROOT_VIEW:
            if (camera_enabled_ && e.a[3] == NA_DESC_CBV && e.a[2] < 64) r.root_cbv[e.a[4] ? 1 : 0][e.a[2]] = {e.a[0], e.a[1]};
            break;
        case NA_OP_OM_SET_RENDER_TARGETS: {
            r.targets.clear();
            const uint64_t count = std::min<uint64_t>(e.a[0] + e.a[1], 9);
            // A truncated op may advertise more targets than it carries, and the
            // stride can exceed the packed size: bound every element by what is
            // actually present (payload_bytes and the event size).
            for (uint64_t k = 0; k < count && e.payload_stride >= sizeof(na_view_ref); ++k) {
                const uint64_t at = k * e.payload_stride;
                if (!PayloadHolds(e, at, sizeof(na_view_ref))) break;
                r.targets.push_back(Load<na_view_ref>(p + e.payload_offset + at));
            }
            break;
        }
        case NA_OP_CLEAR_DSV: {
            if (!PayloadHolds(e, 0, sizeof(na_view_ref))) break;
            const auto v = Load<na_view_ref>(p + e.payload_offset);
            if (!(e.a[0] & 1)) break; // stencil-only clear
            if (Span* s = SpanFor(r, v.resource)) {
                s->depth = true;
                if (!s->segment) break; // generic_depth: a clear with no prior draw work is ignored
                ++s->clears;
                ++s->mid_clears;
                if (s->segment_vertices >= s->best_segment_vertices) { // generic_depth: best by vertices
                    s->best_segment_vertices = s->segment_vertices;
                    s->best_segment = s->segment;
                }
                s->segment = s->segment_vertices = 0;
            }
            break;
        }
        case NA_OP_DRAW:
        case NA_OP_DRAW_INDEXED:
        case NA_OP_EXECUTE_INDIRECT: {
            // A scene the graphics card draws by its own list (ExecuteIndirect) is a scene like any other: its colour
            // target, its pairing with the depth and its camera block count too. How many vertices it draws is
            // unknown, so it is one draw of none, counted beside the direct ones (generic_depth's rule).
            const bool indirect = e.op == NA_OP_EXECUTE_INDIRECT;
            const uint64_t verts = indirect ? 0 : e.a[0] * (e.a[1] ? e.a[1] : 1);
            const uint64_t draws = !indirect && e.a[2] ? e.a[2] : 1; // draws recorded alike arrive as one (na_observe_skip_ops)
            const auto ps = pipelines_.find(r.pipeline);
            const bool known = ps != pipelines_.end();
            if (indirect && known && ps->second.compute) break; // compute work: the targets still bound are not drawn to
            r.draws += draws;
            if (!known) metrics_.unknown_pipelines += draws;
            bool has_color = false;
            uint64_t bound_depth = 0; // the depth-stencil bound for this draw (written or only tested)
            for (const auto& v : r.targets) {
                if (!v.resource || v.resource == NA_UNKNOWN_U64) continue;
                if (v.descriptor_kind == NA_DESC_DSV) bound_depth = v.resource;
                if (v.descriptor_kind == NA_DESC_RTV) has_color = true;
            }
            const bool depth_tested = bound_depth && (!known || ps->second.depth_enable != 0);
            // Special K / Luma: alpha-blended, depth-disabled, no depth target.
            const bool hud = known && !depth_tested && ps->second.depth_enable == 0 && ps->second.blend != 0 &&
                             ps->second.blend != NA_UNKNOWN_U32;
            if (hud) {
                if (r.scene_end && !r.hud_begin) {
                    r.hud_begin = e.op_index;
                    ++metrics_.hud_boundaries;
                }
            } else {
                r.scene_end = e.op_index;
            }
            for (const auto& v : r.targets) {
                Span* s = SpanFor(r, v.resource);
                if (!s) continue;
                if (!s->first) s->first = e.op_index;
                if (v.descriptor_kind == NA_DESC_DSV) {
                    if (known && (ps->second.depth_enable == 0 || ps->second.depth_write == 0)) continue; // tested but not written
                    s->depth = true;
                    s->drew_color |= has_color && !hud;
                    s->depth_known = s->depth_known && known;
                    if (known && r.viewport_w >= 1.f && r.viewport_h >= 1.f) {
                        const auto info = resources_.find(v.resource);
                        if (info != resources_.end() && info->second.width <= UINT32_MAX) {
                            using na::presentation::RasterExtent;
                            const auto extent = na::presentation::CompareRasterExtent(r.viewport_w, r.viewport_h,
                                static_cast<uint32_t>(info->second.width), info->second.height);
                            if (extent == RasterExtent::Compact) s->compact_draws += draws;
                            if (has_color && extent == RasterExtent::Broad) s->broad_draws += draws;
                        }
                    }
                    s->draws += draws;
                    if (indirect) ++s->indirect;
                    s->segment += draws;
                    s->vertices += verts;
                    s->segment_vertices += verts;
                    s->last = e.op_index;
                } else if (v.descriptor_kind == NA_DESC_RTV) {
                    s->color = true;
                    if (!hud && bound_depth && (s->with_depth.size() < 8 || s->with_depth.count(bound_depth))) s->with_depth[bound_depth] += draws;
                    if (hud) {
                        s->hud_draws += draws;
                    } else {
                        s->draws += draws;
                        s->vertices += verts;
                        s->last = e.op_index;
                    }
                }
            }
            for (const auto& bound : r.root_cbv[0]) {
                const auto& key = bound.second;
                if (!key.first || key.first == NA_UNKNOWN_U64 || key.second == NA_UNKNOWN_U64) continue;
                if (r.cbv_draws.size() < kMaxCbvs || r.cbv_draws.count(key)) r.cbv_draws[key] += draws;
            }
            break;
        }
        default: break;
        }
    }

    void Execute(const na_ev_queue_execute& e, const unsigned char* p) {
        ++metrics_.executions;
        for (uint32_t i = 0; i < e.list_count; ++i) {
            const auto ref = Load<na_list_ref>(p + e.refs_offset + static_cast<size_t>(i) * e.ref_stride);
            const auto it = recordings_.find(ref.list);
            if (it == recordings_.end() || it->second.generation != ref.recording_generation) {
                ++metrics_.unmatched_lists;
                continue;
            }
            it->second.used = ++recording_seq_; // a recording submitted again (recorded once, run every frame) stays
            const Recording& r = it->second;
            frame_.draws += r.draws;
            metrics_.draws += r.draws;
            for (const auto& kv : r.spans) {
                const Span& s = kv.second;
                ExecutionIdentity id{e.queue, e.queue_ticket, ref.list, ref.recording_generation, s.first, s.last, r.scene_end, r.hud_begin};
                if (s.depth) {
                    DepthStat& d = frame_.depth[kv.first];
                    d.draws += s.draws;
                    d.indirect += s.indirect;
                    d.vertices += s.vertices;
                    d.compact_draws += s.compact_draws;
                    d.broad_draws += s.broad_draws;
                    d.clears += s.clears;
                    d.mid_clears += s.mid_clears;
                    d.best_segment = std::max({d.best_segment, s.best_segment, s.segment});
                    d.depth_known = d.depth_known && s.depth_known;
                    d.drew_color |= s.drew_color;
                    if (s.draws) d.last = id;
                }
                if (s.color) {
                    ColorStat& c = frame_.color[kv.first];
                    c.draws += s.draws;
                    c.vertices += s.vertices;
                    c.hud_draws += s.hud_draws;
                    for (const auto& w : s.with_depth)
                        if (c.with_depth.size() < 16 || c.with_depth.count(w.first)) c.with_depth[w.first] += w.second;
                    if (r.hud_begin && s.last && s.last <= r.scene_end && s.last < r.hud_begin) c.before_hud = true;
                    if (s.draws) c.last = id;
                }
            }
            for (const auto& kv : r.cbv_draws) {
                if (frame_.cbv.size() >= kMaxCbvs && !frame_.cbv.count(kv.first)) continue;
                CbvStat& c = frame_.cbv[kv.first];
                c.draws += kv.second;
                ++c.recordings;
            }
        }
    }

    void EndFrame() {
        ++metrics_.frames;
        // generic_depth: a "frame" with a single depth-stencil and <= 8 draws
        // (loading screens, overlays) does not replace the last real frame.
        // One indirect draw can be a whole scene, so a frame with any is a real one.
        const bool trivial = frame_.depth.size() == 1 && frame_.depth.begin()->second.draws <= 8 && !frame_.depth.begin()->second.indirect;
        if ((frame_.draws || !frame_.depth.empty()) && !trivial) {
            ++frame_index_;
            for (const auto& kv : frame_.depth)
                if (!first_used_.count(kv.first) && first_used_.size() < kMaxResources) first_used_[kv.first] = frame_index_;
            last_ = std::move(frame_);
            have_last_ = true;
            const auto d = RankDepth(1);
            const uint64_t top = !d.empty() && d[0].score > 0 ? d[0].resource : 0;
            recent_top_.Push(top);
            if (!top) ++frames_without_depth_;
        }
        frame_ = Frame{};
    }
};

} // namespace na::discovery
