#pragma once
// The Referee's judgement of a found camera against the pictures (2026-12-09).
//
// A camera found in a game's data is a bonus, never a dependency: its matrix can be a real perspective
// camera and still not be the one the picture on screen was drawn with (another lens, another pass, a
// matrix updated at another rate). Cort's WWII run of 2026-12-09: the found camera predicted about half
// of the motion the two pictures showed, everywhere. Optical flow corrected it wherever the picture had
// detail (about two thirds of the screen), and everywhere else, the whole first-person weapon included,
// DLSS, Frame Generation and Neural Rendering were handed the camera's wrong vector beside the right ones.
//
// The rule: every pair of pictures measured against the camera says, per pixel, "the camera was right
// here" (the measured motion differs from the camera's by less than the snap) or "the camera had to be
// corrected here" (a measured difference that passed every acceptance check). A camera that is right
// leaves corrections to the things that move by themselves. When the corrections are the larger share of
// what could be judged, pair after pair, the camera does not describe this picture: it is dropped, and
// the frame's motion is measured on the pictures alone (the no-camera path), which needs no camera to be
// right. A new scene gives the camera a new hearing, a limited number of times.
//
// Portable, no host calls: the hosts feed it the flow's own counters (j2/compute_flow Stats::sum).
// VARIANT: camera/judged-by-pictures
#include <cstdint>

namespace na::referee {

class CameraTrust {
public:
    struct Config {
        float judged_min = 0.20f;   // a pair speaks only when the pictures could judge this share of the screen
        float contradicted = 0.50f; // corrected / judged at or above this: the pair speaks against the camera
        unsigned window = 16;       // the newest speaking pairs kept
        unsigned needed = 12;       // of them, this many against: the camera is dropped
        unsigned hearings = 3;      // drops after which no new scene brings the camera back
    };
    struct Account {
        uint64_t pairs = 0, speaking = 0, against = 0; // every pair fed; those that could judge; those against the camera
        uint64_t drops = 0, rehearings = 0;
        float last_share = 0;                         // corrected / judged of the newest speaking pair
        float drop_share = 0;                         // the share of the pair that completed the drop
    };

    CameraTrust() = default;
    explicit CameraTrust(const Config& c) : cfg_(c) {}

    // One or more completed pairs measured against the camera, summed: pixels the flow corrected, pixels
    // where it agreed with the camera, all pixels. Several pairs in one call count as that many alike.
    // Returns true when this call dropped the camera.
    bool Pairs(uint64_t corrected, uint64_t agreed, uint64_t pixels, unsigned pairs = 1)
    {
        if (!pairs || !pixels) return false;
        acc_.pairs += pairs;
        if (!trusted_) return false;
        const uint64_t judged = corrected + agreed;
        if (float(judged) < cfg_.judged_min * float(pixels)) return false; // nothing moved, or nothing could be measured
        const float share = float(corrected) / float(judged);
        acc_.last_share = share;
        const bool against = share >= cfg_.contradicted;
        const unsigned window = cfg_.window < 64 ? (cfg_.window ? cfg_.window : 1) : 64;
        for (unsigned i = 0; i < pairs && i < window; ++i) {
            ++acc_.speaking;
            if (against) ++acc_.against;
            history_ = (history_ << 1) | (against ? 1u : 0u);
            if (filled_ < window) ++filled_;
        }
        const uint64_t mask = window == 64 ? ~0ull : ((1ull << window) - 1);
        unsigned count = 0;
        for (uint64_t bits = history_ & mask; bits; bits &= bits - 1) ++count;
        if (filled_ >= cfg_.needed && count >= cfg_.needed) {
            trusted_ = false;
            ++acc_.drops;
            acc_.drop_share = share;
            return true;
        }
        return false;
    }

    // The pictures showed a new scene. A dropped camera is heard again there, a limited number of times:
    // another scene can come with another camera. Returns true when the camera came back.
    bool NewScene()
    {
        if (trusted_ || acc_.drops >= cfg_.hearings) return false;
        trusted_ = true;
        history_ = 0;
        filled_ = 0;
        ++acc_.rehearings;
        return true;
    }

    bool Trusted() const { return trusted_; }
    bool Final() const { return !trusted_ && acc_.drops >= cfg_.hearings; }
    const Account& Told() const { return acc_; }
    const Config& Rules() const { return cfg_; }

private:
    Config cfg_{};
    Account acc_{};
    uint64_t history_ = 0; // newest speaking pair in bit 0: 1 = against the camera
    unsigned filled_ = 0;
    bool trusted_ = true;
};

} // namespace na::referee
