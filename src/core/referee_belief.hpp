// What the Referee believes about the game in front of it, where every part can read it.
//
// The frame kind (core/referee_kind.hpp) is measured by the one sampler (capture/referee_gpu.cpp). Parts that
// live in other libraries (the native DX11 provider, the HUD-free picture, the presenter) could not read it
// without depending on the sampler's library, so each of them kept judging with fixed marks. This is the
// notice board between them: a few numbers, written by the sampler at the end of each of its windows and read
// by anyone, with no lock and no link dependency. A reader that finds "not measured" keeps its own fixed mark.
//
// The Referee switched off clears the board: no part acts on a belief the Referee is no longer checking.
#pragma once
#include <atomic>
#include <cstdint>

namespace na::referee::belief {

inline std::atomic<uint32_t> g_traits{0};        // core/referee_kind.hpp Bit(Trait)
inline std::atomic<float> g_interface{-1.f};     // share of the screen that stays exactly as it was while the picture
                                                 // under it changes (0..1), last measured window; under 0: not measured

inline void Publish(uint32_t traits, float interface_share)
{
    g_traits.store(traits, std::memory_order_release);
    if (interface_share >= 0.f) g_interface.store(interface_share, std::memory_order_release); // a window that could not measure it keeps the last one
}
inline void Clear()
{
    g_traits.store(0, std::memory_order_release);
    g_interface.store(-1.f, std::memory_order_release);
}
inline uint32_t Traits() { return g_traits.load(std::memory_order_acquire); }
inline float InterfaceShare() { return g_interface.load(std::memory_order_acquire); }

} // namespace na::referee::belief
