#pragma once
// VARIANT: fg/our-own-screen-sync
// Our own V-Sync, for every game on DX11 and DX12, with or without Frame Generation (the tester 2026-12-11
// 1:56 AM PT: "we should run v sync always unless the game has it's own or it is turned off. if it's turned
// off and THEN someone engages frame gen, v sync turns back on").
//
// Flip-model interval zero lets Windows replace queued pictures with newer
// ones. On a windowed chain, leaving ALLOW_TEARING clear keeps scanout in
// Windows' hands. Do not request a refresh wait per picture or infer a cap
// from the monitor mode. Exclusive and legacy chains lack these semantics.
// The switch is the V-Sync row of the Frame Generation menu, remembered per game (the tester 2026-12-19:
// "Add a V-Sync switch"). On: as above, and fixed Frame Generation holds the game to the screen's ceiling.
// Off: presents carry ALLOW_TEARING on a windowed flip chain that allows it, so output runs free past the
// refresh rate and may tear. Chains we create or see created get the chain flag (hidden from the game) so
// the switch works live in both directions.
//
// Header-only (inline variables) so the native DX11 provider, the overlay and the presenter share one state
// without a link dependency between their libraries.
#include <atomic>
#include <cstdint>
#include <dxgi1_5.h>
#include "host_dx12/diag/event_log.hpp"

namespace na::present {

enum : int { kScreenSyncIdle = 0, kScreenSyncActive, kScreenSyncGameVsync, kScreenSyncSwitchedOff,
             kScreenSyncUnsupported, kScreenSyncFree };

inline bool SupportsLatestFrame(const DXGI_SWAP_CHAIN_DESC& d)
{
    return d.Windowed && (d.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                          d.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
}

inline std::atomic<bool> g_screen_sync{true};
inline std::atomic<int> g_screen_sync_state{kScreenSyncIdle};
inline thread_local int t_screen_sync_depth = 0;

inline bool ScreenSync() { return g_screen_sync.load(std::memory_order_relaxed); }
inline int ScreenSyncState() { return g_screen_sync_state.load(std::memory_order_relaxed); }

inline void SetScreenSync(bool on, const char* why = "in the menu")
{
    if (g_screen_sync.exchange(on, std::memory_order_relaxed) != on)
        na::eventlog::Emit("screen_sync", "our own V-Sync switched %s %s", on ? "on" : "off", why);
}

// Decide once per group, after the veto. Explicit game sync always wins.
// Preserve probes and out-of-band presents, including their original flags.
inline bool ApplyScreenSync(const DXGI_SWAP_CHAIN_DESC& desc, UINT& sync, UINT& flags)
{
    if (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE)) return false;
    const bool can_tear = !sync && SupportsLatestFrame(desc) && (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
    const int state = !ScreenSync() ? (can_tear ? kScreenSyncFree : kScreenSyncSwitchedOff) : sync ? kScreenSyncGameVsync :
                      SupportsLatestFrame(desc) ? kScreenSyncActive : kScreenSyncUnsupported;
    if (g_screen_sync_state.exchange(state, std::memory_order_relaxed) != state)
        na::eventlog::Emit("screen_sync", "%s (game interval %u, windowed %u, effect %u)",
                           state == kScreenSyncActive ? "latest frame, interval zero, tearing flag cleared"
                           : state == kScreenSyncGameVsync ? "game V-Sync takes priority"
                           : state == kScreenSyncUnsupported ? "using game timing on an exclusive or legacy chain"
                           : state == kScreenSyncFree ? "off: running free, tearing allowed"
                           : "off: game timing (this chain cannot tear)", sync, static_cast<unsigned>(desc.Windowed), static_cast<unsigned>(desc.SwapEffect));
    if (state == kScreenSyncFree) flags |= static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    if (state != kScreenSyncActive) return false;
    flags &= ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    return true;
}

// The chain flag that lets V-Sync Off tear. It can only be given at creation and must be repeated at every
// resize, so it is added to every flip chain the system can tear on, marked on the chain itself, hidden
// from the game's own description queries and put back into the game's resize flags.
inline constexpr GUID kTearingOurs = {0x6e1f0c52, 0x3b7a, 0x4c1d, {0x9a, 0x44, 0x1d, 0x70, 0x5e, 0x2b, 0xc3, 0x91}};
inline bool AddTearing(IUnknown* factory, DXGI_SWAP_EFFECT effect, UINT chain_flags)
{
    if (chain_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) return false;
    if (effect != DXGI_SWAP_EFFECT_FLIP_DISCARD && effect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) return false;
    IDXGIFactory5* f5 = nullptr;
    BOOL supported = FALSE;
    if (factory && SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&f5))) && f5) {
        if (FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supported, sizeof supported))) supported = FALSE;
        f5->Release();
    }
    return supported != FALSE;
}
inline void MarkTearingOurs(IDXGISwapChain* chain)
{
    const UINT one = 1;
    if (chain) chain->SetPrivateData(kTearingOurs, sizeof one, &one);
    na::eventlog::Emit("screen_sync", "chain created with the tearing flag added by us (V-Sync Off can run free)");
}
inline bool TearingOurs(IDXGISwapChain* chain)
{
    UINT value = 0, size = sizeof value;
    return chain && SUCCEEDED(chain->GetPrivateData(kTearingOurs, &size, &value)) && value == 1;
}
inline UINT KeepTearing(IDXGISwapChain* chain, UINT resize_flags)
{
    return !(resize_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) && TearingOurs(chain)
        ? resize_flags | static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : resize_flags;
}
inline void HideTearing(IDXGISwapChain* chain, UINT& described_flags)
{
    if ((described_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) && TearingOurs(chain))
        described_flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
}

