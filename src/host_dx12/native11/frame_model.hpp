// DX11 frame model: finds, from what a DX11 game does each frame, the scene
// depth, the scene colour drawn with it, the camera's constant buffer, and the
// point to run DLSS (just before the game first READS the finished scene
// colour, which is the tonemap or post pass, so before the HUD and before the
// HDR/SDR conversion).
//
// Game-agnostic. It sees only resource ids and counts, never a game's name, and
// uses the same rules as the DX12 host's discovery (universal_heuristics.hpp):
//  - depth: ReShade's generic_depth ranking (most vertices drawn with it), with
//    its aspect filter against the swap chain (|aspect delta| <= 0.1 and
//    0.5 <= screen/buffer <= 1.85 per axis), skipping depth buffers with no
//    draws or <= 3 vertices, and "frames" with a single depth and <= 8 draws
//    (loading screens, menus);
//  - colour: the render target drawn most with that depth bound, same size;
//    VARIANT: scene/after-layers
//    A layered (deferred) renderer draws most of the
//    scene into material layers (several targets at once), reads them to light
//    the scene, and only then draws the rest of the scene (sky, glass, smoke)
//    into the picture with the same depth. There the most-drawn target is a
//    layer, not the picture. Seen by shape, never by name: the most-drawn target
//    is not floating point and is written together with other targets; it is
//    read after being drawn; after that read a floating-point target of the
//    same size is drawn with the same depth, and is read in turn. The picture
//    is then that later target, and the scene is the draws into it plus the
//    depth-tested draws into the layers, so the camera, the jitter and the DLSS
//    point are taken over the whole scene. Anything else keeps the rule above;
//    VARIANT: scene/after-layers-second-depth
//    The same shape in a renderer that goes on with a second depth buffer of
//    the same size after the layers are read: the picture is the floating-point
//    target drawn with that second depth and read in turn; draws into it with
//    either depth are scene draws, and both depths take the jitter;
//  - camera blocks: VS/PS constant-buffer ranges actually bound by scene draws;
//    stable buffers are ranked first, but frequently updated ranges remain
//    candidates. The provider validates their draw-time snapshots;
//  - DLSS point: learned per frame as "the n-th read of the scene colour",
//    the first read after its last scene draw. The next frame fires right
//    before that read. A scene draw after we fired is a contradiction (the
//    point was too early) and is counted; the point is re-learned every frame.
//
// Deferred contexts (multithreaded engines such as Dunia): each command list's
// events are recorded when it is built and replayed into the model when the
// immediate context executes it. The model can fire before an immediate read,
// or before a command list whose first scene-colour read is the target and
// which draws no scene before that read. If the read sits inside a list after
// scene draws in that same list, there is no place to insert: counted as
// `unplaceable` (with a reason), never forced.
//
// Scene-in-back-buffer games (older DX9 titles; some DX11 ones) draw the scene
// straight into the back buffer and the HUD on top, so the scene colour is
// never read. For them the model learns a second point: the first draw into
// the scene colour that is NOT a scene draw (depth test off or another depth),
// after the last scene draw: "the n-th such draw". The next frame fires right
// before it (ShouldFireBeforeDraw). It is used only when no read point exists.
// With neither, a host may fire at Present (the HUD is then inside the picture).
//
// VARIANT: point/before-hud-on-screen
// The rule above is on by itself when the
// picture is the target the host named as the one shown on screen
// (SetScreenTarget): a picture drawn straight onto the screen is never read, so
// without it such a game has no place for DLSS at all. A picture that is any
// other target keeps the read point alone, as before.
//
// VARIANT: point/before-untested-hud
// Some of those games leave the scene depth
// bound while they draw the HUD with the depth test off, so every draw of the
// frame looks like a scene draw and the rule above finds nothing. Then, and
// only then, the picture ends at its last depth-tested draw, and the point is
// "the n-th draw into the picture that does not test depth", learned the same
// way. Order of choice each frame: read point, then the rule above, then this.
//
// Selection changes need 3 frames in a row (hysteresis), so one odd frame (a
// loading screen, a menu) does not flip the choice.
//
// Vulkan (src/host_vk) uses the same model. Its command buffers are recorded
// before they are submitted, so it cannot fire at the read itself: each read
// carries a `tag` (where the read sits inside its command buffer), the model
// learns the tag of the first read after the last scene draw, and the Vulkan
// layer records DLSS at the read with that tag in the next frame. A tag seen
// more than once in a frame is not learned (it would not name one place).
//
// Portable C++17 (Linux-tested); the DX11 hooks and the Vulkan layer fill it.
// (2026-11-09: moved from the separate DX11 host of PR #90 into the native DX11 input
// provider of the one program, src/host_dx12/native11; see input_provider.hpp.)
#pragma once

#include "core/presentation_extent.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace na::native11 {

using Id = uint64_t; // a resource identity (the game's ID3D11Resource pointer); 0 = none

constexpr int kCbSlots = 14; // D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT (per stage)
// Constant-buffer bindings kept per draw: vertex-shader slots 0..13, then pixel-shader slots at
// kPsCbBase + 0..13. Engines that rebuild positions from depth keep the camera in pixel constants
// (WWII's scene pose sits there; the DX12 bridge found it on the pixel stage of the scene list).
constexpr int kPsCbBase = kCbSlots;
constexpr int kCbBindSlots = 2 * kCbSlots;

struct ResourceInfo {
    uint32_t width = 0, height = 0, format = 0, samples = 1;
    bool depth = false; // bound as a depth-stencil
    bool float_colour = false; // the host saw it bound as a floating-point colour target (three or more channels)
};

enum class Kind : uint8_t {
    Draw,       // a draw with the context's current targets
    ClearDepth, // ClearDepthStencilView(resource)
    Read,       // the resource is bound for reading (SRV) or is a copy/resolve source
    ColorWrite, // colour clear/copy/resolve recorded for adaptive placement
    CbUpdate,   // a constant buffer's contents changed (Map/Unmap, UpdateSubresource)
};

struct Event {
    Kind kind = Kind::Draw;
    Id resource = 0;              // ClearDepth / Read / CbUpdate
    Id rt0 = 0, depth = 0;        // Draw: render target slot 0 and depth-stencil
    uint8_t rt_count = 0;         // Draw: render targets bound together (0 = the host does not say)
    bool depth_test = false;      // Draw: depth test enabled in the bound state
    uint64_t vertices = 0;        // Draw: vertices (indices) x instances; 0 for indirect
    bool indirect = false;
    Id cb[kCbBindSlots] = {};     // Draw: constant buffers (VS 0..13, PS kPsCbBase + 0..13)
    uint16_t cb_first[kCbBindSlots] = {}, cb_count[kCbBindSlots] = {}; // in 16-byte constants
    float viewport_w = 0.f, viewport_h = 0.f; // original single viewport, or unknown
    uint64_t viewport_sample = 0; // Draw: actual native viewport offset encoded as two floats
    float viewport_border = 0.f; // Draw: actual viewport border expansion in pixels, travels with deferred recording
    bool viewport_shader_depth = false; // Draw: shares the raster of a proved shader-readable depth layer
    bool viewport_still_mesh = false;   // Draw: an untested mesh moved at the Referee's ask (counted, not classified)
    bool viewport_overlay = false;      // Draw: an untested mesh into the scene colour moved as a scene overlay (jitter/scene-overlays)
    uint8_t still_class = 0;            // Draw: why an untested scene mesh kept the game's grid (StillClass in provider.cpp)
    bool viewport_rule_still = false;   // Draw: a depth-tested screen pass the screen-pass rule left on the game's grid (no sample vote)
    uint64_t tag = 0;             // Read: the host's key for where the read sits (Vulkan); 0 = none
    // Depth direction evidence (depth_direction.hpp). Last on purpose: hosts that do not say leave them 0.
    uint8_t depth_func = 0;       // Draw: the depth comparison (D3D11 numbering, 1..8) when this draw tests AND WRITES the depth; 0 otherwise
    uint64_t placement_writer = 0; // pixel shader incarnation of this DX11 write
    float clear_depth = 0;        // ClearDepth: the value the depth was cleared to
};

struct Selection {
    Id depth = 0, color = 0, camera_cb = 0;
    int camera_slot = -1;
    ResourceInfo depth_info, color_info;
    bool screen_region = false; // requires the screen challenge before this pair can deliver
    bool valid() const { return depth && color; }
};

// Per-list summary used to decide whether we can fire before ExecuteCommandList.
struct ListSummary {
    uint32_t color_reads = 0;            // reads of the selected colour in this list
    uint32_t scene_draws_before_first_read = 0;
    uint32_t color_writes_before_first_read = 0; // any draw into the selected colour (scene or not)
    uint32_t scene_draws = 0;
};

