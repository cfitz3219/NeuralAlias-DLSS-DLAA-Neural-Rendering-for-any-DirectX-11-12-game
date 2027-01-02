#pragma once
// The key that opens and closes the menu, known in two ways.
//
// The key's message to the game's window is the first. A game can keep it from arriving: it may take its keys as raw input
// only, which stops the messages, or read them on another window. Then the menu can neither be opened nor closed. The state
// of the key itself, looked at once a picture, is the second: a press whose message has not come after a moment counts all
// the same. One press never counts twice, and a press made in another program is not the game's, also when the key is still
// held as the game comes back to the front.
// Plain logic only, with no Windows in it. Times in milliseconds of one clock, the one messages are stamped with.
#include <cstdint>
#include <utility>

namespace neural_alias {

// VARIANT: input/menu-key-two-ways
class HomeKey {
public:
    static constexpr uint32_t kMessageMs = 150; // a message comes within a picture or two; a stalled window may take longer

    // The message arrived, stamped `pressed`. True: this press counts now.
    bool Message(uint32_t pressed)
    {
        if (elsewhere_) return false; // the repeats of a key held since before the game was in front
        if (believed_ && int32_t(pressed - believed_at_) <= 0) return false; // late: the key's state was believed already
        believed_ = waiting_ = false;
        told_ = !down_; // the next look finds the same press, if the key is still held then
        return true;
    }
    // Once a picture. `down`: the key is held; `in_front`: the game is in front. True: a press without a message counts now.
    bool Look(bool down, bool in_front, uint32_t now)
    {
        if (!down) told_ = elsewhere_ = false;
        if (down && !down_) {
            if (!in_front) elsewhere_ = true;
            // Held at the first look in front: it may have gone down before. Its message, if it has one, says so.
            else if (!std::exchange(told_, false) && was_in_front_) { waiting_ = true; since_ = now; }
        }
        down_ = down;
        was_in_front_ = in_front;
        if (!waiting_ || now - since_ < kMessageMs) return false;
        waiting_ = false;
        believed_ = true;
        believed_at_ = now;
        return true;
    }

private:
    bool down_ = false, told_ = false, waiting_ = false, believed_ = false, elsewhere_ = false, was_in_front_ = true;
    uint32_t since_ = 0, believed_at_ = 0;
};

} // namespace neural_alias
