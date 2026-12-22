#pragma once
// VARIANT: fold/screen-passes-in-blocks
//
// The Fold (core/fold_shading.hpp) shades the scene's meshes in blocks, but the full-screen passes the game runs
// before the picture reaches DLSS (lighting, fog, shadow masks, in any engine that draws them as two triangles or
// fewer) were still shaded once per pixel. This class lets the Referee shade those passes in the same blocks,
// pass by pass, and only where it has proof that the pixel DLSS keeps comes out the same.
//
// How a pass is drawn in blocks:
//  - the same shading rate as the scene's meshes (2x1 at Quality, 2x2 at Performance);
//  - the pass is nudged so the block's shading point lands on the kept pixel's centre (the last pixel of each block):
//    half a pixel left on a 2-pixel axis. A read made at the pass's own pixel position (Load at SV_Position) is
//    exact either way; a read made from the pass's interpolated texture coordinate (sampled or fetched) is exact
//    only with the nudge (RTX 5070 Ti card test, 2026-12-16, DX11 and DX12: bit-identical at every kept pixel
//    away from the edge);
//  - the nudge leaves the last column (and at 2x2 the last row) of the target unreached, so that strip is drawn
//    again, per pixel and unshifted, clipped to the strip. The two draws touch disjoint pixels, so blending stays
//    right.
//
// What the Referee proves before keeping it (no reading of the game's program is needed, so this works the same
// for old and new shader formats): on a trial frame the pass is drawn per pixel, the result copied, the target put
// back as it was, and the pass drawn again in blocks. The kept pixels of both are compared. A pass whose program
// reads a neighbour (a sampler at the pixel position, a blur) disagrees on most of them and stays per pixel. Each
// draw is timed on the same trial, so a pass is only kept in blocks where it is also cheaper.
// A kept pass is checked again now and then; one failed check puts it back for the rest of the run.
// Nothing here names a game: the rule is the shape of the pass.
#include "core/fold_shading.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace na::referee::block_pass {

constexpr uint64_t kScreenPassVertices = 6; // two triangles: more than this is a mesh

// The facts of one draw, gathered by the host right before it is issued.
struct Shape {
    bool fold_on = false;          // the Fold shades the scene in blocks this frame and the scene is not handed over yet
    bool recorded = false;         // DX11 deferred context: no draw order to rely on
    bool before_handover = true;   // proven to come before the picture is handed to DLSS (a pass after it is the
                                   // finished picture: shaded in blocks it would lose detail DLSS never sees)
    uint64_t vertices = 0;         // of this draw (0: not known, such as an indirect draw)
    bool takes_sample = false;     // already moved onto the frame's sample (then it is shaded as a scene draw already)
    bool writes_depth = false;     // a depth or stencil write: drawing it twice would not be the same
    bool writes_uav = false;       // writes through an unordered-access view: likewise
    bool in_query = false;         // inside a game query or predicate: our extra draws would change its answer
    uint32_t targets = 0;          // render targets bound
    bool scene_size = false;       // the target is the scene's size
    bool one_subresource = false;  // the target view is one mip of one slice
    bool multisampled = false;
    bool viewport_covers = false;  // one viewport, exactly the whole target
    bool scissor_covers = false;   // no scissor, or one that covers the whole target
    uint32_t bytes_per_pixel = 0;  // of the target's format (0: not a plain colour format)
};
enum class Left : uint8_t {
    None = 0,      // a candidate
    NotOn,         // the Fold is off, or the scene was handed over
    NotScreenPass, // a mesh, or the vertex count is not known
    Moved,         // takes the frame's sample (already a scene draw)
    Recorded,
    AfterScene,    // not proven to come before the hand-over
    Writes,        // depth, stencil or UAV writes
    Query,
    Targets,       // not exactly one target
    Size,          // the target is not the scene's size, one subresource, single sample
    Viewport,      // its own viewport or scissor
    Format,        // not a plain colour format
    Count
};
constexpr const char* LeftName(Left l)
{
    switch (l) {
    case Left::None: return "candidate";
    case Left::NotOn: return "fold_off";
    case Left::NotScreenPass: return "not_screen_pass";
    case Left::Moved: return "on_sample";
    case Left::Recorded: return "recorded";
    case Left::AfterScene: return "not_proven_before_handover";
    case Left::Writes: return "writes_depth_or_uav";
    case Left::Query: return "in_query";
    case Left::Targets: return "not_one_target";
    case Left::Size: return "other_size";
    case Left::Viewport: return "own_viewport";
    case Left::Format: return "format";
    default: return "?";
    }
}
constexpr Left Why(const Shape& s)
{
    if (!s.fold_on) return Left::NotOn;
    if (!s.vertices || s.vertices > kScreenPassVertices) return Left::NotScreenPass;
    if (s.takes_sample) return Left::Moved;
    if (s.recorded) return Left::Recorded;
    if (!s.before_handover) return Left::AfterScene;
    if (s.writes_depth || s.writes_uav) return Left::Writes;
    if (s.in_query) return Left::Query;
    if (s.targets != 1) return Left::Targets;
    if (!s.scene_size || !s.one_subresource || s.multisampled) return Left::Size;
    if (!s.viewport_covers || !s.scissor_covers) return Left::Viewport;
    if (!s.bytes_per_pixel) return Left::Format;
    return Left::None;
}