class FrameModel {
public:
    struct Stats {
        uint64_t frames = 0, selected_frames = 0, fired = 0, missed = 0, unplaceable = 0, contradictions = 0;
        uint64_t selection_changes = 0, loading_frames = 0;
        uint64_t pushed_pictures = 0;    // pictures delivered without screen proof (scene/pushed-without-screen-proof)
        uint64_t undeliverable_pictures = 0; // pictures the consumer refused as stored (scene/deliverable-picture-first)
        uint64_t undeliverable_passed = 0;   // choices where such a picture was passed over for another one
        uint32_t last_scene_draws = 0, last_draws = 0, learned_read = 0, last_reads = 0;
        uint32_t last_restarted_draws = 0; // scene draws after the point, behind a new clear of the scene depth: the next picture (or a layer)
        uint32_t camera_scene_draws = 0; // scene draws with the camera cb bound (last frame)
        uint64_t tag_not_unique = 0;     // frames whose point's tag named more than one read
        uint32_t learned_overlay = 0;    // the HUD-rule point (n-th non-scene draw into the scene colour); 0 = none
        uint32_t last_read_after_scene = 0, last_draw_after_scene = 0;
        uint32_t last_tested_draws = 0, last_untested_after_tested = 0, learned_flat = 0;
        uint64_t fired_overlay = 0, fired_flat = 0; // frames fired by each HUD rule
        bool on_screen = false;                      // the picture is the target shown on screen
        uint64_t layered_frames = 0;     // frames whose picture came after material layers (scene/after-layers)
        double camera_share = 0;
        const char* last_miss = "";
    };

    // WHY log: the biggest scene-like pair that was looked at and not chosen in the last frame with
    // no screen-shaped picture, and what stood in the way. Says nothing when a scene is chosen.
    enum class NoScene : uint8_t { None, Multisampled, AwaitingScreenProof };
    struct Refused {
        NoScene why = NoScene::None;
        uint32_t width = 0, height = 0, samples = 1;
        uint64_t vertices = 0;
        uint32_t screen_width = 0, screen_height = 0;
    };
    const Refused& RefusedScene() const { return refused_; }
    // VARIANT: referee/centred-samples: the game's samples are drawn at the pixel centre now, so a multisampled picture is
    // as good as a plain one.
    void TakeMultisampled(bool on) { take_multisampled_ = on; }

    void SetSwapChainSize(uint32_t w, uint32_t h)
    {
        if (w != swap_w_ || h != swap_h_) { region_retry_.clear(); pushed_.clear(); undeliverable_.clear(); }
        swap_w_ = w;
        swap_h_ = h;
    }
    // A reduced world and a full-size destination. Allow one source texel of rounding
    // on either axis (including NVIDIA's recommended levels on ultrawide displays).
    bool IsDisplayExtent(const ResourceInfo& r) const { return r.width == swap_w_ && r.height == swap_h_; }
    bool IsReducedPicture(const ResourceInfo& source) const
    {
        if (!source.width || !source.height || source.width >= swap_w_ || source.height >= swap_h_ ||
            uint64_t(source.width) * 100 >= uint64_t(swap_w_) * 98 ||
            uint64_t(source.width) * 2 < swap_w_ || uint64_t(source.height) * 2 < swap_h_)
            return false;
        const auto a = uint64_t(source.width) * swap_h_;
        const auto b = uint64_t(source.height) * swap_w_;
        return (a > b ? a - b : b - a) <= (std::max)(swap_w_, swap_h_);
    }
    // VARIANT: scene/pushed-without-screen-proof
    // A picture that is not the screen's shape could not be matched to the screen pixel for pixel
    // (the game stretches it, or draws it through passes the challenge cannot follow). It is still
    // the most-drawn scene with its own depth, so DLAA is delivered on it at the ordinary point,
    // at the picture's own size. The pair is remembered, so it is chosen directly from then on.
    bool PushScreenRegion()
    {
        if (!sel_.screen_region) return false;
        pushed_.insert({sel_.depth, sel_.color});
        if (wide_ && layer_) pushed_.insert({sel_.depth, layer_});
        sel_.screen_region = false;
        ++stats_.pushed_pictures;
        return true;
    }
    // VARIANT: scene/deliverable-picture-first
    // The consumer could not take the chosen picture as it is stored (a colour format it has no path for). The
    // pair is remembered for as long as it is the same two pictures and the swap chain keeps its size, and the choice goes to another picture
    // drawn with the same depth when there is one. A game whose only picture is such a one is chosen as before,
    // so the consumer's own message still says why. Without this the choice went by draw count alone: on a near
    // tie it moved to the refused picture and DLAA stopped for thousands of frames (beta report 2026-12-23).
    void DeferUndeliverable(Id depth, Id color)
    {
        if (!depth || !color || undeliverable_.count({depth, color})) return;
        if (undeliverable_.size() >= 32) undeliverable_.erase(undeliverable_.begin());
        undeliverable_.insert({depth, color});
        ++stats_.undeliverable_pictures;
    }
    // An id is an address: another picture made there later has nothing to do with the one refused.
    void ForgetUndeliverable(Id id)
    {
        for (auto it = undeliverable_.begin(); it != undeliverable_.end();)
            it = it->first == id || it->second == id ? undeliverable_.erase(it) : std::next(it);
    }
    void DeferScreenRegion()
    {
        if (!sel_.screen_region) return;
        const auto defer = [&](Id target) {
            if (!target) return;
            if (region_retry_.size() >= 16) region_retry_.erase(region_retry_.begin());
            region_retry_[{sel_.depth, target}] = stats_.frames + 512;
        };
        defer(sel_.color);
        if (wide_) defer(layer_);
        sel_ = {};
        learned_read_ = learned_overlay_ = learned_flat_ = 0;
        learned_tag_ = 0;
        wide_ = false;
        layer_ = second_depth_ = 0;
        more_layers_.clear();
        ++stats_.selection_changes;
    }
    // Opt in to the HUD rule (a host that calls ShouldFireBeforeDraw). Off by default.
    void EnableOverlayRule(bool on) { overlay_rule_ = on; }
    // The target shown on screen (the swap chain's back buffer), 0 = unknown. When the picture is
    // this target the HUD rule is on by itself (VARIANT: point/before-hud-on-screen).
    void SetScreenTarget(Id id) { screen_ = id; }
    bool OnScreen() const { return sel_.valid() && screen_ && sel_.color == screen_; }
    void SetInfo(Id id, const ResourceInfo& info)
    {
        auto& known = info_[id];
        if (!undeliverable_.empty() && (known.format != info.format || known.width != info.width || known.height != info.height)) ForgetUndeliverable(id);
        known = info;
    }
    void Forget(Id id)
    {
        info_.erase(id);
        ForgetUndeliverable(id);
        if (sel_.depth == id || layer_ == id) { wide_ = false; layer_ = 0; second_depth_ = 0; more_layers_.clear(); }
        if (second_depth_ == id) second_depth_ = 0;
        if (sel_.depth == id || sel_.color == id) { sel_ = Selection{}; learned_read_ = 0; learned_tag_ = 0; learned_overlay_ = 0; learned_flat_ = 0; }
        if (sel_.camera_cb == id) { sel_.camera_cb = 0; sel_.camera_slot = -1; }
    }
    const Selection& Current() const { return sel_; }
    const Stats& GetStats() const { return stats_; }
    uint32_t SceneDrawsThisFrame() const { return scene_draws_; }
    uint64_t DrawsThisFrame() const { return draws_; }
    // Reads of the scene colour so far this frame, and which of them (1-based) is at this moment
    // the first read after the last scene draw (0 = none): the host can tell which read is the point.
    uint32_t ColorReadsThisFrame() const { return color_reads_; }
    uint32_t PointReadThisFrame() const { return first_read_after_scene_pending_; }
    uint64_t FrameEventCount() const { return events_; }
    // The scene was seen to be drawn through material layers (kept until the scene depth changes).
    bool Layered() const { return wide_; }
    // The layers' first render target (the most-drawn one); 0 when the scene has no layers.
    Id Layer() const { return wide_ ? layer_ : 0; }
    // The second depth buffer the picture is drawn with after the layers; 0 = none.
    Id SecondDepth() const { return wide_ ? second_depth_ : 0; }
    // Targets whose reads the model needs besides the scene colour (same size, drawn with the scene depth).
    const std::vector<Id>& Watch() const { return watch_; }
    // WHY log: last frame's colour candidates for the scene depth, and why the picture was chosen.
    struct ColourNote {
        Id id = 0;
        uint32_t format = 0;
        // Event order within the frame (0 = never): its draws with the scene depth, the first read
        // that followed a draw into it, the first read after its last draw, and its last read.
        uint64_t draws = 0, multi_target_draws = 0, first_draw = 0, last_draw = 0, first_read = 0, read_after = 0, last_read = 0;
        bool float_colour = false, same_size = false;
    };
    enum class PictureRule : uint8_t { MostDrawn, AfterLayers };
    struct ChoiceNote {
        PictureRule rule = PictureRule::MostDrawn;
        const char* why = "";
        Id most_drawn = 0, picture = 0;
        std::vector<ColourNote> candidates; // most draws first: eight, and always the layer and the picture
        Id second_depth = 0;                // the picture is drawn with this other depth of the same size (scene/after-layers-second-depth)
        std::vector<Id> more_layers;        // other sets of layers written with the scene depth
    };
    const ChoiceNote& LastChoice() const { return note_; }
    // Two equally-sized HDR surfaces whose contents are consumed in sequence.
    // Only the completed frame can train the rule. During recording use its
    // actual first writer, never a frame-parity prediction.
    struct LitOrder { Id early = 0, late = 0, first = 0, depth = 0; };
    LitOrder CompletedLitOrder() const { return completed_lit_; }
    Id FirstLitWriter(Id a, Id b) const
    {
        const auto x = color_.find({sel_.depth, a}), y = color_.find({sel_.depth, b});
        if (x == color_.end()) return y == color_.end() ? 0 : b;
        if (y == color_.end()) return a;
        return x->second.first_draw < y->second.first_draw ? a : b;
    }
    uint64_t LitWrite(Id early, Id late, bool require_current_depth = true) const
    {
        const auto x = target_.find(early), y = target_.find(late);
        const auto scene = color_.find({sel_.depth, late});
        const auto depth = depth_.find(sel_.depth);
        if (x == target_.end() || y == target_.end() || scene == color_.end() || depth == depth_.end() ||
            x->second.last_other_write > x->second.last_draw || y->second.last_other_write > y->second.last_draw ||
            (require_current_depth && depth->second.last_clear > scene->second.last_draw) ||
            !x->second.read_after || x->second.read_after >= y->second.last_draw ||
            y->second.last_draw != scene->second.last_draw) return 0;
        return y->second.last_draw;
    }
    bool FiredThisFrame() const { return fired_; }
    // The tag of the read learned as the DLSS point (Vulkan); 0 = none or not unique.
    uint64_t LearnedTag() const { return learned_tag_; }