// Fixed generation produces every requested picture off screen. Admission
// to the flip queue is a separate decision. Never use the monitor's Hz as
// the production clock or write to an occupied back buffer speculatively.
struct LatestFrame {
    static bool Eligible(const DXGI_SWAP_CHAIN_DESC& d, bool fixed, unsigned generated,
                         unsigned sync, unsigned flags, bool capture) {
        return fixed && generated && !capture && !sync && SupportsLatestFrame(d) &&
            !(flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE | DXGI_PRESENT_DO_NOT_WAIT));
    }
    // A slot wait is the display feeding back into the producer. Including
    // it in the next group's spacing would reproduce that wait indefinitely.
    static float Period(float arrival_ms, float work_ms) {
        return work_ms > 0 && work_ms < arrival_ms ? work_ms : arrival_ms;
    }
    static bool Busy(uint64_t sent, uint64_t done) {
        return sent && sent != UINT64_MAX && done != UINT64_MAX && done < sent;
    }

    // One ordered display queue. With a spare buffer DXGI can rotate to a
    // different destination before the previous copy completes. Wait for
    // the older copy in that case. A retry on the same index (including a
    // rejected Present) still needs the most recent copy to finish.
    struct Copies {
        uint64_t older = 0, last = 0;
        unsigned destination = 0;

        void Record(unsigned index, uint64_t receipt) {
            older = last;
            last = receipt;
            destination = index;
        }
        uint64_t Required(unsigned index, unsigned count, uint64_t fallback) const {
            if (!last || last == UINT64_MAX) return fallback;
            if (count < 3 || index >= count || index == destination || older == UINT64_MAX)
                return last;
            return older;
        }
    };

    // Keep the newest eligible candidate until the following picture's
    // deadline. Sampling Busy only once can throw away every x2 picture
    // when the previous flip retires a fraction of a millisecond later.
    template<class Completed, class Clock, class Pause>
    static bool RoomBy(uint64_t sent, int64_t deadline, Completed completed, Clock clock, Pause pause) {
        while (Busy(sent, completed())) {
            const auto left = deadline - clock();
            if (left <= 0) return false;
            pause(left);
        }
        return true;
    }
};

// The card's own time per group of pictures, measured on the presentation thread: the gap between two
// finished groups when the second was already queued behind the first. A game that waits for the card has
// little work of its own; spacing its pictures by that work alone would bunch each group together.
struct CardPace {
    int64_t finished = 0;
    float ms = 0;
    unsigned age = 1000;
    void Skip() { finished = 0; if (age < 1000) ++age; }
    // watched: this thread was waiting when the group finished, so `now` is that moment.
    void Group(bool watched, int64_t now, int64_t submitted, double ticks_per_ms)
    {
        if (age < 1000) ++age;
        if (watched && finished && submitted && submitted < finished && now > finished) {
            const float gap = static_cast<float>(double(now - finished) / ticks_per_ms);
            ms = ms > 0 && age <= 6 ? ms + ((gap < 2.f * ms ? gap : 2.f * ms) - ms) / 8.f : gap;
            age = 0;
        }
        finished = watched ? now : 0;
    }
    float Current() const { return age <= 6 ? ms : 0.f; }
};

