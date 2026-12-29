#pragma once
// VARIANT: jitter/small-overlays-by-cover (2026-12-28)
// Which draws of two triangles or fewer are small pictures laid over the scene, and which are full-screen passes.
//
// jitter/small-scene-overlays told them apart by what the pixel shader reads: a picture of the frame bound, so a
// full-screen pass, so left on the game's grid. An arrow head that takes its shadow from a screen-sized shadow picture
// reads one too (the tester's Hearts of Iron IV run of 2026-12-28: none of 14 such draws a picture moved, their edges
// stood off the jitter on 39 % of the blocks and jumped 0.1-0.4 px a picture after DLSS at Performance, while the arrow's
// body, a mesh reading the same picture, moved with the scene without harm). So do soft particles, decals and markers
// that read the scene's depth.
//
// What makes a full-screen pass is that it covers the screen. That is measured: the hosts count the pixels the card
// shaded for such a draw (a pipeline-statistics query around it, read frames later without waiting) and tell this
// ledger, by the draw's pipeline. A pipeline whose draws were all small, on two frames or more, is a small picture: its
// draws take the scene's sample like the mesh beside them. One draw that covered a quarter of the scene or more makes the
// pipeline a full-screen pass for as long as the scene lasts, also when small draws share it (a game's one "textured
// rectangle" shader): which draw is which cannot be told before it is drawn, and in doubt a draw stays still, as before.
// Small pipelines go on being measured now and then, so one that starts covering the screen is caught.
// Nothing measured yet is "unknown": still, and measured on every draw.
#include <array>
#include <cstdint>

namespace neural_alias {

enum class Cover : uint8_t { Unknown, Small, Whole };

class SmallDrawCover {
public:
    static constexpr unsigned kKeys = 64;
    static constexpr uint32_t kProofFrames = 2;   // frames with small draws only before the pipeline counts as small
    static constexpr uint32_t kRecheckEvery = 16; // frames between measurements of a pipeline known to be small
    // A draw that shaded a quarter of the scene's pixels or more covers the screen. (Shaded in 2x2 blocks a full-screen
    // pass still invokes its shader on a quarter of them; the hosts scale the count by the block before they call.)
    static constexpr bool CoversScreen(uint64_t pixels, uint64_t scene_pixels) { return scene_pixels && pixels >= scene_pixels / 4; }

    Cover Of(uint64_t key) const
    {
        const Entry* e = Find(key);
        if (!e) return Cover::Unknown;
        if (e->whole) return Cover::Whole;
        return e->small_frames >= kProofFrames ? Cover::Small : Cover::Unknown;
    }
    // Whether the host should count this draw's pixels. Whole is final: nothing more to learn.
    bool WantsMeasure(uint64_t key, uint32_t frame) const
    {
        const Entry* e = Find(key);
        if (!e) return true;
        if (e->whole) return false;
        if (e->small_frames < kProofFrames) return true;
        return frame - e->measured_frame >= kRecheckEvery;
    }
    // One measured draw. `pixels` 0 says nothing (culled, off the screen, not drawn after all).
    void Measured(uint64_t key, uint64_t pixels, uint64_t scene_pixels, uint32_t frame)
    {
        if (!key || !pixels || !scene_pixels) return;
        Entry* e = Find(key);
        if (!e) {
            e = Oldest(frame);
            *e = {};
            e->key = key;
        }
        e->seen_frame = frame;
        if (CoversScreen(pixels, scene_pixels)) {
            if (!e->whole) {
                ++(e->small_frames ? mixed_ : whole_);
                if (e->small_frames >= kProofFrames) --small_;
            }
            e->whole = true;
            return;
        }
        if (e->whole) return;
        if (!e->small_frames || e->measured_frame != frame) {
            if (e->small_frames < UINT32_MAX) ++e->small_frames;
            if (e->small_frames == kProofFrames) ++small_;
        }
        e->measured_frame = frame;
    }
    // A draw of this pipeline was seen (keeps it from being forgotten for a busier one).
    void Seen(uint64_t key, uint32_t frame)
    {
        if (Entry* e = Find(key)) e->seen_frame = frame;
    }
    // A new scene (another size, another game picture): what a pipeline covered there says nothing here.
    void Reset() { *this = {}; }

    // For the log: pipelines proven small, proven full-screen, and those that were small before a draw covered the screen.
    uint32_t SmallPipelines() const { return small_; }
    uint32_t WholePipelines() const { return whole_; }
    uint32_t MixedPipelines() const { return mixed_; }

private:
    struct Entry {
        uint64_t key = 0;
        uint32_t small_frames = 0, measured_frame = 0, seen_frame = 0;
        bool whole = false;
    };
    const Entry* Find(uint64_t key) const
    {
        if (!key) return nullptr;
        for (const Entry& e : entries_) if (e.key == key) return &e;
        return nullptr;
    }
    Entry* Find(uint64_t key) { return const_cast<Entry*>(static_cast<const SmallDrawCover*>(this)->Find(key)); }
    Entry* Oldest(uint32_t frame)
    {
        Entry* best = &entries_[0];
        for (Entry& e : entries_) {
            if (!e.key) return &e;
            if (frame - e.seen_frame > frame - best->seen_frame) best = &e;
        }
        return best;
    }
    std::array<Entry, kKeys> entries_{};
    uint32_t small_ = 0, whole_ = 0, mixed_ = 0;
};

// What a draw of two triangles or fewer, drawn into the scene through the scene's viewport without a depth test, is
// taken for. `reads_frame_picture`: its pixel shader has a picture of the frame bound (IsFramePicture).
enum class SmallDraw : uint8_t {
    Moves,          // reads no picture of the frame: a small picture laid over the scene (jitter/small-scene-overlays)
    MovesMeasured,  // reads one, and its pipeline's draws were measured small (this variant)
    StillUnmeasured,// reads one, nothing measured yet
    StillWhole,     // reads one, and a draw of its pipeline covered the screen
    StillCut,       // reads one, and a scissor or a stencil test may hide part of it: few shaded pixels prove nothing
};
// Whether a scissor rectangle leaves out part of a scene of w x h. A light or a skin pass drawn over the whole screen but
// let through only where a scissor or the stencil allows shades few pixels and is a full-screen pass all the same, so a
// draw cut either way is neither measured nor moved.
// A draw that writes the stencil where it passes is different: it marks what it drew (an arrow whose overlapping parts are
// to be drawn once a pixel), so the test hides only what it or its like already covered and the count says how big it is.
constexpr bool StencilCuts(bool tests, bool marks_what_it_draws) { return tests && !marks_what_it_draws; }
constexpr bool ScissorCuts(int64_t left, int64_t top, int64_t right, int64_t bottom, uint32_t w, uint32_t h)
{
    return left > 0 || top > 0 || right < int64_t(w) || bottom < int64_t(h);
}
constexpr SmallDraw SmallDrawIs(bool reads_frame_picture, Cover cover, bool cut = false)
{
    if (!reads_frame_picture) return SmallDraw::Moves;
    if (cut) return SmallDraw::StillCut;
    return cover == Cover::Small ? SmallDraw::MovesMeasured : cover == Cover::Whole ? SmallDraw::StillWhole : SmallDraw::StillUnmeasured;
}
constexpr bool SmallDrawMoves(SmallDraw d) { return d == SmallDraw::Moves || d == SmallDraw::MovesMeasured; }

} // namespace neural_alias