    // ---- online decisions (before the event/list is forwarded to the game's context) ----
    // An immediate-context read of `resource` is about to happen.
    bool ShouldFireBeforeRead(Id resource) const
    {
        if (fired_ || !sel_.valid() || sel_.screen_region || resource != sel_.color || !learned_read_ || !scene_draws_) return false;
        return color_reads_ + 1 == learned_read_;
    }
    // The immediate context is about to execute a command list with this summary.
    bool ShouldFireBeforeList(const ListSummary& l)
    {
        if (fired_ || !sel_.valid() || sel_.screen_region || !learned_read_ || !l.color_reads) return false;
        if (color_reads_ >= learned_read_ || color_reads_ + l.color_reads < learned_read_) return false;
        if (color_reads_ + 1 != learned_read_ || l.scene_draws_before_first_read || l.color_writes_before_first_read) {
            // The target read is inside this list, after scene work or other writes to the scene
            // colour in the same list: inputs copied before the list would be stale (the rule).
            ++stats_.unplaceable;
            unplaceable_this_frame_ = true;
            stats_.last_miss = "The scene colour is read inside a command list that also draws the scene; no place to insert.";
            return false;
        }
        return scene_draws_ > 0;
    }
    // A draw (Event e) is about to happen: the HUD-rule point (scene drawn into the
    // back buffer, no read of it). Only when no read point was learned.
    bool ShouldFireBeforeDraw(const Event& e) const
    {
        if (fired_ || !sel_.valid() || sel_.screen_region || learned_read_ || !scene_draws_) return false;
        if (e.kind != Kind::Draw || e.rt0 != sel_.color) return false;
        if (learned_overlay_) return !IsSceneDraw(e) && overlay_draws_ + 1 == learned_overlay_;
        // VARIANT: point/before-untested-hud
        return learned_flat_ && tested_draws_ && IsSceneDraw(e) && !e.depth_test &&
               !e.viewport_shader_depth && flat_draws_ + 1 == learned_flat_;
    }
    // Which point the next frame will fire at: 1 = before a read, 2 = before the
    // first HUD draw (HUD rule), 3 = before the first HUD draw that keeps the scene
    // depth bound without testing it, 0 = none learned.
    int LearnedPointKind() const { return learned_read_ ? 1 : learned_overlay_ ? 2 : learned_flat_ ? 3 : 0; }
    void MarkFired()
    {
        fired_ = true;
        ++stats_.fired;
        fired_at_scene_draws_ = scene_draws_;
        fired_flat_ = !learned_read_ && !learned_overlay_ && learned_flat_;
        fired_at_tested_draws_ = tested_draws_;
        if (fired_flat_) ++stats_.fired_flat;
        else if (!learned_read_ && learned_overlay_) ++stats_.fired_overlay;
    }

    // Summary of a recorded list against the CURRENT selection (for ShouldFireBeforeList).
    ListSummary Summarize(const std::vector<Event>& events) const
    {
        ListSummary s;
        for (const Event& e : events) {
            if (e.kind == Kind::Read && sel_.color && e.resource == sel_.color) ++s.color_reads;
            if (e.kind == Kind::Draw && sel_.color && e.rt0 == sel_.color && !s.color_reads) ++s.color_writes_before_first_read;
            if (e.kind == Kind::Draw && IsSceneDraw(e)) {
                ++s.scene_draws;
                if (!s.color_reads) ++s.scene_draws_before_first_read;
            }
        }
        return s;
    }

    // WHY log: the order of the last whole frame, as runs of draws into one set of targets and the
    // reads between them. It is what a person needs to see where a new renderer finishes its picture.
    struct FlowStep {
        bool read = false;      // a read of `target` (only targets the host reports reads for)
        Id target = 0, depth = 0;
        uint32_t draws = 0, multi = 0, tested = 0;
        uint64_t vertices = 0;  // of all the run's draws: a few per draw is a full-screen pass, many is geometry
    };
    const std::vector<FlowStep>& LastFlow() const { return last_flow_; }
    uint32_t LastFlowDropped() const { return last_flow_dropped_; }
    bool InfoOf(Id id, ResourceInfo& out) const
    {
        const auto it = info_.find(id);
        if (it == info_.end()) return false;
        out = it->second;
        return true;
    }

