// Camera interlopers.
// Run p25748 cut DLSS history on ~19% of frames in a static menu: 5612 cuts with a translation
// of exactly 356.5, and fov cuts of exactly +1.378 then -1.378 on the next frame. Runs of 1-3
// frames, then back. That is a second camera (another view's constants in the same slot), not
// motion: each flip to it and back reset DLSS's history twice.
//
// Generic rule, no game data: a camera that jumped away from the main camera and came back to
// it within a few frames is an interloper. Its offset from the main camera (position, fov,
// direction) is remembered; later candidates with that same offset are not the main camera,
// so the frame keeps the main camera instead of cutting. The first two flips still cut: a game may
// show another view for a moment once and later cut to it for good, and that cut must be seen on its
// own picture. A real cut that stays never comes back, so it is never learned; one that returns after
// the window is treated as a real cut both ways. And no refusal is for good: an offset that stays
// longer than its visits ever did is where the game now looks from.
#pragma once
#include "providers/camera/step_limit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace na::j2 {

struct CameraPose {
    std::array<double, 3> position{}, forward{};
    double fov = 0;
    double near_plane = 0; // the game's unit (step_limit.hpp); 0: not known
};

class InterloperFilter {
public:
    struct Limits {
        double max_translation = 25.0;   // world units per frame in a world of metres (same as CameraTracker)
        double max_rotation = 0.65;      // radians per frame
        double max_fov_change = 1.0;     // radians per frame
        uint64_t return_window = 8;      // frames within which a return marks the jump an interloper
        uint64_t longest_visit = 3;      // frames in a row an interloper may be refused, or its longest visit seen
        uint64_t forget_after = 36000;   // frames without a sighting before an interloper is dropped
    };
    enum class Verdict { First, Continuous, Cut, Interloper };

    InterloperFilter() = default;
    explicit InterloperFilter(const Limits& l) : lim_(l) {}

