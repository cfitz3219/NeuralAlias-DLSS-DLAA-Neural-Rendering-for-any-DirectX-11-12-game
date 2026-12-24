#pragma once
// native11_cpu_frame_split, its second half: the calls that draw nothing (binding, state, uploads). How many a picture
// holds, by kind, and what our work in front of them costs the game's thread. Only in the frames whose draws are timed
// too (provider.cpp, one in eight), every call is counted and about one in sixteen timed, for all of them.
#include <atomic>
#include <cstdint>
#include <intrin.h>

namespace na::native11 {

enum class CallKind : uint32_t { Textures, Constants, Shaders, States, Targets, Uploads, Samplers, Inputs, Count };
inline constexpr const char* kCallNames[] = {"textures", "constants", "shaders", "states", "targets", "uploads", "samplers", "inputs"};
struct CallTotals { std::atomic<uint64_t> calls{0}, ticks{0}; };
inline CallTotals g_call_totals[uint32_t(CallKind::Count)];
inline std::atomic<bool> g_call_frame{false}; // this frame is one of those
inline thread_local uint64_t t_call_aside = 0; // the hand-over, when a bind sets it off, has its own lines: not the bind's cost

// Which of many calls are timed for the others: 1 to 2 * apart - 1 calls apart at random, `apart` on average. A fixed step
// could meet the same calls of every picture.
struct Turns {
    uint32_t left = 1, seed = 0x9E3779B9u;
    bool Next(uint32_t apart)
    {
        if (--left) return false;
        seed = seed * 1664525u + 1013904223u;
        left = 1 + (seed >> 8) % (2 * apart - 1);
        return true;
    }
};

// First thing in a hook; Pass() just before the call goes on to the driver. `own`: our own work, not the game's call.
class CallTimer {
public:
    CallTimer(CallKind kind, bool own) : totals_(g_call_totals[uint32_t(kind)])
    {
        if (!g_call_frame.load(std::memory_order_relaxed) || own) return;
        totals_.calls.fetch_add(1, std::memory_order_relaxed);
        thread_local Turns turns;
        if (turns.Next(kApart)) { aside_ = t_call_aside; t0_ = __rdtsc(); }
    }
    CallTimer(const CallTimer&) = delete;
    void Pass()
    {
        if (!t0_) return;
        const uint64_t all = __rdtsc() - t0_, aside = t_call_aside - aside_;
        totals_.ticks.fetch_add((all > aside ? all - aside : 0) * kApart, std::memory_order_relaxed);
        t0_ = 0;
    }
private:
    static constexpr uint32_t kApart = 16;
    CallTotals& totals_;
    uint64_t t0_ = 0, aside_ = 0;
};

} // namespace na::native11
