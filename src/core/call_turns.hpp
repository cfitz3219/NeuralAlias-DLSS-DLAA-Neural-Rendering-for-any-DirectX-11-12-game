#pragma once
// Timing a few of many calls for all of them. Log only.
#include <cstdint>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

namespace na::sampling {

inline uint64_t Ticks() { return __rdtsc(); }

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

} // namespace na::sampling
