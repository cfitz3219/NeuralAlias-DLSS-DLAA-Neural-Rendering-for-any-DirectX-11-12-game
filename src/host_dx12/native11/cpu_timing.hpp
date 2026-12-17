#pragma once

#include <atomic>
#include <cstdint>

namespace na::native11::cpu_timing {

// Startup-only diagnostic setting. The provider never calls into the settings
// layer from a draw. Mode 2 preserves the original whole-frame reference.
enum Mode : uint32_t { Off = 0, Sampled = 1, Whole = 2 };
inline std::atomic<uint32_t> configured{Sampled};

constexpr unsigned kGroup = 64;
struct Sampler {
    uint32_t seed = 0;
    unsigned frame = ~0u, slot = 0, pick = 0, group = 0;
    unsigned Next(unsigned current) noexcept {
        if (current != frame) {
            frame = current;
            slot = group = 0;
        }
        // Choose a different permutation for every thread, group and
        // 64-frame interval. Every position in a stable stream, including
        // the final partial group, is observed once per complete interval.
        if (!slot) {
            uint32_t key = seed + 0x9e3779b9u * group++ + 0x85ebca6bu * (frame >> 6);
            key ^= key >> 16;
            key *= 0x7feb352du;
            key ^= key >> 15;
            // Odd multiplication modulo 64 and xor-shifts are bijections.
            unsigned p = ((frame + (key >> 16)) * (key | 1u)) & (kGroup - 1);
            p ^= p >> 3;
            pick = ((p * 45u) ^ (key >> 24)) & (kGroup - 1);
        }
        const bool take = slot == pick;
        slot = (slot + 1) & (kGroup - 1);
        return take ? kGroup : 0;
    }
};

} // namespace na::native11::cpu_timing