// The nudge, added to the viewport's top-left corner, in full-size pixels: the block's centre then samples what
// the kept pixel's centre sampled before. Exactly minus the kept pixel's centring (fold_shading.hpp).
struct Nudge { float dx = 0.f, dy = 0.f; };
constexpr Nudge NudgeFor(na::fold::Mode m)
{
    const auto b = na::fold::BlockFor(m);
    const auto p = na::fold::Pick(m);
    return {-na::fold::KeptPixelCentring(b.x, p.x), -na::fold::KeptPixelCentring(b.y, p.y)};
}

// The strip the nudged draw leaves unreached, drawn again per pixel and unshifted (at most two disjoint rects).
struct Rect { uint32_t left = 0, top = 0, right = 0, bottom = 0; };
inline unsigned EdgeStrips(na::fold::Mode m, uint32_t w, uint32_t h, Rect out[2])
{
    const Nudge n = NudgeFor(m);
    unsigned k = 0;
    if (!w || !h) return 0;
    const bool column = n.dx < 0.f, row = n.dy < 0.f;
    if (column) out[k++] = {w - 1, 0, w, h};
    if (row && (w > 1 || !column)) out[k++] = {0, h - 1, column ? w - 1 : w, h};
    return k;
}

// Bytes per pixel of a DXGI format given by number (plain colour formats only; 0 for anything else).
constexpr uint32_t BytesPerPixel(uint32_t f)
{
    if (f >= 1 && f <= 4) return 16;                // R32G32B32A32
    if (f >= 9 && f <= 18) return 8;                // R16G16B16A16, R32G32
    if (f >= 23 && f <= 39) return 4;               // R10G10B10A2, R11G11B10, R8G8B8A8, R16G16, R32_TYPELESS
    if (f == 41 || f == 42 || f == 43) return 4;    // R32 float/uint/sint
    if (f >= 48 && f <= 52) return 2;               // R8G8
    if (f == 53 || f == 54 || (f >= 56 && f <= 59)) return 2; // R16 (not D16)
    if (f >= 60 && f <= 65) return 1;               // R8, A8
    if (f == 67) return 4;                          // R9G9B9E5
    if (f == 85 || f == 86) return 2;               // B5G6R5, B5G5R5A1
    if (f >= 87 && f <= 93) return 4;               // B8G8R8A8/X8 and their kin, R10G10B10_XR_BIAS_A2
    return 0;
}

