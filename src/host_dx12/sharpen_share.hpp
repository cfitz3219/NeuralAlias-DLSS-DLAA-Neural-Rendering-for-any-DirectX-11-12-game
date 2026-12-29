// The strength our sharpener runs at: what a game's own TAA did in the place DLAA's picture took (core/taa_sharpness.hpp),
// and the player's slider on top. Slider 0 is the game's own sharpness, 100 is the full strength.
#pragma once
#include "settings.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace na::sharpness {
inline constexpr uint32_t kUnknown = UINT32_MAX;
inline std::atomic<uint32_t> g_base{0};        // 0: no TAA of the game is replaced, or it does not sharpen
inline std::atomic<bool> g_listen{false};      // the game's own TAA is being measured: DLAA's picture is only looked at, unsharpened
inline std::atomic<uint32_t> g_used{kUnknown}; // of the picture DLAA last made, for that measurement
inline std::atomic<uint64_t> g_doubt{0};       // counts pictures handed over that say nothing: no DLSS, a new history, not sharpened
inline void Doubt() { g_doubt.fetch_add(1, std::memory_order_relaxed); }

struct Strength {
    uint32_t total = 0;
    uint32_t color = 0; // of the colour lift that comes with the slider: the game's TAA has none
};
inline Strength Of(uint32_t slider, bool reduced = false)
{
    const uint32_t set = settings::SharpenStrength(slider, reduced);
    if (reduced) return {set, set};
    if (g_listen.load(std::memory_order_relaxed)) return {};
    const uint32_t base = (std::min)(g_base.load(std::memory_order_relaxed), settings::kMaxSharpenStrength);
    return {base + (set * (settings::kMaxSharpenStrength - base) + settings::kMaxSharpenStrength / 2) / settings::kMaxSharpenStrength, set};
}
} // namespace na::sharpness
