#pragma once
// How long the small picture was shown enlarged, without the upscaler, after a change of size, and what it waited for.
// The same for every game and both APIs: the log then says whether the scene or the upscaler was late.
#include <cstdint>

namespace na::switch_gap {

enum class Missing { Scene, Upscaler };

struct Gap {
    uint64_t since_ms = 0; // the first picture without it (0: none missing)
    uint32_t scene = 0;    // pictures whose scene, depth or motion was not there yet
    uint32_t upscaler = 0; // pictures the upscaler was not ready for, or refused

    void Missed(Missing what, uint64_t now_ms)
    {
        if (!since_ms) since_ms = now_ms ? now_ms : 1;
        ++(what == Missing::Scene ? scene : upscaler);
    }
    // The upscaler's picture is on screen again: what the gap came to, and ready for the next one.
    Gap Take()
    {
        const Gap was = *this;
        *this = Gap{};
        return was;
    }
    bool WorthSaying(uint64_t now_ms) const { return scene + upscaler >= 3 || (since_ms && now_ms - since_ms >= 50); }
};

} // namespace na::switch_gap
