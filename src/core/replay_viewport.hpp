#pragma once
// Whether draw replay can place a draw's positions on the picture: the pass that turns them into motion
// (host_dx12/j2/replay_motion.cpp) draws every one over the whole picture, at the draw's own depth range.
// One rule for both APIs, and each answer has a name of its own in the log: a game whose every draw is refused shows why
// (2026-12-24: 6.4 million draws refused for "viewport" in one game's log, with nothing to tell which part of it).
#include <cstdint>

namespace na::replay {

enum class ViewportUse : uint8_t { Whole, None, Offset, DepthRange, Size };

// Of several viewports the first counts: only a geometry stage chooses another, and a draw with one is not replayed.
// (A vertex shader may choose too on some cards; the pass keeps only the pixels where the draw is at the scene's depth.)
constexpr ViewportUse ViewportUseOf(uint32_t viewports, float x, float y, float w, float h, float near_z, float far_z)
{
    if (!viewports) return ViewportUse::None;
    if (x != 0.f || y != 0.f) return ViewportUse::Offset;
    // Any part of 0 to 1: engines that draw what the player holds in a slice of its own nearest the eye give the world the rest.
    if (!(near_z >= 0.f && near_z < far_z && far_z <= 1.f)) return ViewportUse::DepthRange;
    if (!(w > 0.f && w <= 16384.f && h > 0.f && h <= 16384.f) || static_cast<float>(static_cast<uint32_t>(w)) != w ||
        static_cast<float>(static_cast<uint32_t>(h)) != h) return ViewportUse::Size;
    return ViewportUse::Whole;
}

} // namespace na::replay
