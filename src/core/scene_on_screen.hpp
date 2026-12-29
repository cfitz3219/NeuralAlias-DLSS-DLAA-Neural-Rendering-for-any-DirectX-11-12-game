#pragma once
// Whether a finished scene and the picture on the screen are the same picture in two sizes.
#include <cstdint>

namespace na::scene_on_screen {
// Both temporal effects consume the same scene. A game can finish
// reconstruction below the swap-chain size and enlarge it before the HUD.
// Allow at most one pixel of rounding on the shorter axis.
inline bool UniformEnlargement(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t w, uint32_t h)
{
    if (!rw || !rh || rw > ow || rh > oh || ow >= w || oh >= h) return false;
    const uint64_t x = uint64_t(ow) * h, y = uint64_t(oh) * w;
    return (x > y ? x - y : y - x) <= (w > h ? w : h);
}

// The other way round: a game drawing above the screen's size (a resolution scale over 100 %) shrinks the finished
// scene to the screen. The same picture, so its depth and motion fit as well once they are brought to the screen's size.
inline bool UniformReduction(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t w, uint32_t h)
{
    if (!rw || !rh || !w || !h || rw > ow || rh > oh || ow <= w || oh <= h) return false;
    const uint64_t x = uint64_t(ow) * h, y = uint64_t(oh) * w;
    return (x > y ? x - y : y - x) <= (ow > oh ? ow : oh); // one pixel of rounding, counted on the larger picture
}
} // namespace na::scene_on_screen
