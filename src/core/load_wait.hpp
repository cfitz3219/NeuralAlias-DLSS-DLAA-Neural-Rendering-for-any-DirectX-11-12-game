#pragma once
// How long the game's frames may be held while the upscaler makes its next feature on another thread. With the card
// driver's saved shaders at hand that takes 10 to 60 ms; without them (a new driver, a cleared cache, a model used for
// the first time) seconds, and the game stood still for all of it. The rule, the same for every game and both APIs:
//   - no upscaled picture on screen yet: nothing is waited for, the game's own picture goes on until the feature is there;
//   - one on screen: the frames of one load may wait kHoldMs together, which covers an ordinary creation, so the screen
//     does not drop to the plain picture for a moment; after that the game goes on without waiting;
//   - the levels' warm-up at the start, on a route that makes its features on the frame: its first frames may wait
//     kStartHoldMs together. An ordinary warm-up fits, and the feature still comes before most of the program's own
//     pictures take the card's memory; one that has to translate the shaders first does not stop the game.
#include <cstdint>

namespace na::load_wait {

constexpr uint32_t kHoldMs = 100;
constexpr uint32_t kStartHoldMs = 500;
constexpr uint64_t kSlowMs = 10000; // still loading after this long: said once in the log

struct Load {
    uint64_t since_ms = 0;  // the first frame that found something still loading (0: none has)
    uint32_t held_ms = 0;   // what this load's frames have waited together
    uint32_t passed = 0;    // frames the game showed as it drew them
    bool slow_said = false;

    bool Any() const { return since_ms != 0; }
    void Met(uint64_t now_ms) { if (!since_ms) since_ms = now_ms ? now_ms : 1; }
    // What this frame may still wait, in ms.
    uint32_t MayHold(bool upscaled_picture_on_screen) const
    {
        return upscaled_picture_on_screen && held_ms < kHoldMs ? kHoldMs - held_ms : 0;
    }
    uint32_t MayHoldAtStart() const { return held_ms < kStartHoldMs ? kStartHoldMs - held_ms : 0; }
    // Rounded up, so many short waits end too.
    void Held(double ms) { held_ms += ms > 0 ? static_cast<uint32_t>(ms) + 1u : 1u; }
    void Passed() { ++passed; }
    bool SaySlow(uint64_t now_ms)
    {
        if (slow_said || !since_ms || now_ms - since_ms < kSlowMs) return false;
        return slow_said = true;
    }
    // The feature is in use: what the load came to, and ready for the next one.
    Load Take()
    {
        const Load was = *this;
        *this = Load{};
        return was;
    }
};

} // namespace na::load_wait
