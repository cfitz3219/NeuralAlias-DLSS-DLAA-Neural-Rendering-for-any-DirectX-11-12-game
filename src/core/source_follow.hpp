#pragma once
// Where the game draws its scene from: the graphics device and queue DLAA is bound to, and when to move to another.
// A game may make a new device or queue while it runs (a change of graphics card or settings, a device that was lost, a
// loader that drew the first pictures). DLAA used to stay with the first one until the game was restarted. The rule:
//   - the scene must have come from the same other source in several pictures one after another, with none from the
//     bound one in between (a game that feeds two queues in turn, or a helper that draws a little, moves nothing);
//   - a bound device that was lost is left at once;
//   - the move itself waits, without blocking the game, until the graphics card has finished what was given before.
// No DirectX in it: a source is a number the caller chooses. The caller's lock guards it.
#include <cstdint>

namespace na::source_follow {

struct Follow {
    static constexpr uint32_t kPictures = 5;

    // The bound source drew the scene.
    void Bound() { other_ = 0; pictures_ = 0; }
    // Another source drew the scene in this picture. True: move to it as soon as the card is done with our work.
    bool Other(uint64_t source, uint64_t picture, bool bound_lost)
    {
        if (!source) return false;
        if (source != other_) { other_ = source; pictures_ = 0; last_ = ~picture; }
        if (picture != last_) { last_ = picture; if (pictures_ < kPictures) ++pictures_; }
        return Due(source, bound_lost);
    }
    bool Due(uint64_t source, bool bound_lost) const { return source && source == other_ && (bound_lost || pictures_ >= kPictures); }
    void Moved() { *this = Follow{}; }

private:
    uint64_t other_ = 0, last_ = 0;
    uint32_t pictures_ = 0;
};

} // namespace na::source_follow
