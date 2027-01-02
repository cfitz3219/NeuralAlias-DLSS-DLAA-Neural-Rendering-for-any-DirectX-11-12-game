// A game that asks for new buffers of the same size picture after picture: something it is told does not agree with what it
// wants, and it will never be content. Seen as 15 frames a second for as long as it lasts. Pure state, no Windows calls.
#pragma once
#include <cstdint>

namespace na::native_present {
class ResizeLoop {
public:
    static constexpr uint32_t kTimes = 8;       // the same size this often,
    static constexpr uint64_t kGapMs = 250;     //   each this soon after the one before
    static constexpr uint64_t kAgainMs = 2000;  // still going on: said (and answered) again after this long
    // The game asks for w x h (0 x 0 = its window: pass the window's size). True: it goes round in circles.
    bool Note(uint64_t now_ms, uint32_t w, uint32_t h)
    {
        const bool same = count_ && w == w_ && h == h_ && now_ms >= at_ && now_ms - at_ <= kGapMs;
        count_ = same ? count_ + 1 : 1;
        w_ = w; h_ = h; at_ = now_ms;
        if (!same) said_ = 0;
        if (count_ < kTimes || (said_ && now_ms - said_ < kAgainMs)) return false;
        said_ = now_ms ? now_ms : 1;
        return true;
    }
    uint32_t Count() const { return count_; }
private:
    uint32_t w_ = 0, h_ = 0, count_ = 0;
    uint64_t at_ = 0, said_ = 0;
};

// Our own pictures must be off the card before Windows may change the size of a game's buffers. A card with more work than
// memory needs longer than one wait for that, and a refused resize is the end of many games: so the wait is repeated while it
// can still help. A card that has really stopped is taken away by Windows after a few seconds, and then the wait returns at once.
struct ResizePatience {
    static constexpr uint64_t kWaitedMs = 1000;  // a refusal faster than this did not wait: asking again changes nothing
    static constexpr uint64_t kTotalMs = 20000;  // never longer than this for one resize
    static constexpr bool Again(uint64_t this_try_ms, uint64_t all_ms) { return this_try_ms >= kWaitedMs && all_ms < kTotalMs; }
};
} // namespace na::native_present