// Per presentation thread, in QPC ticks. Carry phase across real frames.
// Correct small arrival jitter gradually, but never add more than half a
// picture of delay. A mode change, a veto or a stall starts a new cadence.
struct FramePacer {
    int64_t next = 0;
    uint32_t previous = 0;

    int64_t Start(int64_t ideal, int64_t ready, int64_t step, uint32_t pictures)
    {
        if (pictures < 2 || step <= 0) { *this = {}; return ready; }
        int64_t first = ideal;
        if (previous == pictures && ideal > next - step && ideal < next + step) {
            const int64_t error = ideal - next;
            const int64_t correction = step / 8;
            first = next + (error < -correction ? -correction : error > correction ? correction : error);
            if (first > ideal + step / 2) first = ideal + step / 2;
        }
        if (first < ready) first = ready;
        previous = pictures;
        next = first + step * pictures;
        return first;
    }

    // The group is already GPU-complete. If the worker wakes up late, let the
    // newer picture take this slot instead of submitting two almost together.
    static bool Superseded(int64_t now, int64_t target, int64_t step)
    {
        return step > 0 && now - target >= step - step / 4;
    }
};
// Fit stable refresh samples from this chain. Stale and disjoint
// statistics or a changing VRR cadence invalidate the phase.
struct DisplayClock {
    int64_t sampled = 0, period = 0;
    uint32_t refresh = 0, stable = 0;

    void Observe(int64_t now, int64_t frequency, int64_t tick, uint32_t count)
    {
        if (frequency <= 0 || tick <= 0 || tick > now || now - tick > frequency / 10) { *this = {}; return; }
        if (tick == sampled && count == refresh) return;
        const auto elapsed = tick - sampled;
        const auto delta = count - refresh;
        const bool valid = sampled && elapsed > 0 && elapsed <= frequency / 10 && count > refresh && delta <= 64;
        sampled = tick;
        refresh = count;
        const auto measured = valid ? elapsed / delta : 0;
        if (!measured || measured < frequency / 1000 || measured > frequency / 20) {
            period = 0; stable = 0;
        } else if (!period || measured < period - period / 40 || measured > period + period / 40) {
            period = measured; stable = 1;
        } else {
            period += (measured - period) / 4;
            if (stable < 8) ++stable;
        }
    }

    // Advance a planned submission that would just miss a measured refresh.
    // Never wait for vblank or change the free-running step.
    int64_t Target(int64_t planned, int64_t ready, int64_t step, int64_t frequency) const
    {
        if (stable < 4 || period <= 0 || step <= 0 || planned <= ready || ready < sampled ||
            ready - sampled > period * 3 || planned - sampled > period * 6) return planned;
        const int64_t lead = (frequency / 2500 < period / 8) ? frequency / 2500 : period / 8;
        const int64_t past = (planned - sampled + lead) % period;
        const int64_t max_shift = (step / 6 < frequency / 1000) ? step / 6 : frequency / 1000;
        if (past > max_shift || planned - past < ready) return planned;
        return planned - past;
    }
};
// For a hook that calls the original Present: only the outermost hook on a thread decides, so two of our
// hooks in a chain never take the first one's answer for the game's own V-Sync.
struct ScreenSyncScope {
    UINT sync, flags;
    ScreenSyncScope(IDXGISwapChain* chain, UINT game_sync, UINT game_flags) : sync(game_sync), flags(game_flags)
    {
        if (t_screen_sync_depth++ == 0 && !(flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE))) {
            DXGI_SWAP_CHAIN_DESC d{};
            if (chain && !sync) chain->GetDesc(&d);
            ApplyScreenSync(d, sync, flags);
        }
    }
    ~ScreenSyncScope() { --t_screen_sync_depth; }
    ScreenSyncScope(const ScreenSyncScope&) = delete;
    ScreenSyncScope& operator=(const ScreenSyncScope&) = delete;
};

} // namespace na::present
