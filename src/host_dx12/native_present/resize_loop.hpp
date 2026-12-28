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
} // namespace na::native_present
