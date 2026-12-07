#pragma once

#include <cstdint>

namespace na::presentation {

// A small viewport within a large allocation is common for an inset. This
// evidence only orders competing scenes. Unknown or stand-alone regions remain eligible.
enum class RasterExtent { Unknown, Compact, Broad };
constexpr RasterExtent CompareRasterExtent(float width, float height, uint32_t target_w, uint32_t target_h)
{
    if (!target_w || !target_h || !(width >= 1.f && height >= 1.f) ||
        width > static_cast<float>(target_w) + 2.f || height > static_cast<float>(target_h) + 2.f)
        return RasterExtent::Unknown;
    if (width * 2.f < static_cast<float>(target_w) && height * 2.f < static_cast<float>(target_h))
        return RasterExtent::Compact;
    if (width * 2.f >= static_cast<float>(target_w) && height * 2.f >= static_cast<float>(target_h))
        return RasterExtent::Broad;
    return RasterExtent::Unknown;
}

// A native picture fills one display axis, with the remaining pixels used as bars.
// This only qualifies a candidate. Its placement still needs screen evidence.
constexpr bool CenteredNativeRegion(uint32_t w, uint32_t h, uint32_t screen_w, uint32_t screen_h)
{
    if (!w || !h || w > screen_w || h > screen_h || (w == screen_w && h == screen_h)) return false;
    return (w == screen_w && uint64_t(h) * 2 >= screen_h) ||
           (h == screen_h && uint64_t(w) * 2 >= screen_w);
}

} // namespace na::presentation
