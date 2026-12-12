#pragma once
// The Referee asks "who painted this?" (2026-12-11).
//
// Why: the coverage trial (core/referee_coverage.hpp) moves classes of draws the host already knows were left
// off the jitter. In the tester's WWII run of 89ec96a its measure stayed at 2-3 % of edges not following the jitter
// (limit 0.6 %) with "no class of draws left off the jitter waiting for a trial": the content that ignores the
// jitter (the distant scenery; its depth follows the jitter, its colour does not) is painted by something
// outside every class the host counts. The Referee could see the fault and had no way to ask where it comes
// from. This gives it that question, for any game: for one frame the host reports every pass in draw order
// (a run of draws with the same targets, depth use, viewport and jitter state), which pictures each pass reads,
// and, on a few lines of the scene picture, which pass changed each pixel and which changed it last, sorted by
// how far away the pixel is. The answer names the pass that paints far (or near) content and whether that pass
// took the frame's sample, so the next class the Referee learns to move is the one that is really there.
//
// Portable: the host gives passes, the lines of the picture after each pass, and the depth on those lines.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace na::referee::painter {

constexpr unsigned kRows = 5;         // lines of the scene picture that are followed
constexpr unsigned kMaxPasses = 192;  // passes described; later ones are counted into the last
constexpr unsigned kMaxSlots = 96;    // pictures of the lines kept (slot 0: before the first scene-colour pass)
constexpr unsigned kMaxReads = 10;    // pictures a pass reads that the frame draws into
constexpr unsigned kBands = 5;        // how far away: background, farthest, far, middle, near

enum class Target : uint8_t { None, SceneColour, Other };
enum class Depth : uint8_t { None, Scene, Second, Other };

struct PassKey {
    uint64_t target = 0, depth = 0;
    uint32_t target_w = 0, target_h = 0;
    float viewport[6] = {};           // x, y, w, h, min depth, max depth of the game's own viewport 0
    Target target_kind = Target::None;
    Depth depth_kind = Depth::None;
    uint8_t targets = 0;              // render targets bound together
    uint8_t still_class = 0;          // the host's reason a scene mesh kept the game's grid (0: none)
    bool depth_test = false, depth_write = false, depth_read_only = false;
    bool mesh = false;                // more vertices than a full-screen pass
    bool on_sample = false;           // drawn through the frame's jitter sample
    bool sample_live = false;         // the frame's sample was in force (before the hand-over)
    bool operator==(const PassKey& o) const
    {
        return target == o.target && depth == o.depth && target_w == o.target_w && target_h == o.target_h &&
            std::memcmp(viewport, o.viewport, sizeof viewport) == 0 && target_kind == o.target_kind &&
            depth_kind == o.depth_kind && targets == o.targets && still_class == o.still_class &&
            depth_test == o.depth_test && depth_write == o.depth_write && depth_read_only == o.depth_read_only &&
            mesh == o.mesh && on_sample == o.on_sample && sample_live == o.sample_live;
    }
};

struct Read {
    uint64_t id = 0;
    uint32_t w = 0, h = 0;
    bool depth = false;               // a depth picture
};

struct Pass {
    PassKey key;
    uint32_t draws = 0;
    uint64_t vertices = 0;
    Read reads[kMaxReads];
    uint8_t n_reads = 0;
    bool more_reads = false;
    int slot = -1;                    // the lines of the scene picture after this pass (-1: not kept)
};

// What the host does before it forwards a draw: keep the lines of the scene picture in `slot` first.
struct Step {
    bool keep = false;
    unsigned slot = 0;
};

