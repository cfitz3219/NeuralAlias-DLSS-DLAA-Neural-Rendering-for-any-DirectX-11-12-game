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
    unsigned slot = 0, pick = 0;
    unsigned Next() noexcept {
        // Use the high bits. Low bits would lock to repeated draw sequences.
        if (!slot) {
            seed = 1664525u * seed + 1013904223u;
            pick = seed >> 26;
        }
        const bool take = slot == pick;
        slot = (slot + 1) & (kGroup - 1);
        return take ? kGroup : 0;
    }
};

} // namespace na::native11::cpu_timing
