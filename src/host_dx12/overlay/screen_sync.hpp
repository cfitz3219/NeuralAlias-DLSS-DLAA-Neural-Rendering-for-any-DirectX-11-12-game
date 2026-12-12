#pragma once
// VARIANT: fg/our-own-screen-sync
// Our own V-Sync, for every game on DX11 and DX12, with or without Frame Generation (the tester 2026-12-11
// 1:56 AM PT: "we should run v sync always unless the game has it's own or it is turned off. if it's turned
// off and THEN someone engages frame gen, v sync turns back on").
//
// Every picture the game shows asks Windows for a sync interval. When it asks for none (its own V-Sync
// off), we show it on the display's refresh (sync interval 1, tearing flag removed). When it asks for one
// or more (its own V-Sync on), we stand aside and its sync and flags go out unchanged. Decided again on
// every picture, so turning the game's V-Sync off or on takes effect on the next frame.
//
// The switch lives in the debugging menu ("Frame Gen V-Sync (ours)"). It is not remembered: every start is
// on. Switching Frame Generation on switches it back on.
//
// Header-only (inline variables) so the native DX11 provider, the overlay and the presenter share one state
// without a link dependency between their libraries.
#include <atomic>
#include <cstdint>
#include <dxgi.h>
#include "host_dx12/diag/event_log.hpp"

namespace na::present {

enum : int { kScreenSyncIdle = 0, kScreenSyncActive, kScreenSyncGameVsync, kScreenSyncSwitchedOff };

inline std::atomic<bool> g_screen_sync{true};
inline std::atomic<uint64_t> g_screen_synced{0}; // pictures we put on the refresh although the game asked for none
inline std::atomic<int> g_screen_sync_state{kScreenSyncIdle};
inline thread_local int t_screen_sync_depth = 0;

inline bool ScreenSync() { return g_screen_sync.load(std::memory_order_relaxed); }
inline int ScreenSyncState() { return g_screen_sync_state.load(std::memory_order_relaxed); }

inline void SetScreenSync(bool on, const char* why = "in the debugging menu")
{
    if (g_screen_sync.exchange(on, std::memory_order_relaxed) != on)
        na::eventlog::Emit("screen_sync", "our own V-Sync switched %s %s", on ? "on" : "off", why);
}

// One decision for one picture the game asked to show. Writes the sync and flags to present with and returns
// whether ours acted. Logs once at each change of state, with the reason.
inline bool ApplyScreenSync(UINT game_sync, UINT game_flags, UINT& sync, UINT& flags, uint32_t pictures = 1)
{
    sync = game_sync;
    flags = game_flags;
    if (game_flags & DXGI_PRESENT_TEST) return false;
    const bool on = g_screen_sync.load(std::memory_order_relaxed);
    const int state = !on ? kScreenSyncSwitchedOff : game_sync ? kScreenSyncGameVsync : kScreenSyncActive;
    if (g_screen_sync_state.exchange(state, std::memory_order_relaxed) != state)
        na::eventlog::Emit("screen_sync", "our own V-Sync %s (the game asks for sync interval %u)",
                           state == kScreenSyncActive ? "ON: pictures wait for the display's refresh"
                           : state == kScreenSyncGameVsync ? "stands aside: the game's own V-Sync is on and decides"
                           : "OFF: switched off in the debugging menu", game_sync);
    if (state != kScreenSyncActive) return false;
    sync = 1;
    flags = game_flags & ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    g_screen_synced.fetch_add(pictures, std::memory_order_relaxed);
    return true;
}

// For a hook that calls the original Present: only the outermost hook on a thread decides, so two of our
// hooks in a chain never take the first one's answer for the game's own V-Sync.
struct ScreenSyncScope {
    UINT sync, flags;
    ScreenSyncScope(UINT game_sync, UINT game_flags) : sync(game_sync), flags(game_flags)
    {
        if (t_screen_sync_depth++ == 0) ApplyScreenSync(game_sync, game_flags, sync, flags);
    }
    ~ScreenSyncScope() { --t_screen_sync_depth; }
    ScreenSyncScope(const ScreenSyncScope&) = delete;
    ScreenSyncScope& operator=(const ScreenSyncScope&) = delete;
};

} // namespace na::present
