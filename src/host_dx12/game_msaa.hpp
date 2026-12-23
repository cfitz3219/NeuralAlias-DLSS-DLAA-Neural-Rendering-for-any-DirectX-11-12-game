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
#include "host_dx12/diag/event_log.hpp"
#include <windows.h>

#include <atomic>
#include <cstdint>

namespace na::game_msaa {

inline constexpr const char* kRefusal = "NeuralAlias cannot run DLAA on top of in-game anti-aliasing. Please disable all in-game AA.";
inline constexpr const char* kSwitching = "Turning off the game's own MSAA.";
inline constexpr const char* kGivenBack = "No anti-aliased picture could be delivered here, so the game's own MSAA is back on.";

namespace detail {
inline std::atomic<uint64_t> scene{0};      // width << 32 | height of the multisampled scene, 0: the scene is plain
inline std::atomic<bool> allowed{false};    // DLAA is on, the menu switch too, and pictures arrive (Allow)
inline std::atomic<bool> given_back{false}; // no picture arrived: the game keeps its MSAA for now
inline std::atomic<uint64_t> delivered_at{0}; // when an anti-aliased picture was last handed over (ms)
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
// The hand-over: this frame's anti-aliased picture was delivered.
inline void Delivered() { detail::delivered_at.store(GetTickCount64(), std::memory_order_relaxed); }

// Every present, from its one thread. `on`: DLAA is switched on and so is the menu switch.
// The game's MSAA is taken away only for a picture that replaces it. Whether one can be delivered shows only once
// the samples are centred, so it is tried: when none arrives in ten seconds of such frames (a first start of DLSS
// takes about three), the game gets its MSAA back. Three more tries follow, further and further apart; switching
// off and on, or a scene of another size, starts afresh.
inline void Allow(bool on)
{
    static uint64_t since = 0, retry_at = 0, scene = 0;
    static unsigned tries = 0;
    constexpr uint64_t kPatience = 10000;
    constexpr uint64_t kPause[] = {30000, 120000, 600000};
    const uint64_t now = GetTickCount64(), scene_now = detail::scene.load(std::memory_order_relaxed);
    if (!on || (scene_now && scene_now != scene)) {
        if (scene_now) scene = scene_now;
        since = retry_at = 0;
        tries = 0;
        detail::given_back.store(false, std::memory_order_relaxed);
    }
    if (detail::given_back.load(std::memory_order_relaxed) && retry_at && now >= retry_at) {
        since = 0;
        detail::given_back.store(false, std::memory_order_relaxed);
    }
    const bool allow = on && !detail::given_back.load(std::memory_order_relaxed);
    detail::allowed.store(allow, std::memory_order_relaxed);
    if (!allow || !InForce()) { since = 0; return; }
    if (!since) since = now;
    const uint64_t delivered = detail::delivered_at.load(std::memory_order_relaxed);
    if (delivered >= since) { since = delivered; tries = 0; }
    if (now - since < kPatience) return;
    retry_at = tries < 3 ? now + kPause[tries] : 0;
    ++tries;
    detail::given_back.store(true, std::memory_order_relaxed);
    detail::allowed.store(false, std::memory_order_relaxed);
    na::eventlog::Emit("game_msaa", "given_back=1 try=%u no anti-aliased picture was delivered in %llu s with the game's MSAA turned off: it is back on", tries,
                       static_cast<unsigned long long>(kPatience / 1000));
}

// What the player is told while a multisampled scene cannot be used.
inline const char* Why()
{
    return Working() ? kSwitching : detail::given_back.load(std::memory_order_relaxed) ? kGivenBack : kRefusal;
}

} // namespace na::game_msaa
