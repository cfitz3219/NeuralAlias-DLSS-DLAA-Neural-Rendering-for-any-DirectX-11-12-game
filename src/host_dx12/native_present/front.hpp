// Is the player at the game? Its window is on screen and one of this program's windows is in front.
//
// While the player is away (minimized, or another program in front) nothing about sizes is asked, sent or judged: a
// minimized window has no size of its own (Windows places it at -32000 with an empty client area), and a game in the
// background may legitimately answer nothing at all. The front clock stands still meanwhile, so every deadline of the
// smaller window (the second message, the 2 s and 3 s judgements, the changeover's 5 s) goes on where it was.
// It also stands still while the game is held inside a call of ours for long (Held): the game cannot answer then, and
// our own stall must not count against it.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace na::native_present::front {
struct State {
    std::mutex m;
    bool away = false, held = false;
    uint64_t since = 0, away_ms = 0; // away since; every earlier absence together
    uint32_t returns = 0;
    std::atomic<int> test{-1};       // tests: 0 another program is in front, 1 this one, -1 as Windows says
    std::atomic<bool> last{true};
};
inline State g_state;
inline void SetForTest(int v) { g_state.test.store(v); }

inline bool OnScreen(HWND w) { return w && IsWindowVisible(w) && !IsIconic(w); }
inline bool InFront(HWND w)
{
    if (!OnScreen(w)) return false;
    if (const int t = g_state.test.load(); t >= 0) return t != 0;
    const HWND f = GetForegroundWindow();
    if (!f) return g_state.last.load(); // no window in front for a moment, while one takes over from another
    DWORD pid = 0;
    GetWindowThreadProcessId(f, &pid);
    const bool here = pid == GetCurrentProcessId();
    g_state.last.store(here);
    return here;
}
// Milliseconds with the player at the game (GetTickCount64 less every absence).
inline uint64_t Now()
{
    std::lock_guard<std::mutex> lock(g_state.m);
    return (g_state.away || g_state.held ? g_state.since : GetTickCount64()) - g_state.away_ms;
}
// The clock starts or stops with away and held. `stood`: it stood still before.
inline void turn_locked(bool stood, uint64_t t)
{
    const bool stands = g_state.away || g_state.held;
    if (stands && !stood) g_state.since = t;
    else if (!stands && stood) g_state.away_ms += t - g_state.since;
}
// The game is held inside a call of ours (true), or no longer (false).
inline void Held(bool held)
{
    const uint64_t t = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_state.m);
    const bool stood = g_state.away || g_state.held;
    g_state.held = held;
    turn_locked(stood, t);
}
// Looks at the window and returns Now(). away: the player is away. returns: how often the player came back so far.
inline uint64_t Look(HWND w, bool* away, uint32_t* returns = nullptr)
{
    const bool here = InFront(w);
    const uint64_t t = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_state.m);
    const bool stood = g_state.away || g_state.held;
    if (here && g_state.away) ++g_state.returns;
    g_state.away = !here;
    turn_locked(stood, t);
    if (away) *away = g_state.away;
    if (returns) *returns = g_state.returns;
    return (g_state.away || g_state.held ? g_state.since : t) - g_state.away_ms;
}
} // namespace na::native_present::front