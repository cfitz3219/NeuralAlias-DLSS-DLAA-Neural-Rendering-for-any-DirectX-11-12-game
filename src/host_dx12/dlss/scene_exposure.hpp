// VARIANT: dlss/auto-exposure-held-down-for-bright-lights
// DLSS's own automatic exposure, turned down while the scene holds lights far too bright for it.
//
// Why: DLSS works its exposure out from the picture's average (0.2195 / log-average brightness, measured on three games).
// In a dark room with bright lamps that lifts the lamps to hundreds of times middle grey, and models J and K then break
// their smooth light into blocks that change on every picture: a flicker the game's own picture does not have.
//
// Smooth light is what breaks. Daylight holds glints and textured surfaces as bright as that, and DLSS calms those well.
//
// How: the picture DLSS is given is measured on the graphics card and read back when that picture is done. Where enough
// smooth light lies in the band that breaks, DLSS's own exposure is multiplied (its Exposure.Scale) so that this light comes
// down to where the model is steady. DLSS is told the same number as Pre-Exposure: it then carries its history over, and
// the rest of the picture does not change its brightness while the number moves (without it a dark room pumped by 18 %).
// A scene without such lights keeps a multiplier of exactly 1: DLSS is told what it was told before. When anything of
// this fails the multiplier is 1 too.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace na::dlss::scene_exposure {
// ---- the rule (no graphics card needed: tests/unit/scene_exposure_test.cpp) ----------------------
constexpr uint32_t kBins = 160;            // quarter stops
constexpr float kLowestStop = -20.f;       // about 1e-6: black
constexpr float kBinsPerStop = 4.f;
constexpr float kMiddleGrey = 0.2195f;     // 0.18 / (1 - 0.18), NVIDIA's guide 3.9
// Exposed brightness (times DLSS's own exposure) of smooth light. Measured on Battlefield 4's lamp with model K: 0.7 %
// flicker at 60, 2 % at 170, 10 % at 340, 12 % at 830, calm again above 1700, where the model shows plain white.
// Not lower than needed: the lower, the brighter the first pixel beside a light and the specks behind a moving one.
constexpr float kSteady = 60.f;
constexpr float kBreaksFrom = 120.f, kBreaksFully = 240.f, kWhiteFrom = 1100.f, kWhiteFully = 1600.f;
// Share of the picture such light has to cover: from here on it counts, from there on fully (1000 and 3000 pixels at
// 3440x1440). Between the two the multiplier comes in gradually, so a light at the edge of the rule does not switch it.
constexpr float kShareFrom = 0.0002f, kShareFully = 0.0006f;
constexpr float kLowestScale = 1.f / 64.f;

struct Measured { bool valid = false; float log_average = 0, share = 0, level = 0; }; // level: exposed brightness of the light that breaks

// 0: steady, 1: breaks.
inline float Breaks(float exposed)
{
    const auto rise = [](float x, float from, float to) { return (std::min)((std::max)(std::log2(x / from) / std::log2(to / from), 0.f), 1.f); };
    return exposed > 0 ? rise(exposed, kBreaksFrom, kBreaksFully) * (1.f - rise(exposed, kWhiteFrom, kWhiteFully)) : 0.f;
}
inline float MiddleOf(uint32_t bin) { return std::exp2(kLowestStop + (bin + 0.5f) / kBinsPerStop); }