class Recorder {
public:
    void Begin()
    {
        passes_.clear();
        slots_ = 0;
        open_ = false;
        overflow_ = false;
    }
    // Before a draw is forwarded. A draw that begins a new pass closes the one before it.
    Step Note(const PassKey& key, uint64_t vertices)
    {
        Step step;
        if (open_ && passes_.back().key == key) {
            Count(vertices);
            return step;
        }
        step = Close();
        if (!step.keep && key.target_kind == Target::SceneColour && slots_ == 0) {
            step.keep = true; // the picture before anything of this frame's scene was drawn into it
            step.slot = slots_++;
        }
        if (passes_.size() < kMaxPasses) {
            Pass p;
            p.key = key;
            passes_.push_back(p);
        } else {
            overflow_ = true; // counted into the last pass described
        }
        open_ = true;
        Count(vertices);
        return step;
    }
    // A picture the open pass reads.
    void AddRead(const Read& r)
    {
        if (!open_ || passes_.empty() || overflow_) return;
        Pass& p = passes_.back();
        for (unsigned i = 0; i < p.n_reads; ++i) if (p.reads[i].id == r.id) return;
        if (p.n_reads >= kMaxReads) { p.more_reads = true; return; }
        p.reads[p.n_reads++] = r;
    }
    // The scene is handed over (or the frame ends): the open pass is closed.
    Step End() { return Close(); }
    const std::vector<Pass>& Passes() const { return passes_; }
    unsigned Slots() const { return slots_; }
    bool Overflow() const { return overflow_; }

private:
    void Count(uint64_t vertices)
    {
        Pass& p = passes_.back();
        ++p.draws;
        p.vertices += vertices;
    }
    Step Close()
    {
        Step step;
        if (!open_ || passes_.empty()) return step;
        open_ = false;
        Pass& p = passes_.back();
        if (p.key.target_kind != Target::SceneColour || p.slot >= 0 || slots_ == 0 || slots_ >= kMaxSlots) return step;
        p.slot = int(slots_);
        step.keep = true;
        step.slot = slots_++;
        return step;
    }
    std::vector<Pass> passes_;
    unsigned slots_ = 0;
    bool open_ = false, overflow_ = false;
};

// How far away a pixel is, from depth as the depth buffer stores it. `reversed`: far is 0.
inline unsigned Band(float depth, bool reversed)
{
    const float f = reversed ? depth : 1.f - depth; // about near plane / distance either way
    return f <= 0.f ? 0u : f <= 1.f / 255.f ? 1u : f <= .01f ? 2u : f <= .03f ? 3u : 4u;
}
inline const char* BandName(unsigned b)
{
    constexpr const char* names[kBands] = {"background", "farthest", "far", "middle", "near"};
    return b < kBands ? names[b] : "?";
}
// Which way the depth runs, from the values themselves: nearly all of a picture lies close to the far end.
inline bool Reversed(const float* depth, size_t n)
{
    size_t low = 0;
    for (size_t i = 0; i < n; ++i) low += depth[i] < .5f ? 1u : 0u;
    return low * 2 >= n;
}

struct PassShare {
    uint32_t painted[kBands] = {};    // pixels of the band this pass changed
    uint32_t last[kBands] = {};       // pixels of the band this pass was the last to change
};
struct Report {
    uint32_t band_pixels[kBands] = {};
    bool reversed = false, depth_known = false;
    std::vector<PassShare> shares;    // one per pass
};

// `lines`: slots x kRows x width pixels of `bpp` bytes, slot after slot. `depth`: kRows x width values on the
// same lines at the hand-over, or null when the host could not read the depth (every pixel is then "near").
inline Report Analyse(const std::vector<Pass>& passes, const uint8_t* lines, unsigned slots, unsigned width, unsigned bpp,
                      const float* depth)
{
    Report r;
    r.shares.resize(passes.size());
    const size_t pixels = size_t(kRows) * width;
    if (!lines || !slots || !width || !bpp) return r;
    r.depth_known = depth != nullptr;
    r.reversed = depth && Reversed(depth, pixels);
    std::vector<uint8_t> band(pixels, uint8_t(kBands - 1));
    if (depth) for (size_t i = 0; i < pixels; ++i) band[i] = uint8_t(Band(depth[i], r.reversed));
    for (size_t i = 0; i < pixels; ++i) ++r.band_pixels[band[i]];
    std::vector<int> last(pixels, -1);
    const size_t slot_bytes = pixels * bpp;
    for (size_t p = 0; p < passes.size(); ++p) {
        const int slot = passes[p].slot;
        if (slot < 1 || unsigned(slot) >= slots) continue;
        const uint8_t* after = lines + slot_bytes * size_t(slot);
        const uint8_t* before = after - slot_bytes;
        for (size_t i = 0; i < pixels; ++i) {
            if (std::memcmp(after + i * bpp, before + i * bpp, bpp) == 0) continue;
            ++r.shares[p].painted[band[i]];
            last[i] = int(p);
        }
    }
    for (size_t i = 0; i < pixels; ++i) if (last[i] >= 0) ++r.shares[size_t(last[i])].last[band[i]];
    return r;
}

} // namespace na::referee::painter
