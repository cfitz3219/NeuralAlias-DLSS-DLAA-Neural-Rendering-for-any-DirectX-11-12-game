// A camera that is a picture late.
//
// Engines with motion blur or temporal anti-aliasing store the camera of the picture before beside this picture's, in the
// same block. Both are cameras by every test of shape, and the late one even wins where the candidate that moved least since
// the last picture is preferred: it equals the last picture's camera exactly. Its motion is then a picture late, which shows
// whenever the view starts, stops or turns.
//
// The game's own bytes settle it without a guess. While the view moves, the matrix at one place now equals, bit for bit, what
// another place in the same block held a picture ago: the first is the copy, the second the live camera. Three moving
// pictures in a row prove it.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace na::camera {

class LastFrameCopy {
public:
    static constexpr size_t kNone = SIZE_MAX, kMatrix = 64, kStep = 16, kReach = 4096;
    static constexpr unsigned kProof = 3;

    // `place`: the block as the shaders see it (stage, slot, size), never the buffer. `bytes`: what it holds in scene frame
    // `frame`; `offset`: the chosen matrix in it. Returns where the live camera is when the chosen one is its copy.
    size_t Judge(uint64_t place, uint64_t frame, const uint8_t* bytes, size_t size, size_t offset)
    {
        size = (std::min)(size, kReach);
        if (!bytes || offset % kStep || offset + kMatrix > size) return kNone;
        for (const auto& k : known_)
            if (k.live != k.copy && k.place == place && k.copy == offset && k.live + kMatrix <= size) return k.live;
        if (place != place_ || size != size_ || offset != offset_ || frame != frame_ + 1) hits_ = 0;
        else if (std::memcmp(bytes + offset, last_.data() + offset, kMatrix)) Compare(bytes, offset);
        place_ = place; frame_ = frame; size_ = size; offset_ = offset;
        std::memcpy(last_.data(), bytes, size);
        if (hits_ < kProof) return kNone;
        hits_ = 0;
        known_[next_] = {place, offset, live_};
        next_ = (next_ + 1) % known_.size();
        return live_;
    }
    // The place it pointed at holds no camera (any more).
    void Forget(uint64_t place, size_t copy)
    {
        for (auto& k : known_) if (k.place == place && k.copy == copy) k = {};
    }

private:
    void Compare(const uint8_t* bytes, size_t offset)
    {
        for (size_t at = 0; at + kMatrix <= size_; at += kStep) {
            if (at == offset || std::memcmp(bytes + offset, last_.data() + at, kMatrix) ||
                !std::memcmp(bytes + offset, bytes + at, kMatrix)) continue;
            hits_ = hits_ && at == live_ ? hits_ + 1 : 1;
            live_ = at;
            return;
        }
        hits_ = 0;
    }
    struct Known { uint64_t place = 0; size_t copy = 0, live = 0; };
    std::array<Known, 8> known_{};
    std::array<uint8_t, kReach> last_{};
    uint64_t place_ = 0, frame_ = 0;
    size_t size_ = 0, offset_ = 0, live_ = 0, next_ = 0;
    unsigned hits_ = 0;
};

} // namespace na::camera