// `all`: every sample; `smooth`: those whose surroundings are as bright as they are.
inline Measured Read(const uint32_t* all, const uint32_t* smooth)
{
    uint64_t n = 0;
    double stops = 0;
    for (uint32_t i = 0; i < kBins; ++i) {
        n += all[i];
        stops += double(all[i]) * (kLowestStop + (i + 0.5) / kBinsPerStop);
    }
    Measured m;
    if (n < 1000) return m; // hardly a picture
    m.valid = true;
    m.log_average = static_cast<float>(std::exp2(stops / double(n)));
    const float exposure = kMiddleGrey / m.log_average;
    double weight = 0, sum = 0;
    for (uint32_t i = 0; i < kBins; ++i) {
        if (!smooth[i]) continue;
        const float exposed = MiddleOf(i) * exposure;
        const double w = double(smooth[i]) * Breaks(exposed);
        weight += w;
        sum += w * exposed;
    }
    m.share = static_cast<float>(weight / double(n));
    m.level = weight > 0 ? static_cast<float>(sum / weight) : 0.f;
    return m;
}

// What DLSS's own exposure is to be multiplied by for this picture. 1 = left alone.
inline float ScaleFor(const Measured& m)
{
    if (!m.valid || m.share <= kShareFrom || m.level <= kSteady) return 1.f;
    const float much = (std::min)((m.share - kShareFrom) / (kShareFully - kShareFrom), 1.f);
    return (std::max)(std::exp2(much * std::log2(kSteady / m.level)), kLowestScale);
}
// Samples darker than this cannot be light that breaks: the pass does not look around them.
inline float LitFrom(const Measured& m) { return m.valid ? 0.5f * kBreaksFrom * m.log_average / kMiddleGrey : 0.f; }

// One view's multiplier over time: down in a third of a second when a light comes into view, up again slowly and only
// when no such light was there for two seconds (a blinking lamp would swing it; a dark scene loses nothing meanwhile), at once
// after DLSS's history started over (no history to carry over). It never leaps while a history runs: a leap is seen.
struct Follow {
    static constexpr uint64_t kHoldMs = 2000;
    float scale = 1.f;
    uint64_t last_ms = 0, needed_ms = 0; // needed_ms: when a picture last asked for a multiplier this low
    uint64_t newest = 0;   // number of the newest picture taken in
    uint64_t jump_at = 1;  // the first measurement of this picture or a later one is taken at once

    void Restarted(uint64_t picture) { jump_at = picture; }
    // `picture`: rising number of the measured picture. Measurements can come in out of order; an older one is dropped.
    void Take(float target, uint64_t picture, uint64_t now_ms)
    {
        if (picture <= newest) return;
        newest = picture;
        const double dt = last_ms && now_ms > last_ms ? double(now_ms - last_ms) : 0.0;
        last_ms = now_ms;
        if (target < 1.f && target <= scale * 1.05f) needed_ms = now_ms;
        if (jump_at && picture >= jump_at) { scale = target; jump_at = 0; return; }
        if (target > scale && needed_ms && now_ms - needed_ms < kHoldMs) return;
        const double k = 1.0 - std::exp(-(std::min)(dt, 50.0) / (target < scale ? 180.0 : 500.0));
        const double from = std::log2(double(scale)), to = std::log2(double(target));
        // The last hundredth of a stop is not worth a crawl, and 1 has to be exactly 1 again.
        scale = std::fabs(to - from) < 0.01 ? target : static_cast<float>(std::exp2(from + (to - from) * k));
    }
};

// ---- the measuring pass --------------------------------------------------------------------------
constexpr uint32_t kSlots = 32; // one for every evaluation the backend tracks: a slot is free again when its evaluation is

// Records the measurement of `color`'s top left w x h into `slot`. The picture is only read, in the shader-resource state
// DLSS needs it in. `lit_from`: LitFrom of the view's last measurement. Changes the list's compute state and descriptor heaps, as DLSS does: recorded before it. False: nothing
// recorded. The caller serializes all calls (the backend's lock).
bool Record(ID3D12GraphicsCommandList* list, ID3D12Resource* color, uint32_t w, uint32_t h, uint32_t slot, float lit_from);
// The result of `slot`, once the graphics card is done with the list it was recorded on.
Measured Result(uint32_t slot);
// The device goes away or the backend stops (nothing of it is on the graphics card any more).
void Release();
} // namespace na::dlss::scene_exposure
