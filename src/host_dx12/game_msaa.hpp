// VARIANT: referee/centred-samples
// The game's own multisampling (MSAA), switched off while NeuralAlias does the anti-aliasing.
//
// A multisampled picture differs from a plain one only because its samples sit at different places inside the
// pixel. While this is on, every sample of the scene's pictures is placed at the pixel centre: all of them then
// hold the same colour and depth, equal to the picture the game would draw with its anti-aliasing off, so any
// resolve the game does afterwards returns that picture. No texture or pipeline of the game's is replaced, and
// it can change at any frame without a restart.
//
// DX12: ID3D12GraphicsCommandList1::SetSamplePositions (observe/producers.cpp).
// DX11: NvAPI_D3D11_CreateRasterizerState on NVIDIA cards (native11/centred_samples.cpp): plain Direct3D 11 has no such call.
// On every other card: one sample is drawn and copied into the others (VARIANT: referee/one-sample, same file).
//
// Who does what: the hand-over tells the scene's size and sample count (SceneIs); the draw side centres the
// targets of that size (Wanted) and says it did (NoteCentred); the hand-over goes ahead while that holds (InForce).
// Pictures of any other size keep the game's own samples.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>

namespace na::game_msaa {

inline constexpr const char* kRefusal = "NeuralAlias cannot run DLAA on top of in-game anti-aliasing. Please disable all in-game AA.";
inline constexpr const char* kSwitching = "Turning off the game's own MSAA.";

namespace detail {
inline std::atomic<uint64_t> scene{0};      // width << 32 | height of the multisampled scene, 0: the scene is plain
inline std::atomic<bool> allowed{false};    // DLAA runs and the menu switch is on
inline std::atomic<bool> ever{false};       // a multisampled scene was met: the draw side looks from now on
inline std::atomic<bool> impossible{false}; // this card or driver cannot place samples
inline std::atomic<uint64_t> centred_at{0}; // when a scene target was last given centred samples (ms)
inline uint64_t Pack(uint32_t w, uint32_t h) { return (uint64_t(w) << 32) | h; }
} // namespace detail

// The hand-over: the chosen scene's size and samples per pixel (1: plain).
inline void SceneIs(uint32_t w, uint32_t h, uint32_t samples)
{
    const uint64_t now = samples > 1 ? detail::Pack(w, h) : 0;
    if (detail::scene.load(std::memory_order_relaxed) != now) detail::scene.store(now, std::memory_order_release);
    if (now) detail::ever.store(true, std::memory_order_release);
}
inline void Allow(bool on) { detail::allowed.store(on, std::memory_order_relaxed); }
inline void Impossible() { detail::impossible.store(true, std::memory_order_relaxed); }

// Looked at before anything else on the draw side: false in every game without a multisampled scene.
inline bool Ever() { return detail::ever.load(std::memory_order_acquire); }
inline bool Possible() { return !detail::impossible.load(std::memory_order_relaxed); }
inline bool Working() { return detail::allowed.load(std::memory_order_relaxed) && !detail::impossible.load(std::memory_order_relaxed); }
inline bool Wanted(uint32_t w, uint32_t h)
{
    return Working() && w && h && detail::scene.load(std::memory_order_relaxed) == detail::Pack(w, h);
}
inline void NoteCentred() { detail::centred_at.store(GetTickCount64(), std::memory_order_relaxed); }

// The multisampled scene is being drawn with centred samples now.
inline bool InForce()
{
    const uint64_t at = detail::centred_at.load(std::memory_order_relaxed);
    return Working() && at && GetTickCount64() - at < 500;
}
// What the player is told while a multisampled scene cannot be used.
inline const char* Why() { return Working() ? kSwitching : kRefusal; }

} // namespace na::game_msaa
