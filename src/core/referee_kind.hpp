// Referee: what kind of frames is this game showing?
//
// (Cort 2026-12-02: the Referee is to respond properly to a game it has not seen before, and to be prepared
// for kinds of game that have not shown up yet.) Every part of the Referee so far answers one question about
// one decision. None of them says what the game in front of it is LIKE, so a part meeting an unusual game
// cannot know that its usual pass marks do not fit. This file is that description: a handful of traits read
// from the samples the Referee already takes (the small copies of DLSS's input and of the screen, and the
// motion points), with no game name, no API and no new work on the graphics card. Both APIs feed it through
// the one sampler (capture/referee_gpu.cpp).
//
// Traits, each a number per window (a few seconds of samples) and a yes/no that changes only slowly:
//   dark        most of DLSS's input is near black (night, space): black is the picture, not a fault.
//   low_texture most of the input has no edges to compare (fog, sky, flat interface panels): proofs that
//               need texture will be rare.
//   interface   a large share of the screen stays exactly as it was while the picture under it changes
//               (cards, management, map games with big panels): little 3D picture to judge.
//   bars        the screen has a pair of black bands the input does not have (the picture does not fill the screen),
//               or the input itself carries bands (a cutscene inside the picture).
//   rush        motion grows steadily from the middle of the picture outward and is large (racing, flying):
//               "too much motion to judge" is this game's normal state, not a passing moment.
//   size_moves  the size of DLSS's input changed several times by itself (dynamic resolution).
//   unexplained a large share of moving points is predicted by neither the vectors nor standing still.
// A trait is raised after kRaise windows in a row above its mark and dropped after kDrop windows in a row
// below a lower mark, so a part that reads it is not flipped on and off by one odd scene.
//
// Pure logic: construction/tests/cpu/referee_kind_test.cpp.
#pragma once
#include "core/referee.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace na::referee {

enum class Trait : uint8_t { Dark, LowTexture, Interface, Bars, Rush, SizeMoves, Unexplained, Count };
constexpr unsigned kTraits = unsigned(Trait::Count);
constexpr uint32_t Bit(Trait t) { return 1u << unsigned(t); }
inline const char* TraitName(unsigned t)
{
    constexpr const char* names[kTraits] = {"dark", "low_texture", "interface", "bars", "rush", "size_moves", "unexplained"};
    return t < kTraits ? names[t] : "?";
}

// One window's numbers, each a share between 0 and 1 unless said otherwise.
struct KindNumbers {
    float value[kTraits]{};
    float bars_screen = 0, bars_picture = 0; // share of the screen's rows and columns in bands; of the input's
    float motion_px = 0;                     // mean vector length of the textured moving points, pixels
    uint32_t samples = 0;
};

class FrameKind {
public:
    static constexpr float kNearBlack = kNearBlackLog; // log2 luminance: under about 1/250 of white (core/referee.hpp)
    static constexpr float kEdge = .03f;          // log2 step to a neighbour that counts as an edge
    static constexpr float kStatic = .01f;        // a screen cell that changed less than this stayed as it was
    static constexpr float kChanged = .08f;       // an input cell that changed more than this shows something else
    static constexpr unsigned kRaise = 2, kDrop = 3;
    // A cell of the screen is the screen's own (interface, a bar, a clipped sky) once it stayed as it was this
    // many times while DLSS's input under it changed, with no change of its own in between.
    static constexpr uint8_t kCellOwn = 3, kCellMost = 6;
    static constexpr float kClipRange = 1.f;      // log2: the screen's brightest flat cells can be clipped only when darker parts sit a stop or more under them
    // Raise above `on`, drop below `off`.
    static constexpr float kOn[kTraits] = {.60f, .70f, .45f, .08f, .50f, .50f, .40f};
    static constexpr float kOff[kTraits] = {.45f, .55f, .30f, .04f, .25f, .10f, .25f};