// The kept rows a trial compares: up to `want` rows, spread evenly, each the last row of a row of blocks.
inline unsigned KeptRows(uint32_t h, uint32_t block_y, unsigned want, uint32_t* out)
{
    if (!block_y) block_y = 1;
    const uint32_t rows = h / block_y;
    if (!rows || !want) return 0;
    const unsigned n = rows < want ? static_cast<unsigned>(rows) : want;
    for (unsigned i = 0; i < n; ++i) {
        const uint64_t r = (uint64_t(i) * 2 + 1) * rows / (uint64_t(n) * 2); // centre of each of n equal bands
        out[i] = static_cast<uint32_t>(r) * block_y + (block_y - 1);
    }
    return n;
}

struct Comparison { uint64_t compared = 0, differing = 0; };
// One row of the per-pixel result against the same row drawn in blocks: every kept pixel (the last of each block),
// byte for byte. The last column is the per-pixel edge strip: it is the same by construction and not counted.
inline void CompareKeptRow(const uint8_t* per_pixel, const uint8_t* blocks, uint32_t w, uint32_t bpp, uint32_t block_x,
                           Comparison& c)
{
    if (!block_x) block_x = 1;
    for (uint32_t x = block_x - 1; x + 1 < w; x += block_x) {
        const uint8_t* a = per_pixel + size_t(x) * bpp;
        const uint8_t* b = blocks + size_t(x) * bpp;
        bool same = true;
        for (uint32_t i = 0; i < bpp; ++i) same = same && a[i] == b[i];
        ++c.compared;
        if (!same) ++c.differing;
    }
}

// What one trial found.
struct Trial {
    Comparison kept;
    double ms_per_pixel = -1.0, ms_blocks = -1.0; // < 0: not timed
};

// The ledger of passes: one entry per pass signature (its program and shape, as the host forms it).
enum class Verdict : uint8_t { Unknown = 0, Blocks, PerPixel };
enum class Act : uint8_t { PerPixel = 0, Blocks, Trial };
enum class Reason : uint8_t { None = 0, Proven, Differs, NoSaving, Unchecked, Full };
constexpr const char* ReasonName(Reason r)
{
    switch (r) {
    case Reason::Proven: return "proven";
    case Reason::Differs: return "kept_pixels_differ";
    case Reason::NoSaving: return "no_saving";
    case Reason::Unchecked: return "could_not_be_checked";
    case Reason::Full: return "ledger_full";
    default: return "none";
    }
}
struct Entry {
    Verdict verdict = Verdict::Unknown;
    Reason reason = Reason::None;
    uint8_t passed = 0, inconclusive = 0, wanted = 0;
    uint64_t last_trial = 0;            // frame of the last trial started
    double ms_per_pixel = 0, ms_blocks = 0;
    uint32_t timed = 0;
    uint64_t compared = 0, differing = 0;
};

class Ledger {
public:
    static constexpr uint8_t kTrials = 3;           // passing trials before a pass is shaded in blocks
    static constexpr uint8_t kTrialsRemembered = 1; // when an earlier launch kept it (a hint, still proved)
    static constexpr uint8_t kInconclusive = 6;     // trials without an answer before giving up on a pass
    static constexpr uint64_t kTrialApart = 30;     // frames between two trials of one pass (other content, other sample)
    static constexpr uint64_t kRecheckApart = 7200; // frames between checks of a kept pass (about a minute)
    static constexpr double kMaxDiffering = 0.01;   // a kept pixel in a hundred may differ (view rays rounded differently)
    static constexpr uint64_t kMinCompared = 512;
    static constexpr double kMinSaving = 0.03;      // blocks must save at least 3 % of the pass's time
    static constexpr size_t kMaxEntries = 512;

