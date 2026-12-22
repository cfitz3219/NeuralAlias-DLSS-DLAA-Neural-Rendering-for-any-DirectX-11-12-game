// Is Windows enlarging the game's window? A program that does not say it understands display scaling is told a
// smaller screen (3440x1440 at 125 % becomes 2752x1152), and Windows stretches its finished picture afterwards.
// Pure rules, no Windows calls: overlay/window_stretch.cpp measures and acts.
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>

namespace na::stretch {

struct Measured {
    bool handles_scaling = true; // what Windows says about the game's window
    uint32_t monitor_dpi = 96;   // of the screen the window is on
    uint32_t window_dpi = 96;    // the scaling the window is drawn for
    uint32_t real_w = 0;         // the window's width in screen pixels
    uint32_t told_w = 0;         // the same width as the game is told
    uint32_t picture_w = 0;      // the picture the game shows
    uint32_t client_w = 0;       // the inside of the window as the game is told
};
constexpr bool operator==(const Measured& a, const Measured& b)
{
    return a.handles_scaling == b.handles_scaling && a.monitor_dpi == b.monitor_dpi && a.window_dpi == b.window_dpi && a.real_w == b.real_w &&
           a.told_w == b.told_w && a.picture_w == b.picture_w && a.client_w == b.client_w;
}

// All must agree: Windows says so, the screen is scaled above what the window is drawn for, the window really is larger
// than the game is told by that amount, and the picture is not larger than the window the game is told.
constexpr bool Stretched(const Measured& m)
{
    if (m.handles_scaling || !m.window_dpi || !m.told_w || !m.picture_w || !m.client_w || m.monitor_dpi <= m.window_dpi) return false;
    const uint64_t expected = uint64_t(m.told_w) * m.monitor_dpi, real = uint64_t(m.real_w) * m.window_dpi;
    const uint64_t off = expected > real ? expected - real : real - expected;
    return off * 50 <= expected && uint64_t(m.picture_w) * 50 <= uint64_t(m.client_w) * 51; // both within 2 %
}
static_assert(Stretched({false, 120, 96, 3440, 2752, 2752, 2752}));
static_assert(Stretched({false, 144, 96, 3840, 2560, 1920, 2560}));  // a lower resolution picked in the game as well
static_assert(!Stretched({true, 120, 96, 3440, 2752, 2752, 2752}));  // the game handles scaling
static_assert(!Stretched({false, 96, 96, 3440, 3440, 2294, 3440}));  // a small picture on an unscaled screen
static_assert(!Stretched({false, 120, 96, 3440, 3440, 3440, 3440})); // the window is not enlarged
static_assert(!Stretched({false, 120, 96, 3440, 2752, 3440, 2752})); // the picture already has every screen pixel

// Windows' own per-program setting is a list of words: "~ RUNASADMIN HIGHDPIAWARE". HIGHDPIAWARE is what Properties,
// Compatibility, "Override high DPI scaling behavior: Application" writes; the other two are its opposites.
inline std::wstring WithoutScalingWords(const std::wstring& layers)
{
    std::wstring out;
    for (size_t at = 0; at < layers.size();) {
        const size_t begin = layers.find_first_not_of(L' ', at);
        if (begin == std::wstring::npos) break;
        const size_t end = (std::min)(layers.find(L' ', begin), layers.size());
        const std::wstring word = layers.substr(begin, end - begin);
        if (word != L"HIGHDPIAWARE" && word != L"DPIUNAWARE" && word != L"GDIDPISCALING") out += (out.empty() ? L"" : L" ") + word;
        at = end;
    }
    return out == L"~" ? L"" : out;
}
inline std::wstring WithFullSize(const std::wstring& layers)
{
    const std::wstring rest = WithoutScalingWords(layers);
    return rest.empty() ? L"~ HIGHDPIAWARE" : rest + L" HIGHDPIAWARE";
}
inline bool HasFullSize(const std::wstring& layers) { return (L' ' + layers + L' ').find(L" HIGHDPIAWARE ") != std::wstring::npos; }

// Taking the setting back: exactly what was there before when nobody touched it since, else only our word goes.
inline std::wstring TakenBack(const std::wstring& now, const std::wstring& wrote, const std::wstring& before)
{
    return now == wrote ? before : HasFullSize(now) ? WithoutScalingWords(now) : now;
}

} // namespace na::stretch