    // One sample of the Referee (the card's result buffer, core/referee.hpp layout). input_w/h: the size of
    // DLSS's input for this sample. `score`: the sample's own score (moving and explained points).
    void Add(const float* data, bool have_screen, bool have_motion, uint32_t input_w, uint32_t input_h, const SampleScore& score)
    {
        if (!data) return;
        const float* in = data + BlockOffset(kThumbInput);
        const float* screen = data + BlockOffset(kThumbScreen);
        ++n_.samples;
        // dark and low texture, on DLSS's input
        uint32_t dark = 0, flat = 0;
        for (uint32_t y = 0; y + 1 < kThumbH; ++y)
            for (uint32_t x = 0; x + 1 < kThumbW; ++x) {
                const float v = in[y * kThumbW + x];
                if (v < kNearBlack) ++dark;
                if (std::fabs(in[y * kThumbW + x + 1] - v) + std::fabs(in[(y + 1) * kThumbW + x] - v) < kEdge) ++flat;
            }
        const float cells = float((kThumbW - 1) * (kThumbH - 1));
        sum_[unsigned(Trait::Dark)] += float(dark) / cells;
        sum_[unsigned(Trait::LowTexture)] += float(flat) / cells;
        // bars: bands at the borders that are near black from edge to edge
        // (the smallest of the window: bands are there on every sample, a dark corner of a night scene is not)
        bars_picture_ = (std::min)(bars_picture_, Bands(in));
        if (have_screen) {
            bars_screen_ = (std::min)(bars_screen_, Bands(screen));
            ++screens_;
        }
        // interface: the screen kept a cell exactly while the input under it changed
        if (have_screen && have_prev_) {
            if (cells_.size() != kThumbFloats) { cells_.assign(kThumbFloats, 0); own_.assign(kThumbFloats, 0); }
            // The screen's brightest value, and whether the screen has a picture with a range under it. A screen
            // that is one flat value all over (a full-screen panel, a fade) has no "brightest part": nothing of it
            // is taken for a clipped sky.
            float top = -1e30f, low = 1e30f;
            for (uint32_t i = 0; i < kThumbFloats; ++i) {
                top = (std::max)(top, screen[i]);
                if (screen[i] >= kNearBlack) low = (std::min)(low, screen[i]);
            }
            const bool ranged = top - low >= kClipRange;
            uint32_t changed = 0, kept = 0, own = 0;
            for (uint32_t i = 0; i < kThumbFloats; ++i) {
                const float moved = std::fabs(screen[i] - prev_screen_[i]);
                const float under = std::fabs(in[i] - prev_in_[i]);
                if (!std::isfinite(moved) || !std::isfinite(under)) {
                    cells_[i] = own_[i] = 0;
                    continue;
                }
                // The map of the screen's own cells (part 1: the picture is compared outside them).
                if (moved >= kChanged) cells_[i] = 0;
                else if (under >= kChanged && moved < kStatic && cells_[i] < kCellMost) ++cells_[i];
                own_[i] = cells_[i] >= kCellOwn ? 1 : 0;
                own += own_[i];
                if (under < kChanged) continue;
                ++changed;
                if (moved >= kStatic) continue;
                // The interface NUMBER counts only cells that show something: a black cell (a bar, a crushed
                // shadow) or a flat cell at the picture's brightest value (a clipped sky, snow) hides the change
                // under it without any interface being drawn there.
                if (screen[i] < kNearBlack || (ranged && screen[i] >= top - .02f && Flat(screen, i))) continue;
                ++kept;
            }
            own_cells_ = own;
            // Judged only when the picture really moved: a still camera says nothing about the interface.
            if (changed * 10 >= kThumbFloats) { interface_ += float(kept) / float(kThumbFloats); ++interface_n_; }
        }
        if (have_screen) {
            prev_in_.assign(in, in + kThumbFloats);
            prev_screen_.assign(screen, screen + kThumbFloats);
            have_prev_ = true;
        }
        // rush: vector length against distance from the middle, over the textured moving points
        if (have_motion) {
            const float* pts = data + BlockOffset(kPoints);
            double sr = 0, sl = 0, srr = 0, srl = 0; uint32_t n = 0;
            for (uint32_t j = 0; j < kGridH; ++j)
                for (uint32_t i = 0; i < kGridW; ++i) {
                    const float* p = pts + (j * kGridW + i) * kPointValues;
                    if (p[kLength] < 0 || p[kContrast] < .03f) continue;
                    const float dx = (float(i) + .5f) / kGridW - .5f, dy = ((float(j) + .5f) / kGridH - .5f) * float(kGridH) / float(kGridW);
                    const double r = std::sqrt(double(dx) * dx + double(dy) * dy) * 2.; // 0 in the middle, 1 at the side edges
                    sr += r; sl += p[kLength]; srr += r * r; srl += r * p[kLength]; ++n;
                }
            if (n >= 200) {
                const double den = n * srr - sr * sr;
                const double slope = den > 1e-9 ? (n * srl - sr * sl) / den : 0; // pixels gained from the middle to the edge
                const double middle = (sl - slope * sr) / n;
                const double mean = sl / n;
                motion_ += mean; ++motion_n_;
                // Outward growth of at least 4 pixels that is most of the motion at the edge: not a pan (same
                // length everywhere) and not a still picture.
                if (slope >= 4. && slope >= 2. * (middle > 0 ? middle : 0)) ++rush_;
            }
            if (score.moving >= 50) { unexplained_ += 1.f - float(score.explained) / float(score.moving); ++unexplained_n_; }
        }
        if (input_w && input_h) {
            if (last_w_ && (input_w != last_w_ || input_h != last_h_)) ++size_changes_;
            last_w_ = input_w; last_h_ = input_h;
        }
    }

