// What the camera does while the player aims, for the logs: one answer per change of lens.
//
// Aiming down sights, a scope and binoculars change the lens within a few pictures. That is when a camera is lost most
// easily, by the rules that look for it and by the pictures that judge it (a weapon fills the middle of the screen), and
// it was not to be seen in any log: a lost camera looks the same there whether the player walks or aims.
//
// A lens is settled when it has stayed within a hundredth for kSettled pictures. From the last picture of one settled
// lens to the first of the next, and on through the time it is held, the pictures without a camera are counted, and those
// whose camera was set aside for motion measured on the pictures.
//
// Portable C++17 (Linux-tested).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace na::camera {

class LensWatch {
public:
    static constexpr uint32_t kSettled = 8;

    // One lens the camera had: how it got there, and how it went while it was held.
    struct Stay {
        double from = 0, to = 0;    // vertical field of view, radians (from 0: the first lens)
        uint32_t changing = 0;      // pictures from the last lens to this one
        uint32_t pictures = 0;      // pictures the lens was held, with the change that led to it
        uint32_t without = 0;       // of these, without a camera
        uint32_t aside = 0;         // of these, with a camera whose motion was not used
    };

    // One picture. `fov`: the vertical field of view of its camera, 0 where it has none. `used`: its motion comes from it.
    // True when a lens has been left for another one: `left` tells how that stay went.
    bool Observe(double fov, bool used, uint64_t frame, Stay& left)
    {
        if (frame == frame_) return false; // a second attempt at one picture
        frame_ = frame;
        const bool have = std::isfinite(fov) && fov > 0;
        ++now_.pictures;
        if (!have) { ++now_.without; ++pending_.without; ++pending_.pictures; return false; }
        if (!used) ++now_.aside;
        if (now_.to > 0 && Same(fov, now_.to)) { pending_ = {}; run_ = 0; return false; }
        ++pending_.pictures;
        if (!used) ++pending_.aside;
        run_ = Same(fov, candidate_) ? run_ + 1 : 1;
        candidate_ = fov;
        if (run_ < kSettled) return false;
        // The pictures since the old lens was last seen belong to the new one.
        left = now_;
        left.pictures -= pending_.pictures;
        left.without -= pending_.without;
        left.aside -= (std::min)(pending_.aside, left.aside);
        const bool told = now_.to > 0;
        now_ = {left.to, fov, pending_.pictures - run_, pending_.pictures, pending_.without, pending_.aside};
        pending_ = {};
        run_ = 0;
        return told;
    }
    const Stay& Now() const { return now_; }

private:
    static bool Same(double a, double b) { return b > 0 && std::abs(std::tan(a * .5) - std::tan(b * .5)) <= .01 * std::tan(b * .5); }

    Stay now_{}, pending_{};
    double candidate_ = 0;
    uint32_t run_ = 0;
    uint64_t frame_ = ~uint64_t(0);
};

} // namespace na::camera