    // ---- feeding (in GPU order: immediate events live, list events at execute) ----
    // Immediate CB writes need only the resource id. Deferred playback uses
    // the same ordinal/version update from the full event.
    uint32_t FeedCbUpdate(Id resource)
    {
        ++events_;
        return track_camera_ ? ++cb_version_[resource] : 0;
    }
    // Returns, for CbUpdate, the buffer's new version (the engine files its bytes under it).
    uint32_t Feed(const Event& e)
    {
        if (e.kind == Kind::CbUpdate) return FeedCbUpdate(e.resource);
        ++events_;
        switch (e.kind) {
        case Kind::Draw: Draw(e); break;
        case Kind::ClearDepth: {
            Cand& d = depth_[e.resource];
            ++d.clears;
            d.last_clear = events_;
            if (fired_ && sel_.valid() && e.resource == sel_.depth) depth_restarted_ = true;
            break;
        }
        case Kind::Read: {
            NoteFlow(true, e.resource, 0, false, false);
            // The first read of a target after its last draw (any target the host reports).
            TargetUse& u = target_[e.resource];
            u.last_read = events_;
            if (u.last_draw && !u.read_after) u.read_after = events_;
            if (u.last_draw && !u.first_read) u.first_read = events_;
        }
            if (sel_.color && e.resource == sel_.color) {
                ++color_reads_;
                if (e.tag) ++read_tags_[e.tag];
                if (last_scene_draw_event_ && !first_read_after_scene_pending_) {
                    first_read_after_scene_pending_ = color_reads_;
                    pending_tag_ = e.tag;
                }
            }
            break;
        case Kind::ColorWrite: target_[e.resource].last_other_write = events_; break;
        case Kind::CbUpdate: break; // handled above (nodes stay put: Memo may point at them)
        }
        return 0;
    }
    // VARIANT: native11/draw-runs
    // `n` more draws with the same facts as the draw `e` fed last, `vertices` between them, and no other event since:
    // the model ends where feeding them one by one would have left it. Only while the camera is not tracked (a draw's
    // bindings are not counted here), and only while NextDrawCannotFire(e) held when `e` was fed.
    void FeedRepeats(const Event& e, uint64_t n, uint64_t vertices)
    {
        if (!n) return;
        events_ += n;
        draws_ += static_cast<decltype(draws_)>(n);
        if (!flow_.empty() && !flow_.back().read && flow_.back().target == e.rt0 && flow_.back().depth == e.depth) {
            FlowStep& b = flow_.back();
            b.draws += static_cast<uint32_t>(n);
            b.multi += e.rt_count > 1 ? static_cast<uint32_t>(n) : 0u;
            b.tested += e.depth_test ? static_cast<uint32_t>(n) : 0u;
            b.vertices += vertices;
        } else flow_dropped_ += static_cast<uint32_t>(n); // the first of the run found the list full
        if (e.depth) {
            Cand& d = depth_[e.depth];
            d.draws += n;
            d.vertices += vertices;
            if (e.depth_test && e.rt0 && e.viewport_w >= 1.f && e.viewport_h >= 1.f) {
                if (d.extent == na::presentation::RasterExtent::Compact) d.compact_draws += n;
                if (d.extent == na::presentation::RasterExtent::Broad) d.broad_draws += n;
            }
            if (e.rt0) {
                PairCount& c = color_[{e.depth, e.rt0}];
                c.draws += n;
                if (e.rt_count > 1) c.multi_target_draws += n;
                c.last_draw = events_;
            }
        }
        if (e.rt0) target_[e.rt0].last_draw = events_;
        if (IsSceneDraw(e)) {
            scene_draws_ += static_cast<uint32_t>(n);
            if (depth_restarted_) restarted_draws_ += static_cast<uint32_t>(n);
            last_scene_draw_event_ = events_;
            if (e.rt0 == sel_.color) (e.depth_test || e.viewport_shader_depth ? tested_draws_ : flat_draws_) += static_cast<uint32_t>(n);
        } else if (sel_.valid() && e.rt0 == sel_.color) overlay_draws_ += static_cast<uint32_t>(n);
    }
    // No number of further draws like `e` can be the place where the picture is handed over (ShouldFireBeforeDraw counts
    // draws of two kinds; these are neither, or the picture is handed over at a read or already was).
    bool NextDrawCannotFire(const Event& e) const
    {
        if (fired_ || !sel_.valid() || sel_.screen_region || learned_read_ || e.rt0 != sel_.color) return true;
        if (learned_overlay_) return IsSceneDraw(e);
        return !learned_flat_ || !IsSceneDraw(e) || e.depth_test || e.viewport_shader_depth;
    }
    // Remember, per binding slot and target, WHERE this frame's records are, so that a draw whose bindings match the
    // last draw's updates the same records without looking them up again. The records themselves are identical either way.
    void SetRememberRecords(bool enabled) { remember_ = enabled; memo_ = {}; }
    // Slot lookups of scene draws answered from memory / looked up, since the last call.
    std::pair<uint64_t, uint64_t> TakeRecordCounts()
    {
        const std::pair<uint64_t, uint64_t> r{records_reused_, records_found_};
        records_reused_ = records_found_ = 0;
        return r;
    }
    // The scene and placement model stays warm without hashing or ranking camera bindings.
    void SetCameraTracking(bool enabled)
    {
        if (track_camera_ == enabled) return;
        track_camera_ = enabled;
        memo_ = {};
        if (!enabled) {
            cb_version_.clear();
            cb_scene_.clear();
            cb_ranges_.clear();
            camera_versions_.clear();
            last_cb_order_.clear();
        }
    }

    uint32_t CbVersion(Id cb) const
    {
        const auto it = cb_version_.find(cb);
        return it == cb_version_.end() ? 0 : it->second;
    }
    // The same, for the buffer a draw just fed to this model has at `slot`.
    uint32_t CbVersionAt(int slot, Id cb) const
    {
        const auto& s = memo_.slot[slot];
        return remember_ && s.version && s.cb == cb ? *s.version : CbVersion(cb);
    }
    // The camera buffer version used by most scene draws so far this frame (0 = none yet).
    uint32_t CameraVersionThisFrame() const
    {
        uint32_t best = 0, best_n = 0;
        for (const auto& kv : camera_versions_)
            if (kv.second > best_n) { best_n = kv.second; best = kv.first; }
        return best;
    }
    // A previous candidate is useful only if this scene actually bound it.
    uint32_t CameraCandidateVersion(Id cb, int slot, uint32_t& first, uint32_t& count) const
    {
        const auto it = cb_scene_.find({cb, slot});
        if (it == cb_scene_.end()) return 0;
        first = it->second.first;
        count = it->second.count;
        return it->second.last_version;
    }
    // Diagnostics: this frame's scene use of (cb, slot) so far; false when no scene draw bound it.
    bool CbSceneUse(Id cb, int slot, uint32_t& draws, uint32_t& versions) const
    {
        const auto it = cb_scene_.find({cb, slot});
        if (it == cb_scene_.end()) return false;
        draws = it->second.draws;
        versions = it->second.versions;
        return true;
    }
    size_t CbSceneBindings() const { return cb_scene_.size(); }
    size_t RankedCandidates() const { return last_cb_order_.size(); }
    // Camera-buffer candidates of the last frame, most scene draws first (for camera search).
    std::vector<std::pair<Id, int>> CameraCandidates(size_t max) const
    {
        std::vector<std::pair<Id, int>> r;
        for (const auto& c : last_cb_order_) {
            if (r.size() >= max) break;
            r.push_back(c);
        }
        return r;
    }
    struct CameraBinding { Id buffer; int slot; uint32_t first, count, version, draws; };
    // Distinct ranges on the same ring are distinct shader inputs. Preserve each
    // range used by THIS scene, not just the last range bound at that slot.
    std::vector<CameraBinding> SceneCameraBindings() const
    {
        std::vector<CameraBinding> result;
        result.reserve(cb_ranges_.size());
        for (const auto& kv : cb_ranges_) {
            const auto& k = kv.first;
            result.push_back({std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k),
                              kv.second.last_version, kv.second.draws});
        }
        // Equally used ranges keep the order of their places. A camera block bound to both shader stages ties with
        // itself, and an order by address would change with every buffer the game takes in turns: the start rule,
        // which wants one place several pictures in a row, would never finish.
        std::sort(result.begin(), result.end(), [](const CameraBinding& a, const CameraBinding& b) {
            return std::tie(b.draws, a.slot, a.first, a.count, a.buffer) < std::tie(a.draws, b.slot, b.first, b.count, b.buffer);
        });
        return result;
    }
    // The engine found the camera's matrices in this buffer (or, with 0, gave up on it).
    void SetCamera(Id cb, int slot) { sel_.camera_cb = cb; sel_.camera_slot = slot; }

    void EndFrame(bool inspect_lit_order = false, Id verified_peer = 0, bool detect_screen_regions = false)
    {
        ++stats_.frames;
        // At the untested-HUD point the HUD draws that follow still carry the scene depth; only a
        // depth-tested draw after the point says the point was too early.
        if (fired_ && (fired_flat_ ? tested_draws_ > fired_at_tested_draws_ : scene_draws_ > fired_at_scene_draws_)) {
            ++stats_.contradictions;
            stats_.last_miss = "The scene was still being drawn after DLSS ran (the point was too early); re-learning.";
        }
        if (!fired_ && sel_.valid() && (learned_read_ || learned_overlay_ || learned_flat_)) {
            ++stats_.missed;
            if (!unplaceable_this_frame_)
                stats_.last_miss = color_reads_ < learned_read_ ? "The scene colour was read fewer times than last frame; no point found."
                                                                : "The point was not reached.";
        }
        stats_.last_scene_draws = scene_draws_;
        stats_.last_restarted_draws = restarted_draws_;
        depth_restarted_ = false;
        restarted_draws_ = 0;
        stats_.last_draws = draws_;
        stats_.last_reads = color_reads_;
        stats_.last_read_after_scene = first_read_after_scene_pending_;
        stats_.last_draw_after_scene = first_overlay_after_scene_pending_;
        stats_.last_tested_draws = tested_draws_;
        stats_.last_untested_after_tested = first_flat_after_tested_pending_;
        if (sel_.valid()) ++stats_.selected_frames;

        // Learn the DLSS point for the next frame: the first read after the last scene draw.
        learned_read_ = sel_.valid() && first_read_after_scene_pending_ ? first_read_after_scene_pending_ : 0;
        // HUD rule: only when the scene colour had no read after its last scene draw.
        const bool hud_rule = sel_.valid() && !learned_read_ && (overlay_rule_ || OnScreen());
        learned_overlay_ = hud_rule && first_overlay_after_scene_pending_ ? first_overlay_after_scene_pending_ : 0;
        // VARIANT: point/before-untested-hud: only when the frame had no HUD draw the rule above knows.
        learned_flat_ = hud_rule && !learned_overlay_ && first_flat_after_tested_pending_ ? first_flat_after_tested_pending_ : 0;
        learned_tag_ = 0;
        if (learned_read_ && pending_tag_) {
            const auto it = read_tags_.find(pending_tag_);
            if (it != read_tags_.end() && it->second == 1) learned_tag_ = pending_tag_;
            else {
                ++stats_.tag_not_unique;
                stats_.last_miss = "The scene colour's first read after the scene has the same position key as another read; no single place to insert.";
            }
        }

        completed_lit_ = {};
        inspect_lit_order_ = inspect_lit_order;
        Choose(verified_peer, detect_screen_regions);
        stats_.learned_read = learned_read_;
        stats_.learned_overlay = learned_overlay_;
        stats_.learned_flat = learned_flat_;
        stats_.on_screen = OnScreen();

        // Camera ranking for the next frame.
        last_cb_order_.clear();
        std::vector<std::pair<std::pair<Id, int>, CbUse>> cbs(cb_scene_.begin(), cb_scene_.end());
        std::sort(cbs.begin(), cbs.end(), [](const auto& a, const auto& b) {
            if (a.second.draws != b.second.draws) return a.second.draws > b.second.draws;
            return a.first.second != b.first.second ? a.first.second < b.first.second : a.first.first < b.first.first;
        });
        // Steady blocks first. Blocks re-uploaded between most scene draws (per-object constants, or a
        // pass block the engine rewrites per shader variant with the camera repeated in it) come after
        // them, so they are still searched when the steady ones hold no camera. One entry per buffer
        // (a buffer bound on both stages is searched once, at its most-used slot).
        std::vector<std::pair<Id, int>> reuploaded;
        std::unordered_set<Id> seen;
        for (const auto& c : cbs) {
            if (!seen.insert(c.first.first).second) continue;
            const uint32_t allowed = std::max<uint32_t>(4, c.second.draws / 4);
            if (c.second.versions > allowed) reuploaded.push_back(c.first);
            else last_cb_order_.push_back(c.first);
        }
        last_cb_order_.insert(last_cb_order_.end(), reuploaded.begin(), reuploaded.end());
        stats_.camera_scene_draws = 0;
        for (const auto& c : cbs)
            if (sel_.camera_cb && c.first.first == sel_.camera_cb) stats_.camera_scene_draws += c.second.draws;
        stats_.camera_share = scene_draws_ ? double(stats_.camera_scene_draws) / scene_draws_ : 0;

        // Reset per-frame counters.
        memo_ = {}; // it points into the records cleared here
        last_flow_.swap(flow_);
        flow_.clear();
        last_flow_dropped_ = flow_dropped_;
        flow_dropped_ = 0;
        depth_.clear();
        color_.clear();
        target_.clear();
        cb_scene_.clear();
        cb_ranges_.clear();
        camera_versions_.clear();
        draws_ = scene_draws_ = color_reads_ = 0;
        events_ = last_scene_draw_event_ = 0;
        first_read_after_scene_pending_ = 0;
        pending_tag_ = 0;
        read_tags_.clear();
        overlay_draws_ = 0;
        first_overlay_after_scene_pending_ = 0;
        tested_draws_ = flat_draws_ = first_flat_after_tested_pending_ = 0;
        fired_flat_ = false;
        fired_at_tested_draws_ = 0;
        unplaceable_this_frame_ = false;
        fired_ = false;
        fired_at_scene_draws_ = 0;
    }

    // A draw of the scene: into the picture with the scene depth, or (with material layers) a
    // depth-tested draw into the layers with the scene depth.
    bool IsSceneDraw(const Event& e) const
    {
        if (!sel_.valid()) return false;
        if (e.depth == sel_.depth) {
            if (e.rt0 == sel_.color || e.viewport_shader_depth) return true;
            if (!wide_ || !e.depth_test) return false;
            if (e.rt0 == layer_) return true;
            for (Id l : more_layers_) if (e.rt0 == l) return true;
            return false;
        }
        return wide_ && second_depth_ && e.depth == second_depth_ && e.rt0 == sel_.color;
    }

