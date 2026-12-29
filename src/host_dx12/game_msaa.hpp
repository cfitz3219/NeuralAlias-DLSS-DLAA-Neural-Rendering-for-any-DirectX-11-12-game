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
inline std::atomic<uint32_t> scene_samples{0}; // selected scene only, never swap-chain or incidental target samples
inline std::atomic<uint64_t> observed_frame{0};
inline std::atomic<uint64_t> epoch{1}, accepted{0};
inline std::atomic<bool> retry{false};
inline std::atomic<bool> ever{false};       // a multisampled scene was met: the draw side looks from now on
inline std::atomic<bool> impossible{false}; // this card or driver cannot place samples in the scene `impossible_in`
inline std::atomic<uint64_t> impossible_in{0};
// The last time a scene target was given centred samples: the scene it was (as `scene`), its samples, and the frame.
inline std::atomic<uint64_t> centred_scene{0}, centred_frame{0};
inline std::atomic<uint32_t> centred_samples{0};
inline std::atomic<uint64_t> frame{2};          // presents, counted by Allow
inline std::atomic<bool> not_written{false};    // the last finished picture did not reach the game's scene
inline std::atomic<uint64_t> loading_at{0};     // the last frame left as the game drew it because DLSS is still loading
inline uint64_t Pack(uint32_t w, uint32_t h) { return (uint64_t(w) << 32) | h; }
} // namespace detail

// The hand-over: the chosen scene's size and samples per pixel (1: plain).
inline void SceneIs(uint32_t w, uint32_t h, uint32_t samples)
{
    const uint64_t now = samples > 1 ? detail::Pack(w, h) : 0;
    if (detail::scene.load(std::memory_order_relaxed) != now ||
        (now && detail::scene_samples.load(std::memory_order_relaxed) != samples)) {
        detail::epoch.fetch_add(1, std::memory_order_relaxed);
        detail::scene.store(now, std::memory_order_release);
    }
    // Said for one scene and its samples (a card may place 4 samples and not 16): another one is asked anew.
    if (now && detail::impossible.load(std::memory_order_relaxed) && detail::impossible_in.load(std::memory_order_relaxed) != (now ^ (uint64_t(samples) << 56)))
        detail::impossible.store(false, std::memory_order_relaxed);
    if (now) detail::ever.store(true, std::memory_order_release);
    if (detail::ever.load(std::memory_order_relaxed)) {
        detail::scene_samples.store(samples, std::memory_order_relaxed);
        detail::observed_frame.store(detail::frame.load(std::memory_order_relaxed), std::memory_order_release);
    }
}
// Ever is sticky for discovery. A notice needs a live scene. Allow can precede or follow scene selection.
inline uint32_t RecentSamples()
{
    const auto at = detail::observed_frame.load(std::memory_order_acquire);
    return at && detail::frame.load(std::memory_order_relaxed) - at <= 2 ? detail::scene_samples.load() : 0;
}
inline bool GivenBack() { return detail::given_back.load(std::memory_order_relaxed); }
inline void NewChoice()
{
    detail::epoch.fetch_add(1, std::memory_order_relaxed);
    detail::retry.store(true, std::memory_order_release);
}
inline void Impossible()
{
    detail::impossible_in.store(detail::scene.load(std::memory_order_relaxed) ^ (uint64_t(detail::scene_samples.load(std::memory_order_relaxed)) << 56), std::memory_order_relaxed);
    detail::impossible.store(true, std::memory_order_relaxed);
}

// Looked at before anything else on the draw side: false in every game without a multisampled scene.
inline bool Ever() { return detail::ever.load(std::memory_order_acquire); }
inline bool Possible() { return !detail::impossible.load(std::memory_order_relaxed); }
inline bool Working() { return detail::allowed.load(std::memory_order_relaxed) && !detail::impossible.load(std::memory_order_relaxed); }
inline bool Wanted(uint32_t w, uint32_t h)
{
    return Working() && w && h && detail::scene.load(std::memory_order_relaxed) == detail::Pack(w, h);
}
// The draw side: a target of the chosen scene (Wanted) with `samples` samples was bound under centred samples.
inline void NoteCentred(uint32_t samples)
{
    detail::centred_scene.store(detail::scene.load(std::memory_order_relaxed), std::memory_order_relaxed);
    detail::centred_samples.store(samples, std::memory_order_relaxed);
    detail::centred_frame.store(detail::frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

// The multisampled scene is being drawn with centred samples now: this very scene (a scene of another size, or one
// met after a switch off and on, has to be bound anew first), with these samples when they are given, and within
// the last two presents (lists are recorded while earlier frames are still being presented).
inline bool InForce(uint32_t samples = 0)
{
    const uint64_t scene = detail::scene.load(std::memory_order_relaxed);
    const uint64_t at = detail::centred_frame.load(std::memory_order_relaxed);
    return Working() && scene && at && detail::centred_scene.load(std::memory_order_relaxed) == scene &&
           detail::frame.load(std::memory_order_relaxed) - at <= 2 &&
           (!samples || detail::centred_samples.load(std::memory_order_relaxed) == samples);
}
// A submission alone cannot save the override. Keep its identity through Present, including
// the asynchronous presenter. A failure, plain fallback or an earlier attempt cannot confirm it.
inline uint64_t Submission()
{
    if (!Ever()) return 0;
    const auto epoch = detail::epoch.load(std::memory_order_relaxed);
    const auto samples = RecentSamples();
    return samples == 1 || (samples > 1 && InForce(samples) && !detail::not_written.load()) ? epoch : 0;
}
inline void Presented(uint64_t epoch, bool delivered)
{
    if (epoch && delivered && epoch == detail::epoch.load(std::memory_order_relaxed))
        detail::accepted.store(epoch, std::memory_order_release);
}
inline bool TakeDelivery()
{
    return detail::accepted.exchange(0, std::memory_order_acquire) == detail::epoch.load(std::memory_order_relaxed);
}

// The hand-over: this frame was left as the game drew it while DLSS loads beside the game (dlss::Loading). That says nothing
// about whether a picture can be delivered here: the clocks that count time without one start after it.
inline void StillLoading() { detail::loading_at.store(GetTickCount64(), std::memory_order_relaxed); }
inline bool Loading()
{
    const uint64_t at = detail::loading_at.load(std::memory_order_relaxed);
    return at && GetTickCount64() - at < 500;
}
// The hand-over: this frame's anti-aliased picture was delivered. Not while the finished pictures fail to reach the
// game's scene (WrittenBack): the guard below then gives the game its MSAA back.
inline void Delivered()
{
    if (!detail::not_written.load(std::memory_order_relaxed)) detail::delivered_at.store(GetTickCount64(), std::memory_order_relaxed);
}
// Direct3D 11: the finished picture was, or could not be, written back into every sample of the game's scene.
inline void WrittenBack(bool ok)
{
    detail::not_written.store(!ok, std::memory_order_relaxed);
    detail::delivered_at.store(ok ? GetTickCount64() : 0, std::memory_order_relaxed);
}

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
    detail::frame.fetch_add(1, std::memory_order_relaxed);
    if (!on || (scene_now && scene_now != scene) || detail::retry.load(std::memory_order_acquire)) {
        detail::retry.store(false, std::memory_order_relaxed);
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
    if (!allow) { // what was bound while it was on says nothing about what is drawn once it is on again
        detail::centred_frame.store(0, std::memory_order_relaxed);
        detail::not_written.store(false, std::memory_order_relaxed);
    }
    if (!allow || !InForce()) { since = 0; return; }
    if (!since || Loading()) since = now;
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