    // Ends the window. True when the set of traits changed.
    bool Close()
    {
        const uint32_t before = traits_;
        KindNumbers n = n_;
        if (n.samples) {
            const float s = float(n.samples);
            n.value[unsigned(Trait::Dark)] = sum_[unsigned(Trait::Dark)] / s;
            n.value[unsigned(Trait::LowTexture)] = sum_[unsigned(Trait::LowTexture)] / s;
            n.value[unsigned(Trait::Interface)] = interface_n_ ? interface_ / float(interface_n_) : -1.f;
            n.bars_picture = bars_picture_ > 1.f ? 0.f : bars_picture_;
            n.bars_screen = screens_ && bars_screen_ <= 1.f ? bars_screen_ : 0.f;
            // Bands on the screen beyond those of the input, or bands the input carries itself.
            n.value[unsigned(Trait::Bars)] = (std::max)(n.bars_screen - n.bars_picture, n.bars_picture);
            n.value[unsigned(Trait::Rush)] = motion_n_ ? float(rush_) / float(motion_n_) : -1.f;
            n.motion_px = motion_n_ ? float(motion_ / motion_n_) : 0;
            // Three changes of size in one window: the game is moving it, not the player.
            n.value[unsigned(Trait::SizeMoves)] = size_changes_ >= 3 ? 1.f : size_changes_ ? .3f : 0.f;
            n.value[unsigned(Trait::Unexplained)] = unexplained_n_ ? unexplained_ / float(unexplained_n_) : -1.f;
            for (unsigned t = 0; t < kTraits; ++t) {
                const float v = n.value[t];
                if (v < 0) continue; // not measured in this window: the trait stays as it is
                const uint32_t trait = 1u << t;
                const bool on = traits_ & trait;
                if (probation_ & trait) {
                    run_[t] = v >= kOn[t] ? run_[t] + 1 : 0;
                    if (v < kOff[t] || run_[t] == 3) {
                        probation_ &= ~trait;
                        run_[t] = 0;
                        if (v < kOff[t]) traits_ &= ~trait;
                    }
                    continue;
                }
                if (!on) { run_[t] = v >= kOn[t] ? run_[t] + 1 : 0; if (run_[t] >= kRaise) { traits_ |= 1u << t; run_[t] = 0; } }
                else { run_[t] = v < kOff[t] ? run_[t] + 1 : 0; if (run_[t] >= kDrop) { traits_ &= ~(1u << t); run_[t] = 0; } }
            }
            last_ = n;
            ++windows_;
        }
        n_ = {}; sum_ = {}; bars_picture_ = bars_screen_ = 2.f; interface_ = unexplained_ = 0; motion_ = 0;
        screens_ = interface_n_ = motion_n_ = rush_ = unexplained_n_ = size_changes_ = 0;
        return traits_ != before;
    }

    uint32_t Traits() const { return traits_; }
    bool Has(Trait t) const { return traits_ & Bit(t); }
    // The screen's own cells: where the screen does not show what DLSS's input does (interface panels, bars,
    // clipped or crushed areas). 0/1 a thumbnail cell; empty until two screens were seen.
    const std::vector<uint8_t>& OwnCells() const { return own_; }
    uint32_t OwnCellCount() const { return own_cells_; }
    // Whether enough of the screen is its own for the picture question to be asked outside it: an eighth or
    // more. That takes in cutscene bars drawn over the picture (2.39:1 on a 16:9 screen: a quarter of the
    // height, part 7) and big panels; an ordinary HUD stays under it and the whole screen is compared.
    static constexpr uint32_t kOwnCompareShare = 8;
    bool ComparesOutsideOwnCells() const { return own_cells_ * kOwnCompareShare >= kThumbFloats; }
    // The picture question asked outside those cells: edge correlation of `which` (kThumbInput or kThumbOutput)
    // and the screen, the screen's own cells left out as holes. NaN when too little is left to compare.
    float PictureOutsideOwnCells(const float* data, Block which = kThumbInput) const
    {
        if (!data || own_.size() != kThumbFloats) return std::numeric_limits<float>::quiet_NaN();
        return EdgeCorrelation(data + BlockOffset(which), data + BlockOffset(kThumbScreen), kThumbW, kThumbH, 1, own_.data());
    }
    void ForgetScreen()
    {
        have_prev_ = false;
        cells_.clear();
        own_.clear();
        own_cells_ = screens_ = interface_n_ = 0;
        interface_ = 0.f;
        bars_screen_ = 2.f;
        run_[unsigned(Trait::Interface)] = 0;
        traits_ &= ~Bit(Trait::Interface);
        probation_ &= ~Bit(Trait::Interface);
        last_.value[unsigned(Trait::Interface)] = -1.f;
    }
    const KindNumbers& Last() const { return last_; }
    uint32_t Windows() const { return windows_; }
    // Another swap chain or another game picture: nothing is carried over.
    void Reset() { *this = {}; }
    // Start with earlier traits until a measured window rules them out or
    // three supporting windows confirm them here.
    void Seed(uint32_t traits) { if (!windows_) probation_ = traits_ = traits & ((1u << kTraits) - 1u); }

