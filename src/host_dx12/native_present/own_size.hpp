// A smaller resolution the player picked in the game's own fullscreen settings. Many games insist there on the size saved in
// their settings: told a smaller screen they ask for the full one again, and no level can make them draw less. Picked in the
// game itself, that size is one nothing fights over. NeuralAlias only makes the real screen picture as large as the monitor
// and fills it through DLSS. The game is told the same as without it, to the last number: the size it chose, everywhere.
// Pure arithmetic, no Windows calls, the same for DX11 and DX12.
#pragma once
#include "host_dx12/native_present/told_size.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace na::native_present::own {
using told::Extent;

constexpr double kLeastShare = 1.0 / 3.0;  // the most DLSS enlarges
constexpr double kOtherShape = 0.02;       // 2560x1080 on a 3440x1440 screen is 0.8 % off its shape: nobody sees that

// The picture may be enlarged to the screen: smaller both ways, not too small, and of the screen's shape. Another shape
// (1920x1080 on an ultrawide screen) is left to Windows, as without NeuralAlias.
inline bool Fills(Extent picture, Extent screen)
{
    if (!told::Valid(picture) || !told::Valid(screen) || picture.w >= screen.w || picture.h >= screen.h) return false;
    const double x = double(picture.w) / screen.w, y = double(picture.h) / screen.h;
    return x >= kLeastShare - 0.002 && y >= kLeastShare - 0.002 && std::abs(x / y - 1.0) <= kOtherShape;
}

// A level's size of a screen. Even numbers: many games round their picture to one, and a game told 2293 drew 2294 and was
// taken for one that does not follow (2026-12-20). The whole screen when that would not be smaller.
inline Extent LevelOf(Extent screen, double share)
{
    if (!(share < 1.0) || !told::Valid(screen)) return screen;
    const auto even = [share](uint32_t v) { return (std::max)(2u, 2 * static_cast<uint32_t>(std::lround(v * share / 2))); };
    const Extent r{even(screen.w), even(screen.h)};
    return r.w >= screen.w || r.h >= screen.h ? screen : r;
}

// A display's list of modes with a smaller size added, in every variant (refresh rate, scaling) the screen's own size has,
// where a list sorted by size has its place. Nothing changes when the display has that size itself.
template <class Mode>
void AddSize(std::vector<Mode>& modes, Extent screen, Extent size)
{
    std::vector<Mode> added;
    for (const Mode& m : modes) {
        if (m.Width == size.w && m.Height == size.h) return;
        if (m.Width != screen.w || m.Height != screen.h) continue;
        added.push_back(m);
        added.back().Width = size.w;
        added.back().Height = size.h;
    }
    const auto larger = std::find_if(modes.begin(), modes.end(), [&](const Mode& m) {
        return m.Width > size.w || (m.Width == size.w && m.Height > size.h);
    });
    modes.insert(larger, added.begin(), added.end());
}

// While the game draws its own size but no frame of it was upscaled for this long in play, enlarging gives nothing over
// Windows' own stretching and costs the anti-aliasing DLAA would give: the screen's picture gets the game's size again.
struct Unused {
    static constexpr uint64_t kGiveUpMs = 5000, kGapMs = 250, kStartingMs = 30000;
    uint64_t at = 0, idle_ms = 0, starting_ms = 0;
    // Once per Present. True: give up.
    bool Note(uint64_t now, bool filling, bool upscaled, bool playing, bool starting)
    {
        const uint64_t passed = at && now > at && now - at <= kGapMs ? now - at : 0;
        at = now;
        if (!filling) { *this = {}; return false; }
        if (upscaled) { idle_ms = starting_ms = 0; return false; }
        if (!playing) return false;
        if (starting && starting_ms < kStartingMs) { starting_ms += passed; return false; }
        idle_ms += passed;
        return idle_ms >= kGiveUpMs;
    }
};
} // namespace na::native_present::own
