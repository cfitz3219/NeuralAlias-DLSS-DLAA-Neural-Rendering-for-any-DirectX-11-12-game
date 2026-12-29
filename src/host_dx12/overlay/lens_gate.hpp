// Loupe and Split screen: which presented frames may be kept as the Before picture (the game without NeuralAlias, at its
// own full size) and as the After picture (the level the player chose, settled). Pure rules, the same for DX11 and DX12;
// overlay.cpp feeds them.
#pragma once
#include "core/fold_shading.hpp"
#include <cstdint>

namespace na::looking_glass::gate {

constexpr uint64_t kPatienceMs = 5000; // then what the player is really shown counts, although it is not the level asked for
constexpr uint64_t kWaitMs = 15000;    // given up after this
constexpr uint32_t kBeforeFrames = 4, kAfterFramesLeast = 8;

// The game draws a smaller picture now, and switching NeuralAlias off for a moment does not bring its full size back: no
// true Before picture exists. A route that is only available, or is at full size, is no obstacle.
struct SmallerPicture {
    bool small_level = false; // the smaller window carries the level
    bool older_small = false; // the smaller picture without the judge, now drawn small
    bool slider = false;      // the game's settings file is read with another render scale
    double slider_fraction = 1.0;
    bool native = false;      // the game's own scale function is driven
    double native_fraction = 1.0;
    bool window_test = false;
    double window_fraction = 1.0;
};
constexpr bool FullSizeOutOfReach(const SmallerPicture& f)
{
    return f.small_level || f.older_small || (f.slider && f.slider_fraction > 0.0 && f.slider_fraction < 1.0) ||
           (f.native && f.native_fraction < 1.0) || (f.window_test && f.window_fraction < 1.0);
}

// Before: scaled = this Present enlarged a smaller picture; asked_small = the game's buffers still have a size of ours.
constexpr bool FullSize(bool scaled, bool asked_small) { return !scaled && !asked_small; }

struct After {
    bool scaled = false;       // this Present enlarged a smaller picture
    bool submitted = false;    // DLAA or the Fold ran inside this frame
    uint32_t asked = 0, shown = 0; // levels: 0 DLAA, 1 Quality, 2 Performance
    uint64_t waited_ms = 0;
};
constexpr bool LevelOnScreen(const After& a)
{
    if (a.scaled) return false; // on its way back to full size
    return a.submitted && (a.shown == a.asked || a.waited_ms >= kPatienceMs);
}
// Two rounds of the level's sample positions: with fewer, After would show a picture still gathering its detail.
constexpr uint32_t AfterFrames(uint32_t level, uint64_t waited_ms)
{
    const uint32_t full = 2 * na::fold::JitterCycle(level);
    return waited_ms >= kPatienceMs || full < kAfterFramesLeast ? kAfterFramesLeast : full;
}

} // namespace na::looking_glass::gate