private:
    struct Cand {
        uint64_t draws = 0, vertices = 0, clears = 0, last_clear = 0;
        bool indirect = false;
        bool drew_color = false;
        uint64_t compact_draws = 0, broad_draws = 0;
        float viewport_w = 0.f, viewport_h = 0.f;
        na::presentation::RasterExtent extent = na::presentation::RasterExtent::Unknown;
    };
    struct PairCount { uint64_t draws = 0, multi_target_draws = 0, first_draw = 0, last_draw = 0; };
    struct TargetUse { uint64_t last_draw = 0, first_read = 0, read_after = 0, last_read = 0, last_other_write = 0; }; // event order within the frame

    static constexpr size_t kFlowSteps = 96;
    void NoteFlow(bool read, Id target, Id depth, bool multi, bool tested, uint64_t vertices = 0)
    {
        if (!flow_.empty()) {
            FlowStep& b = flow_.back();
            if (b.read == read && b.target == target && b.depth == depth) {
                if (!read) { ++b.draws; b.multi += multi; b.tested += tested; b.vertices += vertices; }
                return;
            }
        }
        if (flow_.size() >= kFlowSteps) { ++flow_dropped_; return; }
        FlowStep f;
        f.read = read; f.target = target; f.depth = depth;
        if (!read) { f.draws = 1; f.multi = multi; f.tested = tested; f.vertices = vertices; }
        flow_.push_back(f);
    }

    void Draw(const Event& e)
    {
        ++draws_;
        NoteFlow(false, e.rt0, e.depth, e.rt_count > 1, e.depth_test, e.vertices);
        if (e.depth) {
            if (!remember_ || !memo_.depth || memo_.depth_id != e.depth) {
                memo_.depth = &depth_[e.depth];
                memo_.depth_id = e.depth;
            }
            Cand& d = *memo_.depth;
            ++d.draws;
            d.vertices += e.vertices;
            d.indirect = d.indirect || e.indirect;
            if (e.depth_test && e.rt0 && e.viewport_w >= 1.f && e.viewport_h >= 1.f) {
                if (d.viewport_w != e.viewport_w || d.viewport_h != e.viewport_h) {
                    const auto info = info_.find(e.depth);
                    if (info != info_.end()) {
                        d.viewport_w = e.viewport_w;
                        d.viewport_h = e.viewport_h;
                        d.extent = na::presentation::CompareRasterExtent(e.viewport_w, e.viewport_h,
                                                                       info->second.width, info->second.height);
                    }
                }
                d.compact_draws += d.extent == na::presentation::RasterExtent::Compact;
                d.broad_draws += d.extent == na::presentation::RasterExtent::Broad;
            }
            if (e.rt0) {
                d.drew_color = true;
                if (!remember_ || !memo_.pair || memo_.pair_id != std::pair<Id, Id>{e.depth, e.rt0}) {
                    memo_.pair = &color_[{e.depth, e.rt0}];
                    memo_.pair_id = {e.depth, e.rt0};
                }
                PairCount& c = *memo_.pair;
                ++c.draws;
                if (e.rt_count > 1) ++c.multi_target_draws;
                if (!c.first_draw) c.first_draw = events_;
                c.last_draw = events_;
            }
        }
        if (e.rt0) {
            if (!remember_ || !memo_.target || memo_.target_id != e.rt0) {
                memo_.target = &target_[e.rt0];
                memo_.target_id = e.rt0;
            }
            TargetUse& u = *memo_.target;
            u.last_draw = events_;
            u.read_after = 0; // a read before this draw was not the finished target
        }
        if (IsSceneDraw(e)) {
            ++scene_draws_;
            if (depth_restarted_) ++restarted_draws_;
            last_scene_draw_event_ = events_;
            first_read_after_scene_pending_ = 0; // a read before this draw was mid-scene
            pending_tag_ = 0;
            first_overlay_after_scene_pending_ = 0; // so was a non-scene draw into the colour
            if (e.rt0 == sel_.color) {
                if (e.depth_test || e.viewport_shader_depth) {
                    ++tested_draws_;
                    first_flat_after_tested_pending_ = 0; // an untested draw before this one was mid-scene
                } else {
                    ++flat_draws_;
                    if (tested_draws_ && !first_flat_after_tested_pending_) first_flat_after_tested_pending_ = flat_draws_;
                }
            }
            if (track_camera_) {
                CountCbs(e);
                if (sel_.camera_cb && sel_.camera_slot >= 0 && e.cb[sel_.camera_slot] == sel_.camera_cb) {
                    const uint32_t v = CbVersionAt(sel_.camera_slot, sel_.camera_cb);
                    if (remember_ && memo_.camera_count && memo_.camera_version == v) {
                        ++*memo_.camera_count; // the same version as the draw before: no search of the map
                    } else {
                        uint32_t& n = camera_versions_[v];
                        ++n;
                        if (remember_) { memo_.camera_count = &n; memo_.camera_version = v; }
                    }
                }
            }
        } else if (sel_.valid() && e.rt0 == sel_.color) {
            ++overlay_draws_;
            if (last_scene_draw_event_ && !first_overlay_after_scene_pending_) first_overlay_after_scene_pending_ = overlay_draws_;
        } else if (track_camera_ && !sel_.valid() && e.depth && e.rt0) {
            // Before a selection exists, rank camera candidates by draws with any depth.
            CountCbs(e);
        }
    }

    void CountCbs(const Event& e)
    {
        for (int i = 0; i < kCbBindSlots; ++i) {
            if (!e.cb[i]) continue;
            SlotMemo& m = memo_.slot[i];
            if (!remember_ || !m.use || m.cb != e.cb[i]) {
                m = {};
                m.cb = e.cb[i];
                m.use = &cb_scene_[{e.cb[i], i}];
            }
            // Entries only grow while this memo lives. A previously absent
            // version can appear only when another node has been added.
            if (!m.version && m.known_versions != cb_version_.size()) {
                const auto known = cb_version_.find(e.cb[i]);
                if (known != cb_version_.end()) m.version = &known->second;
                m.known_versions = cb_version_.size();
            }
            if (!m.range || m.first != e.cb_first[i] || m.count != e.cb_count[i]) {
                m.range = &cb_ranges_[{e.cb[i], i, e.cb_first[i], e.cb_count[i]}];
                m.first = e.cb_first[i];
                m.count = e.cb_count[i];
                ++records_found_;
            } else ++records_reused_;
            CbUse& u = *m.use;
            ++u.draws;
            u.first = e.cb_first[i];
            u.count = e.cb_count[i];
            const uint32_t v = m.version ? *m.version : 0;
            if (!u.versions || v != u.last_version) { ++u.versions; u.last_version = v; }
            CbUse& range = *m.range;
            ++range.draws;
            range.last_version = v;
        }
    }

    bool AspectOk(const ResourceInfo& r) const
    {
        if (!swap_w_ || !swap_h_ || !r.width || !r.height) return true; // unknown screen: no filter
        const double a = double(r.width) / r.height, s = double(swap_w_) / swap_h_;
        const double rx = double(swap_w_) / r.width, ry = double(swap_h_) / r.height;
        return std::fabs(a - s) <= 0.1 && rx >= 0.5 && rx <= 1.85 && ry >= 0.5 && ry <= 1.85;
    }

    // A single-sample picture no larger than the screen and at least half of it each way: bars on one
    // side pair (CenteredNativeRegion), bars all round, or a smaller picture the game stretches.
    bool CanFillScreenRegion(const ResourceInfo& r) const
    {
        return SamplesOk(r) && PlacedOrStretched(r);
    }
    bool SamplesOk(const ResourceInfo& r) const { return r.samples == 1 || take_multisampled_; }
    bool PlacedOrStretched(const ResourceInfo& r) const
    {
        return r.width && r.height && r.width <= swap_w_ && r.height <= swap_h_ &&
               !(r.width == swap_w_ && r.height == swap_h_) &&
               uint64_t(r.width) * 2 >= swap_w_ && uint64_t(r.height) * 2 >= swap_h_;
    }

    // The pair with the most vertices among those that are drawn like a scene, are not the screen's
    // shape, and cannot be taken as a picture placed inside the screen.
    void NoteRefusedScene()
    {
        if (!swap_w_ || !swap_h_) return;
        for (const auto& kv : color_) {
            const auto d = info_.find(kv.first.first), c = info_.find(kv.first.second);
            if (d == info_.end() || c == info_.end() || AspectOk(d->second) || kv.second.draws <= 8 ||
                c->second.width != d->second.width || c->second.height != d->second.height) continue;
            const auto usage = depth_.find(kv.first.first);
            if (usage == depth_.end() || (usage->second.vertices <= 3 && !usage->second.indirect)) continue;
            const auto& r = d->second;
            const uint32_t samples = (std::max)(r.samples, c->second.samples);
            const bool placed = PlacedOrStretched(r);
            NoScene why = NoScene::None;
            if (placed && samples != 1 && !take_multisampled_) why = NoScene::Multisampled;
            else if (placed) {
                const auto defer = region_retry_.find(kv.first);
                if (defer != region_retry_.end() && defer->second > stats_.frames) why = NoScene::AwaitingScreenProof;
            }
            if (why == NoScene::None || (refused_.why != NoScene::None && usage->second.vertices <= refused_.vertices)) continue;
            refused_ = {why, r.width, r.height, samples, usage->second.vertices, swap_w_, swap_h_};
        }
    }

    void Choose(Id verified_peer, bool detect_screen_regions)
    {
        // Loading screens and menus: one depth with <= 8 draws -> keep the old choice.
        uint64_t total_depth_draws = 0;
        for (const auto& kv : depth_) total_depth_draws += kv.second.draws;
        if (depth_.size() <= 1 && total_depth_draws <= 8) {
            ++stats_.loading_frames;
            return;
        }
        Id best_depth = 0;
        uint64_t best_v = 0;
        Id noncompact_depth = 0;
        uint64_t noncompact_vertices = 0;
        // A depth prepass and the colour pass can draw identical geometry.
        // On a tie prefer the one that actually had a colour target.
        bool best_paired = false, noncompact_paired = false;
        bool observed_broad = false;
        for (const auto& kv : depth_) {
            const Cand& c = kv.second;
            if (!c.draws || (c.vertices <= 3 && !c.indirect)) continue;
            const auto it = info_.find(kv.first);
            if (it == info_.end() || !AspectOk(it->second)) continue;
            const uint64_t v = c.vertices ? c.vertices : c.draws; // indirect-only: rank by draws
            if (v > best_v || (v == best_v && c.drew_color && !best_paired)) {
                best_v = v; best_depth = kv.first; best_paired = c.drew_color;
            }
            observed_broad |= c.broad_draws > 8;
            if (c.compact_draws != c.draws && (v > noncompact_vertices ||
                (v == noncompact_vertices && c.drew_color && !noncompact_paired))) {
                noncompact_vertices = v;
                noncompact_depth = kv.first;
                noncompact_paired = c.drew_color;
            }
        }
        // Require more than a loading frame's worth of broad draws before demoting an inset.
        if (observed_broad && noncompact_depth) {
            best_depth = noncompact_depth;
            best_v = noncompact_vertices;
        }
        Id best_color = 0;
        uint64_t best_cd = 0;
        if (best_depth) {
            const ResourceInfo& di = info_[best_depth];
            // VARIANT: scene/deliverable-picture-first: pictures the consumer can take first, the refused ones only
            // when nothing else is drawn with this depth.
            Id refused_color = 0;
            uint64_t refused_cd = 0;
            for (const auto& kv : color_) {
                if (kv.first.first != best_depth) continue;
                const auto it = info_.find(kv.first.second);
                if (it == info_.end() || it->second.width != di.width || it->second.height != di.height) continue;
                if (!undeliverable_.empty() && undeliverable_.count(kv.first)) {
                    if (kv.second.draws > refused_cd) { refused_cd = kv.second.draws; refused_color = kv.first.second; }
                    continue;
                }
                if (kv.second.draws > best_cd) { best_cd = kv.second.draws; best_color = kv.first.second; }
            }
            if (!best_color) { best_color = refused_color; best_cd = refused_cd; }
            else if (refused_cd > best_cd) ++stats_.undeliverable_passed;
        }
        bool screen_region = false;
        refused_ = {};
        if (!best_color) NoteRefusedScene();
        if (!best_color) {
            best_v = 0;
            // Use the real dimensions of the colour/depth pair. The screen challenge is tried first
            // where it is available; a pair it cannot prove is pushed (PushScreenRegion), never dropped.
            for (const auto& kv : color_) {
                const auto d = info_.find(kv.first.first), c = info_.find(kv.first.second);
                if (d == info_.end() || c == info_.end() || AspectOk(d->second) ||
                    !CanFillScreenRegion(d->second) || !SamplesOk(c->second) ||
                    c->second.width != d->second.width || c->second.height != d->second.height ||
                    kv.second.draws <= 8) continue;
                const auto usage = depth_.find(kv.first.first);
                if (usage == depth_.end() || (usage->second.vertices <= 3 && !usage->second.indirect)) continue;
                const auto defer = region_retry_.find(kv.first);
                if (defer != region_retry_.end() && defer->second > stats_.frames) continue;
                const auto vertices = usage->second.vertices;
                if (!best_color || vertices > best_v || (vertices == best_v && kv.second.draws > best_cd)) {
                    best_depth = kv.first.first;
                    best_color = kv.first.second;
                    best_v = vertices;
                    best_cd = kv.second.draws;
                }
            }
            screen_region = best_color != 0 && detect_screen_regions && !pushed_.count({best_depth, best_color});
        }
        if (!best_color) return; // nothing usable this frame: keep the old choice
        refused_ = {}; // a pair is being chosen: nothing to explain
        const Id most_drawn = best_color;
        const bool layered = AfterLayers(best_depth, best_color);
        if (screen_region) {
            const auto defer = region_retry_.find({best_depth, best_color});
            if (defer != region_retry_.end() && defer->second > stats_.frames) return;
        }
        // Preserve the camera and its learned bindings across a proven pair.
        // The reader chooses the current physical surface at execution time.
        if (verified_peer && completed_lit_.depth == sel_.depth &&
            ((completed_lit_.early == verified_peer && completed_lit_.late == sel_.color) ||
             (completed_lit_.late == verified_peer && completed_lit_.early == sel_.color)))
            best_color = sel_.color;
        if (layered) {
            ++stats_.layered_frames;
            if (best_depth == sel_.depth && best_color == sel_.color) {
                wide_ = true; layer_ = most_drawn;
                second_depth_ = note_.second_depth; more_layers_ = note_.more_layers;
            }
        }
        if (best_depth == sel_.depth && best_color == sel_.color) { pending_frames_ = 0; return; }
        if (best_depth == pending_.first && best_color == pending_.second) ++pending_frames_;
        else { pending_ = {best_depth, best_color}; pending_frames_ = 1; }
        if (pending_frames_ >= 3 || !sel_.valid()) {
            if (sel_.valid()) ++stats_.selection_changes;
            if (sel_.depth != best_depth) { wide_ = false; layer_ = 0; }
            second_depth_ = 0;
            more_layers_.clear();
            if (layered) { wide_ = true; layer_ = most_drawn; second_depth_ = note_.second_depth; more_layers_ = note_.more_layers; }
            sel_.depth = best_depth;
            sel_.color = best_color;
            sel_.screen_region = screen_region;
            sel_.depth_info = info_[best_depth];
            sel_.color_info = info_[best_color];
            sel_.camera_cb = 0;
            sel_.camera_slot = -1;
            learned_read_ = 0; // learn the point with the new selection first
            learned_tag_ = 0;
            learned_overlay_ = 0;
            learned_flat_ = 0;
            pending_frames_ = 0;
        }
    }

    // VARIANT: scene/after-layers (see the top of this file). `color` comes in as the most-drawn
    // target and leaves as the picture; true when the picture came after material layers. Also
    // fills the WHY note and the list of targets whose reads the next frame needs.
    bool AfterLayers(Id depth, Id& color)
    {
        const ResourceInfo& di = info_[depth];
        const Id found = note_.rule == PictureRule::AfterLayers ? note_.picture : 0; // last frame's, not yet in use perhaps
        note_ = ChoiceNote{};
        note_.most_drawn = note_.picture = color;
        const auto note_of = [&](Id id, const PairCount* drawn) {
            ColourNote n;
            n.id = id;
            if (drawn) {
                n.draws = drawn->draws;
                n.multi_target_draws = drawn->multi_target_draws;
                n.first_draw = drawn->first_draw;
                n.last_draw = drawn->last_draw;
            }
            const auto u = target_.find(id);
            if (u != target_.end()) {
                n.first_read = u->second.first_read;
                n.read_after = u->second.read_after;
                n.last_read = u->second.last_read;
            }
            const auto it = info_.find(id);
            if (it != info_.end()) {
                n.format = it->second.format;
                n.float_colour = it->second.float_colour;
                n.same_size = it->second.width == di.width && it->second.height == di.height;
            }
            return n;
        };
        std::vector<ColourNote> all;
        bool selected_listed = false;
        for (const auto& kv : color_) {
            if (kv.first.first != depth) continue;
            all.push_back(note_of(kv.first.second, &kv.second));
            selected_listed = selected_listed || kv.first.second == sel_.color;
        }
        // The picture in use stays a candidate on a frame that draws nothing more into it (an
        // indoor view with no sky, glass or smoke): it is still read after the layers.
        const bool in_use_here = wide_ && depth == sel_.depth && sel_.color != 0;
        if (in_use_here && !selected_listed) all.push_back(note_of(sel_.color, nullptr));
        std::sort(all.begin(), all.end(), [](const ColourNote& a, const ColourNote& b) {
            return a.draws != b.draws ? a.draws > b.draws : a.id < b.id;
        });
        // Reads the next frame needs, four targets in all: the picture in use, the most-drawn
        // target, the one last found, the floating-point targets (only they can be the picture),
        // then the rest.
        // VARIANT: scene/every-candidate-gets-its-turn
        // A renderer with more floating-point targets than places: a target whose reads are not
        // watched looks as if nobody ever read it, so the picture was never found when others were
        // drawn more. While nothing is found, the places move on along the list every eighth frame.
        watch_.clear();
        std::vector<Id> floating;
        const auto may_be = [&](Id id) {
            if (id != sel_.color && id != color && std::find(floating.begin(), floating.end(), id) == floating.end()) floating.push_back(id);
        };
        const auto watch = [&](Id id) {
            if (id && watch_.size() < 4 && std::find(watch_.begin(), watch_.end(), id) == watch_.end()) watch_.push_back(id);
        };
        watch(sel_.color);
        watch(color);
        watch(found);
        for (const auto& n : all)
            if (n.same_size && n.float_colour) may_be(n.id);
        // ... including those drawn with a second depth of the same size (scene/after-layers-second-depth).
        for (const auto& kv : color_) {
            if (kv.first.first == depth) continue;
            const auto dit = info_.find(kv.first.first), cit = info_.find(kv.first.second);
            if (dit == info_.end() || cit == info_.end() || !cit->second.float_colour) continue;
            if (dit->second.width != di.width || dit->second.height != di.height || cit->second.width != di.width ||
                cit->second.height != di.height) continue;
            may_be(kv.first.second);
        }
        const size_t places = 4 - watch_.size();
        if (found || floating.size() <= places) watch_turn_ = 0;
        else {
            // One order for all frames: by draws alone two equal targets could change places and be missed.
            std::sort(floating.begin(), floating.end());
            const size_t first = watch_turn_++ / 8 * places % floating.size();
            std::rotate(floating.begin(), floating.begin() + static_cast<std::ptrdiff_t>(first), floating.end());
        }
        for (const Id id : floating) watch(id);
        for (const auto& n : all)
            if (n.same_size) watch(n.id);
        const ColourNote* layer = nullptr;
        for (const auto& n : all)
            if (n.id == color) layer = &n;
        const ColourNote* picture = nullptr;
        const char* why = "";
        if (!layer) why = "the most-drawn target is not listed";
        else if (layer->float_colour) why = "the most-drawn target is floating point: it can be the picture";
        else if (layer->multi_target_draws * 4 < layer->draws) why = "the most-drawn target is drawn alone: not a material layer";
        else if (!layer->first_read) why = "the most-drawn target is not read after being drawn";
        else {
            why = "no floating-point target of the same size is drawn with the scene depth after the layers are read";
            for (const auto& n : all) {
                if (n.id == color || !n.same_size || !n.float_colour) continue;
                // The scene goes on in it after the layers are read, and it is read in turn. The
                // picture in use also stays while it is still read after the layers, on a frame
                // that draws nothing more into it or draws into it only before the lighting.
                const bool goes_on = n.draws && n.last_draw >= layer->first_read;
                const bool still_read = in_use_here && n.id == sel_.color && n.last_read >= layer->first_read;
                if (!(goes_on && n.read_after) && !still_read) {
                    why = goes_on ? "the later floating-point target is never read after its draws"
                                  : "a floating-point target is drawn with the scene depth only before the layers are read";
                    continue;
                }
                if (!picture || n.draws > picture->draws) picture = &n;
            }
        }
        // VARIANT: scene/after-layers-second-depth
        // A layered renderer that goes on with a second depth buffer of the same size once the
        // layers are read (the first one is then being read by the lighting): the picture is the
        // floating-point target the scene goes on in with that second depth, read in turn. Only
        // when no floating-point target drawn with the scene depth took the picture above.
        Id second_depth = 0;
        ColourNote second;
        if (layer && !layer->float_colour && layer->multi_target_draws * 4 >= layer->draws && layer->first_read) {
            const char* why_first = why;
            for (const auto& kv : color_) {
                if (kv.first.first == depth) continue;
                const auto dit = info_.find(kv.first.first);
                if (dit == info_.end() || dit->second.width != di.width || dit->second.height != di.height) continue;
                const ColourNote n = note_of(kv.first.second, &kv.second);
                if (!n.same_size || !n.float_colour) continue;
                const bool goes_on = n.draws && n.last_draw >= layer->first_read;
                const bool still_read = wide_ && n.id == sel_.color && n.last_read >= layer->first_read;
                if (!(goes_on && n.read_after) && !still_read) {
                    why = goes_on ? "a floating-point target follows the layers with a second depth of the same size, but is never read after its draws"
                                  : "a floating-point target is drawn with a second depth of the same size only before the layers are read";
                    continue;
                }
                if (!second_depth || n.draws > second.draws) { second = n; second_depth = kv.first.first; }
            }
            // The picture in use, kept above only because it is still read, is this same target.
            if (second_depth && (!picture || picture->id == second.id)) picture = &second;
            else {
                second_depth = 0;
                if (picture) why = why_first;
            }
        }
        // The note lists the most-drawn eight, and always the layer and the picture.
        note_.candidates.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(all.size(), 8)));
        for (const ColourNote* must : {layer, picture}) {
            if (!must) continue;
            bool listed = false;
            for (const auto& n : note_.candidates) listed = listed || n.id == must->id;
            if (!listed) note_.candidates.push_back(*must);
        }
        if (!picture) { note_.why = why; return false; }
        note_.rule = PictureRule::AfterLayers;
        note_.second_depth = second_depth;
        if (inspect_lit_order_ && !second_depth && depth == sel_.depth) {
            const ColourNote* a = nullptr;
            const ColourNote* b = nullptr;
            for (const auto& n : all) {
                if (!n.same_size || !n.float_colour || !n.draws) continue;
                if (!a) a = &n;
                else if (!b) b = &n;
                else { b = nullptr; break; }
            }
            if (a && b && a->format == b->format && (sel_.color == a->id || sel_.color == b->id)) {
                if (a->last_draw > b->last_draw) std::swap(a, b);
                // This labels completed color order. Depth can be reused
                // downstream after the reader has consumed the scene. The live
                // reader checks for intact depth again before evaluating DLAA.
                if (a->read_after > a->last_draw && b->read_after > b->last_draw && LitWrite(a->id, b->id, false))
                    completed_lit_ = {a->id, b->id, FirstLitWriter(a->id, b->id), depth};
            }
        }
        // The other sets of layers written with the scene depth: their depth-tested draws are scene too.
        note_.more_layers.clear();
        for (const auto& n : all)
            if (n.id != color && n.id != picture->id && n.same_size && !n.float_colour && n.draws && n.multi_target_draws * 4 >= n.draws &&
                note_.more_layers.size() < 4)
                note_.more_layers.push_back(n.id);
        note_.why = second_depth ? "material layers are read, then the scene goes on in a floating-point target with a second depth buffer of the same size" :
                    picture->draws && picture->last_draw >= layer->first_read
                        ? "material layers are read, then the scene goes on in a floating-point target"
                        : "material layers are read; the picture in use is still read after them and is kept (no scene draw into it after them this frame)";
        note_.picture = color = picture->id;
        return true;
    }

    struct PairHash {
        size_t operator()(const std::pair<Id, Id>& p) const { return std::hash<Id>()(p.first) ^ static_cast<size_t>(std::hash<Id>()(p.second) * 1099511628211ull); }
    };
    struct CbHash {
        size_t operator()(const std::pair<Id, int>& p) const { return std::hash<Id>()(p.first) ^ (size_t(p.second) * 2654435761u); }
    };

    uint32_t swap_w_ = 0, swap_h_ = 0;
    std::map<std::pair<Id, Id>, uint64_t> region_retry_;
    Refused refused_;
    bool take_multisampled_ = false;
    std::set<std::pair<Id, Id>> pushed_;
    std::set<std::pair<Id, Id>> undeliverable_; // scene/deliverable-picture-first
    std::unordered_map<Id, ResourceInfo> info_;
    std::unordered_map<Id, Cand> depth_;
    std::unordered_map<std::pair<Id, Id>, PairCount, PairHash> color_;
    std::unordered_map<Id, TargetUse> target_;
    std::vector<Id> watch_;
    uint32_t watch_turn_ = 0; // frames without a picture after layers while more targets could be it than are watched
    std::vector<FlowStep> flow_, last_flow_;
    uint32_t flow_dropped_ = 0, last_flow_dropped_ = 0;
    ChoiceNote note_;
    LitOrder completed_lit_{};
    bool inspect_lit_order_ = false;
    bool wide_ = false; // the scene is drawn through material layers (until the scene depth changes)
    Id layer_ = 0;      // their most-drawn target
    Id second_depth_ = 0;           // scene/after-layers-second-depth
    std::vector<Id> more_layers_;   // the other sets of layers
    struct CbUse { uint32_t draws = 0, versions = 0, last_version = 0, first = 0, count = 0; };
    std::unordered_map<std::pair<Id, int>, CbUse, CbHash> cb_scene_;
    std::map<std::tuple<Id, int, uint32_t, uint32_t>, CbUse> cb_ranges_;
    std::unordered_map<Id, uint32_t> cb_version_;
    // Where the current frame's records are (SetRememberRecords). Elements of these maps do not move when others are
    // added; every place that clears one of the maps empties this too. A copied model starts with an empty one.
    struct SlotMemo {
        Id cb = 0;
        uint16_t first = 0, count = 0;
        CbUse* use = nullptr;
        CbUse* range = nullptr;
        const uint32_t* version = nullptr;
        size_t known_versions = 0;
    };
    struct Memo {
        Memo() = default;
        Memo(const Memo&) {}
        Memo& operator=(const Memo&)
        {
            for (auto& s : slot) s = {};
            depth = nullptr; pair = nullptr; target = nullptr;
            camera_count = nullptr; camera_version = 0;
            return *this;
        }
        SlotMemo slot[kCbBindSlots];
        Id depth_id = 0, target_id = 0;
        std::pair<Id, Id> pair_id{0, 0};
        Cand* depth = nullptr;
        PairCount* pair = nullptr;
        TargetUse* target = nullptr;
        uint32_t* camera_count = nullptr; // camera_versions_ entry of camera_version (std::map nodes do not move)
        uint32_t camera_version = 0;
    } memo_;
    bool remember_ = false;
    uint64_t records_reused_ = 0, records_found_ = 0;
    bool track_camera_ = true;
    std::map<uint32_t, uint32_t> camera_versions_;
    std::vector<std::pair<Id, int>> last_cb_order_;
    Selection sel_;
    std::pair<Id, Id> pending_{0, 0};
    uint32_t pending_frames_ = 0;
    uint32_t draws_ = 0, scene_draws_ = 0, color_reads_ = 0, learned_read_ = 0;
    uint64_t events_ = 0, last_scene_draw_event_ = 0;
    bool unplaceable_this_frame_ = false;
    uint32_t first_read_after_scene_pending_ = 0;
    uint64_t pending_tag_ = 0, learned_tag_ = 0;
    bool overlay_rule_ = false;
    uint32_t overlay_draws_ = 0, first_overlay_after_scene_pending_ = 0, learned_overlay_ = 0;
    Id screen_ = 0;
    uint32_t tested_draws_ = 0, flat_draws_ = 0, first_flat_after_tested_pending_ = 0, learned_flat_ = 0;
    uint32_t fired_at_tested_draws_ = 0;
    bool fired_flat_ = false;
    std::unordered_map<uint64_t, uint32_t> read_tags_;
    bool fired_ = false;
    uint32_t fired_at_scene_draws_ = 0;
    bool depth_restarted_ = false;
    uint32_t restarted_draws_ = 0;
    Stats stats_;
};

} // namespace na::native11