    // True when `p` matches a learned interloper relative to the current main camera and is not there to stay.
    bool IsInterloper(const CameraPose& p, uint64_t frame) const {
        const int k = have_main_ ? match(p) : -1;
        return k >= 0 && !stays(known_[k], frame);
    }
    // The pose chosen for `frame`. Updates the main camera unless it is an interloper.
    Verdict Judge(const CameraPose& p, uint64_t frame) {
        if (!have_main_) { main_ = p; have_main_ = true; last_frame_ = frame; return Verdict::First; }
        expire(frame);
        const double steps = static_cast<double>(frame > last_frame_ ? (frame - last_frame_ < 4 ? frame - last_frame_ : 4) : 1);
        if (const int k = match(p); k >= 0 && jump(p, main_, 1)) {
            if (!stays(known_[k], frame)) {
                if (!refused_ || frame > refused_last_ + 1) refused_from_ = frame;
                refused_ = true; refused_last_ = frame;
                known_[k].last_seen = frame; ++rejected_;
                return Verdict::Interloper;
            }
            known_[k] = Known{};
            pending_ = true; pending_pre_ = main_; pending_off_ = offset(p); pending_frame_ = refused_from_;
            refused_ = false;
            main_ = p; last_frame_ = frame;
            return Verdict::Cut;
        }
        refused_ = false;
        if (!jump(p, main_, steps)) {
            main_ = p; last_frame_ = frame;
            return Verdict::Continuous;
        }
        // Back to the pose from before a recent jump: that jump's target was an interloper.
        if (pending_ && frame >= pending_frame_ && frame - pending_frame_ <= lim_.return_window &&
            !jump(p, pending_pre_, steps)) {
            learn(pending_off_, frame);
            pending_ = false;
            main_ = p; last_frame_ = frame;
            return Verdict::Cut;
        }
        pending_ = true; pending_pre_ = main_; pending_off_ = offset(p); pending_frame_ = frame;
        main_ = p; last_frame_ = frame;
        return Verdict::Cut;
    }
    void Reset() { have_main_ = false; pending_ = false; refused_ = false; for (auto& k : known_) k = Known{}; }
    uint32_t KnownCount() const { uint32_t n = 0; for (const auto& k : known_) n += k.used && k.times >= kVisits ? 1u : 0u; return n; }
    uint64_t Rejected() const { return rejected_; }
    uint64_t Learned() const { return learned_; }

private:
    struct Offset { std::array<double, 3> d{}; double fov = 0, angle = 0, ahead = 0; };
    struct Known { bool used = false; Offset off{}; uint64_t last_seen = 0, longest = 0; uint32_t times = 0; };
    static constexpr uint32_t kVisits = 2; // away and back this often makes an interloper
    int match(const CameraPose& p) const {
        for (size_t i = 0; i < known_.size(); ++i)
            if (known_[i].used && known_[i].times >= kVisits && same_offset(offset(p), known_[i].off)) return static_cast<int>(i);
        return -1;
    }
    bool stays(const Known& k, uint64_t frame) const {
        return refused_ && frame <= refused_last_ + 1 && frame >= refused_from_ + (std::max)(lim_.longest_visit, k.longest);
    }
    Offset offset(const CameraPose& p) const {
        Offset o;
        double dot = 0;
        for (size_t j = 0; j < 3; ++j) {
            o.d[j] = p.position[j] - main_.position[j];
            o.ahead += o.d[j] * main_.forward[j];
            dot += p.forward[j] * main_.forward[j];
        }
        o.fov = p.fov - main_.fov;
        o.angle = std::acos(dot < -1 ? -1 : dot > 1 ? 1 : dot);
        return o;
    }
    static double length(const std::array<double, 3>& v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
    // The same displacement from the main camera: within 5% of its length (plus half a unit),
    // the same fov change within 0.02 rad and the same turn within 0.02 rad. A camera fixed to the player (a weapon, a
    // cockpit, a mirror) turns with the main one: its displacement points elsewhere in the world then, and is still as
    // long and as far ahead of the main camera.
    static bool same_offset(const Offset& a, const Offset& b) {
        std::array<double, 3> e{};
        for (size_t j = 0; j < 3; ++j) e[j] = a.d[j] - b.d[j];
        const double least = 0.5 + 0.05 * length(b.d);
        const bool turned = std::fabs(length(a.d) - length(b.d)) <= least && std::fabs(a.ahead - b.ahead) <= least;
        return (length(e) <= least || turned) && std::fabs(a.fov - b.fov) <= 0.02 && std::fabs(a.angle - b.angle) <= 0.02;
    }
    bool jump(const CameraPose& p, const CameraPose& from, double steps) const {
        double d2 = 0, dot = 0;
        for (size_t j = 0; j < 3; ++j) { const double d = p.position[j] - from.position[j]; d2 += d * d; dot += p.forward[j] * from.forward[j]; }
        const double t = na::camera::StepLimit(lim_.max_translation, (std::min)(p.near_plane, from.near_plane)) * steps;
        const double angle = std::acos(dot < -1 ? -1 : dot > 1 ? 1 : dot);
        return d2 > t * t || angle > (lim_.max_rotation * steps < 3.0 ? lim_.max_rotation * steps : 3.0) || std::fabs(p.fov - from.fov) > lim_.max_fov_change;
    }
    void learn(const Offset& o, uint64_t frame) {
        const uint64_t visit = frame - pending_frame_;
        for (auto& k : known_)
            if (k.used && same_offset(o, k.off)) {
                k.last_seen = frame;
                k.longest = (std::max)(k.longest, visit);
                if (++k.times == kVisits) ++learned_;
                return;
            }
        Known* slot = nullptr;
        for (auto& k : known_) if (!k.used) { slot = &k; break; }
        if (!slot) { slot = &known_[0]; for (auto& k : known_) if (older(k, *slot)) slot = &k; }
        *slot = Known{true, o, frame, visit, 1};
    }
    static bool older(const Known& a, const Known& b) { // one seen a single time gives way first
        const bool once = a.times < kVisits, other = b.times < kVisits;
        return once != other ? once : a.last_seen < b.last_seen;
    }
    void expire(uint64_t frame) {
        for (auto& k : known_) if (k.used && frame > k.last_seen && frame - k.last_seen > lim_.forget_after) k = Known{};
    }
    Limits lim_;
    bool have_main_ = false, pending_ = false, refused_ = false;
    CameraPose main_{}, pending_pre_{};
    Offset pending_off_{};
    uint64_t last_frame_ = 0, pending_frame_ = 0, refused_from_ = 0, refused_last_ = 0, rejected_ = 0, learned_ = 0;
    std::array<Known, 4> known_{};
};

} // namespace na::j2
