// VARIANT: dlss/auto-exposure-held-down-for-bright-lights
// DLSS's own automatic exposure, turned down while the scene holds lights far too bright for it.
//
// Why: DLSS works its exposure out from the picture's average (0.2195 / log-average brightness, measured on three games).
// In a dark room with bright lamps that lifts the lamps to hundreds of times middle grey, and models J and K then break
// their smooth light into blocks that change on every picture: a flicker the game's own picture does not have.
//
// How: the picture DLSS is given is measured on the graphics card, read back when that picture is done, and DLSS's own
// exposure is multiplied (its Exposure.Scale) so that the brightest thousandth of the picture stays where the model is
// steady. A scene without such lights keeps a multiplier of exactly 1: DLSS is told what it was told before. When anything
// of this fails the multiplier is 1 too.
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
constexpr float kBrightShare = 0.001f;     // the brightest part looked at: smaller glints do not move the picture's exposure
constexpr float kSteadyUpTo = 24.f;        // exposed brightness the models still hold steady (Battlefield 4's lamp: good at 27, bad from 85)
constexpr float kLowestScale = 1.f / 256.f;

struct Measured { bool valid = false; float log_average = 0, bright = 0; };

inline Measured Read(const uint32_t* bins)
{
    uint64_t n = 0;
    double stops = 0;
    for (uint32_t i = 0; i < kBins; ++i) {
        n += bins[i];
        stops += double(bins[i]) * (kLowestStop + (i + 0.5) / kBinsPerStop);
    }
    Measured m;
    if (n < 1000) return m; // hardly a picture
    m.log_average = static_cast<float>(std::exp2(stops / double(n)));
    double above = double(n) * kBrightShare;
    for (uint32_t i = kBins; i-- > 0;) {
        if (double(bins[i]) < above) { above -= bins[i]; continue; }
        if (!bins[i]) continue;
        m.bright = static_cast<float>(std::exp2(kLowestStop + (i + 1 - above / bins[i]) / kBinsPerStop));
        break;
    }
    m.valid = true;
    return m;
}

// What DLSS's own exposure is to be multiplied by for this picture. 1 = left alone.
inline float ScaleFor(const Measured& m)
{
    if (!m.valid || !(m.log_average > 0) || !(m.bright > 0)) return 1.f;
    const float shown = m.bright * kMiddleGrey / m.log_average;
    return shown <= kSteadyUpTo ? 1.f : (std::max)(kSteadyUpTo / shown, kLowestScale);
}

// One view's multiplier over time: down quickly when a light comes into view, up again slowly, at once after DLSS's
// history started over (nothing on screen to keep steady).
struct Follow {
    float scale = 1.f;
    uint64_t last_ms = 0;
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
        if (jump_at && picture >= jump_at) { scale = target; jump_at = 0; return; }
        const double k = 1.0 - std::exp(-(std::min)(dt, 250.0) / (target < scale ? 60.0 : 500.0));
        const double from = std::log2(double(scale)), to = std::log2(double(target));
        // The last hundredth of a stop is not worth a crawl, and 1 has to be exactly 1 again.
        scale = std::fabs(to - from) < 0.01 ? target : static_cast<float>(std::exp2(from + (to - from) * k));
    }
};

// ---- the measuring pass --------------------------------------------------------------------------
constexpr uint32_t kSlots = 32; // one for every evaluation the backend tracks: a slot is free again when its evaluation is

// Records the measurement of `color`'s top left w x h into `slot`. The picture is only read, in the shader-resource state
// DLSS needs it in. Changes the list's compute state and descriptor heaps, as DLSS does: recorded before it. False: nothing
// recorded. The caller serializes all calls (the backend's lock).
bool Record(ID3D12GraphicsCommandList* list, ID3D12Resource* color, uint32_t w, uint32_t h, uint32_t slot);
// The result of `slot`, once the graphics card is done with the list it was recorded on.
Measured Result(uint32_t slot);
// The device goes away or the backend stops (nothing of it is on the graphics card any more).
void Release();
} // namespace na::dlss::scene_exposure