    // What to do with this draw of pass `sig` on frame `frame`. `trial_free`: no trial is in flight now.
    // `remembered`: an earlier launch kept this pass in blocks.
    Act Decide(uint64_t sig, uint64_t frame, bool trial_free, bool remembered = false)
    {
        auto it = entries_.find(sig);
        if (it == entries_.end()) {
            if (entries_.size() >= kMaxEntries) return Act::PerPixel;
            Entry e;
            e.wanted = remembered ? kTrialsRemembered : kTrials;
            it = entries_.emplace(sig, e).first;
        }
        Entry& e = it->second;
        switch (e.verdict) {
        case Verdict::PerPixel: return Act::PerPixel;
        case Verdict::Blocks:
            if (trial_free && frame >= e.last_trial + kRecheckApart) { e.last_trial = frame; return Act::Trial; }
            return Act::Blocks;
        default:
            if (trial_free && (!e.last_trial || frame >= e.last_trial + kTrialApart)) { e.last_trial = frame; return Act::Trial; }
            return Act::PerPixel;
        }
    }
    // A trial's answer. Returns the entry's verdict after it.
    Verdict Result(uint64_t sig, const Trial& t)
    {
        const auto it = entries_.find(sig);
        if (it == entries_.end()) return Verdict::Unknown;
        Entry& e = it->second;
        e.compared += t.kept.compared;
        e.differing += t.kept.differing;
        if (t.ms_per_pixel >= 0 && t.ms_blocks >= 0) { e.ms_per_pixel += t.ms_per_pixel; e.ms_blocks += t.ms_blocks; ++e.timed; }
        if (t.kept.compared < kMinCompared) {
            if (++e.inconclusive >= kInconclusive) Settle(e, Verdict::PerPixel, Reason::Unchecked);
            return e.verdict;
        }
        if (double(t.kept.differing) > kMaxDiffering * double(t.kept.compared)) {
            Settle(e, Verdict::PerPixel, Reason::Differs);
            return e.verdict;
        }
        if (e.verdict == Verdict::Blocks) return e.verdict; // a re-check held
        if (++e.passed < e.wanted) return e.verdict;
        // Proven the same at the kept pixels: kept only where it is also cheaper (when it was timed).
        if (e.timed && e.ms_blocks > e.ms_per_pixel * (1.0 - kMinSaving)) Settle(e, Verdict::PerPixel, Reason::NoSaving);
        else Settle(e, Verdict::Blocks, Reason::Proven);
        return e.verdict;
    }
    // A trial that could not be made or read (no copy, timestamps lost): counted, never a verdict on its own.
    void Lost(uint64_t sig)
    {
        const auto it = entries_.find(sig);
        if (it != entries_.end() && ++it->second.inconclusive >= kInconclusive && it->second.verdict == Verdict::Unknown)
            Settle(it->second, Verdict::PerPixel, Reason::Unchecked);
    }
    const Entry* Find(uint64_t sig) const
    {
        const auto it = entries_.find(sig);
        return it == entries_.end() ? nullptr : &it->second;
    }
    struct Totals { uint32_t unknown = 0, blocks = 0, per_pixel = 0, differs = 0, no_saving = 0, unchecked = 0; double saved_ms = 0; };
    Totals Count() const
    {
        Totals t;
        for (const auto& [sig, e] : entries_) {
            (void)sig;
            if (e.verdict == Verdict::Blocks) {
                ++t.blocks;
                if (e.timed) t.saved_ms += (e.ms_per_pixel - e.ms_blocks) / e.timed;
            } else if (e.verdict == Verdict::PerPixel) {
                ++t.per_pixel;
                if (e.reason == Reason::Differs) ++t.differs;
                else if (e.reason == Reason::NoSaving) ++t.no_saving;
                else if (e.reason == Reason::Unchecked) ++t.unchecked;
            } else ++t.unknown;
        }
        return t;
    }
    size_t Size() const { return entries_.size(); }

private:
    static void Settle(Entry& e, Verdict v, Reason r) { e.verdict = v; e.reason = r; }
    std::unordered_map<uint64_t, Entry> entries_;
};

} // namespace na::referee::block_pass
