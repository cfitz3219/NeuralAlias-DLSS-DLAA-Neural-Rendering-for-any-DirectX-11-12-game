#pragma once
// The one way a part of the program may switch itself off after a failure. Parts used to keep a flag of their own
// ("tried", "failed", "refused", "latched") that nothing cleared, so one passing failure lasted until the game was
// restarted. A Door is shut by a failure and opened again by whichever comes first:
//   - the wait of the retry ladder (retry_ladder.hpp: 5 s, 15 s, 60 s, 5 min, 15 min, then it stays shut);
//   - another ask: a new picture size, format or quality has not failed yet (a few times, at least a second apart, so
//     that a size changing at every frame cannot try at every frame);
//   - the player's own switch, or a new screen size: OpenAll() opens every door of the program, also one that gave up.
// No game and no API in it. The owner's lock guards a Door; OpenAll may be called from any thread.
#include "core/retry_ladder.hpp"

#include <atomic>
#include <cstdint>
#include <initializer_list>

namespace na::door {

inline std::atomic<uint32_t>& Epoch() { static std::atomic<uint32_t> e{1}; return e; }
inline void OpenAll() { Epoch().fetch_add(1, std::memory_order_acq_rel); }

// Mixes the facts of an ask (sizes, formats, quality) into the number a Door tells asks apart by.
inline uint64_t Ask(std::initializer_list<uint64_t> facts)
{
    uint64_t h = 1469598103934665603ull;
    for (const uint64_t f : facts) h = (h ^ f) * 1099511628211ull ^ (h >> 29);
    return h;
}

struct Door {
    static constexpr uint32_t kOtherAsks = 3;     // tries given to other asks before a good stretch
    static constexpr uint64_t kLeastMs = 1000;    // never sooner after a failure than this

    void Fail(uint64_t now_ms, uint64_t ask = 0) { ladder_.Fail(now_ms); ask_ = ask; seen_ = Epoch().load(std::memory_order_acquire); }
    // May the part run? `*again` is set by the call that opens the door after a failure (the caller logs it).
    bool MayRun(uint64_t now_ms, uint64_t ask = 0, bool* again = nullptr)
    {
        if (again) *again = false;
        if (!ladder_.down) return true;
        if (now_ms - ladder_.failed_at_ms >= kLeastMs) {
            const uint32_t epoch = Epoch().load(std::memory_order_acquire);
            const bool asked = epoch != seen_;
            if (asked || (ask != ask_ && others_ < kOtherAsks)) {
                const uint32_t retries = ladder_.retries + 1;
                if (asked) { ladder_.Reset(); others_ = 0; }
                else { ladder_.down = false; ++others_; }
                ladder_.retries = retries;
                seen_ = epoch;
                if (again) *again = true;
                return true;
            }
        }
        return ladder_.MayRun(now_ms, again);
    }
    // For a set-up with many ways to fail: true gives leave for one try, and the door is shut until Open() says that it
    // worked. `if (ready) return true; if (!door.Try(now)) return false; ... door.Open(); return true;`
    bool Try(uint64_t now_ms, uint64_t ask = 0)
    {
        if (!MayRun(now_ms, ask)) return false;
        Fail(now_ms, ask);
        return true;
    }
    void Open() { *this = Door{}; }
    void Good() { ladder_.Good(); if (!ladder_.failures) others_ = 0; } // a good stretch forgives

    bool Shut() const { return ladder_.down; }
    bool GaveUp() const { return ladder_.GaveUp(); } // until the player's switch, another size or ask
    uint32_t Failures() const { return ladder_.failures; }
    uint32_t Tries() const { return ladder_.retries; }
    const char* Next() const { return !Shut() ? "running" : GaveUp() ? "stays off until it is switched or the size changes" : "tried again after a wait"; }

private:
    na::retry::Ladder ladder_;
    uint64_t ask_ = 0;
    uint32_t others_ = 0;
    uint32_t seen_ = Epoch().load(std::memory_order_acquire);
};

} // namespace na::door