    // `traits="dark,rush"` (or "ordinary") and the numbers behind them, for the status log.
    int Format(char* out, size_t size) const
    {
        char names[96]; int at = 0; names[0] = 0;
        for (unsigned t = 0; t < kTraits; ++t)
            if (traits_ & (1u << t)) at += std::snprintf(names + at, sizeof names - size_t(at), "%s%s", at ? "," : "", TraitName(t));
        const auto& v = last_.value;
        return std::snprintf(out, size,
            "traits=\"%s\" windows=%u samples=%u dark=%.2f low_texture=%.2f interface=%.2f bars_screen=%.2f bars_picture=%.2f rush=%.2f motion_px=%.1f size_moves=%.1f unexplained=%.2f screen_own_cells=%.2f",
            at ? names : "ordinary", windows_, last_.samples, v[0], v[1], v[2], last_.bars_screen, last_.bars_picture, v[4], last_.motion_px, v[5], v[6],
            float(own_cells_) / float(kThumbFloats));
    }

private:
    // No edge to the right or below (the same measure as low texture).
    static bool Flat(const float* t, uint32_t i)
    {
        const uint32_t x = i % kThumbW, y = i / kThumbW;
        const float right = x + 1 < kThumbW ? std::fabs(t[i + 1] - t[i]) : 0.f;
        const float below = y + 1 < kThumbH ? std::fabs(t[i + kThumbW] - t[i]) : 0.f;
        return right + below < kEdge;
    }
    // Share of the thumbnail's rows and columns that belong to near-black bands running in from an edge.
    static float Bands(const float* t)
    {
        auto row_black = [&](uint32_t y) { for (uint32_t x = 0; x < kThumbW; ++x) if (t[y * kThumbW + x] >= kNearBlack) return false; return true; };
        auto col_black = [&](uint32_t x) { for (uint32_t y = 0; y < kThumbH; ++y) if (t[y * kThumbW + x] >= kNearBlack) return false; return true; };
        uint32_t top = 0, bottom = 0, left = 0, right = 0;
        while (top < kThumbH && row_black(top)) ++top;
        if (top == kThumbH) return 0; // a black picture has no bands
        while (row_black(kThumbH - 1 - bottom)) ++bottom;
        while (left < kThumbW && col_black(left)) ++left;
        while (col_black(kThumbW - 1 - right)) ++right;
        // Bands come in pairs of the same width (top and bottom, or left and right); one dark side is scenery.
        const auto pair = [](uint32_t a, uint32_t b) { return a && b && (a > b ? a - b : b - a) <= 1 ? a + b : 0u; };
        return (std::max)(float(pair(top, bottom)) / float(kThumbH), float(pair(left, right)) / float(kThumbW));
    }

    KindNumbers n_{}, last_{};
    std::array<float, kTraits> sum_{};
    std::array<unsigned, kTraits> run_{};
    float bars_picture_ = 2.f, bars_screen_ = 2.f, interface_ = 0, unexplained_ = 0; // bars: 2 = no sample yet
    double motion_ = 0;
    uint32_t screens_ = 0, interface_n_ = 0, motion_n_ = 0, rush_ = 0, unexplained_n_ = 0, size_changes_ = 0;
    uint32_t last_w_ = 0, last_h_ = 0, traits_ = 0, probation_ = 0, windows_ = 0;
    std::vector<float> prev_in_, prev_screen_;
    std::vector<uint8_t> cells_, own_; // per screen cell: times kept while the input changed; and the 0/1 map from it
    uint32_t own_cells_ = 0;
    bool have_prev_ = false;
};

} // namespace na::referee
