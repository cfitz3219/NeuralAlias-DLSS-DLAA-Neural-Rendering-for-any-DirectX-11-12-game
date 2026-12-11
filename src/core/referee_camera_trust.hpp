#pragma once
// The Referee's judgement of a found camera against the pictures (2026-12-09).
//
// A camera found in a game's data is a bonus, never a dependency: its matrix can be a real perspective
// camera and still not be the one the picture on screen was drawn with (another lens, another pass, a
// matrix updated at another rate). In the WWII turning capture the recorded camera could lead
// or lag the measured displacement as the turn speed changed. A separate foreground projection
// can also disagree when the camera predicts the background well.
//
//
// The rule: every pair of pictures measured against the camera says, per pixel, "the camera was right
// here" (the measured motion differs from the camera's by less than the snap) or "the camera had to be
// corrected here" (a measured difference that passed every acceptance check). A camera that is right
// leaves corrections to the things that move by themselves. When the corrections are the larger share of
// what could be judged, pair after pair, the camera does not describe this picture: it is dropped, and
// the frame's motion is measured on the pictures alone (the no-camera path), which needs no camera to be
// right. A new scene gives the camera a new hearing, a limited number of times.
//
// Our own experiments are not evidence (2026-12-10, Cort's WWII runs 28752 and 45236): the camera agreed with
// the pictures on 98% and 99.7% of pairs until one of the Referee's own trials changed the picture (a
// full-screen raster trial; a trial on another target); about two seconds later 12 of 16 pairs spoke against
// it and it was dropped for the rest of the session, although the trial itself was taken back. Now a pair
// measured while one of our own experiments changes the picture (or within `settle_ms` after it ends, the
// pairs still in flight) is set aside: it neither speaks for nor against the camera. A trial that stays live
// longer than `longest_aside_ms` stops shielding it (a stuck experiment must never keep a wrong camera). A
// camera dropped while it was not shielded stays dropped as before. If one was dropped while an experiment
// was live (only possible past that limit), the end of that experiment gives it one new hearing, counted
// with the scenes' hearings. A camera the pictures really contradict is still dropped within 16 pairs.
// VARIANT: camera/own-trials-not-evidence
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
        uint64_t settle_ms = 500;   // after our own experiment ends, pairs this young are still its pictures
        uint64_t longest_aside_ms = 60000; // an experiment live longer than this no longer shields the camera
    };
    struct Account {
        uint64_t pairs = 0, speaking = 0, against = 0; // every pair fed; those that could judge; those against the camera
        uint64_t drops = 0, rehearings = 0;
        uint64_t set_aside = 0;     // pairs not counted: measured while our own experiment changed the picture
        uint64_t after_trial = 0;   // of the rehearings, those given when our own experiment ended
        float last_share = 0;                         // corrected / judged of the newest speaking pair
        float drop_share = 0;                         // the share of the pair that completed the drop
    };

    CameraTrust() = default;
    explicit CameraTrust(const Config& c) : cfg_(c) {}

    // Count one retired pair, with its own coverage and correction share.
    bool Pair(uint64_t corrected, uint64_t agreed, uint64_t pixels)
    {
        if (!pixels) return false;
        ++acc_.pairs;
        if (!trusted_) return false;
        const uint64_t judged = corrected + agreed;
        if (float(judged) < cfg_.judged_min * float(pixels)) return false; // nothing moved, or nothing could be measured
        const float share = float(corrected) / float(judged);
        acc_.last_share = share;
        const bool against = share >= cfg_.contradicted;
        const unsigned window = cfg_.window < 64 ? (cfg_.window ? cfg_.window : 1) : 64;
        ++acc_.speaking;
        if (against) ++acc_.against;
        history_ = (history_ << 1) | (against ? 1u : 0u);
        if (filled_ < window) ++filled_;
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

    // Is a pair measured now shielded by our own experiment? `live`: one is live, began at `since`;
    // `ended`: when the last one ended (0: none yet). Milliseconds on one clock.
    bool Shielded(bool live, uint64_t since, uint64_t ended, uint64_t now_ms) const
    {
        if (live) return now_ms < since || now_ms - since < cfg_.longest_aside_ms;
        return ended && now_ms >= ended && now_ms - ended < cfg_.settle_ms;
    }

    // Count one pair with our own experiment's state: set aside when shielded, else as Pair(). A drop while an
    // experiment is live is remembered, and its end gives the camera one new hearing.
    bool PairDuring(uint64_t corrected, uint64_t agreed, uint64_t pixels, bool live, uint64_t since, uint64_t ended, uint64_t now_ms)
    {
        if (!pixels) return false;
        if (trusted_ && Shielded(live, since, ended, now_ms)) {
            ++acc_.pairs;
            ++acc_.set_aside;
            return false;
        }
        const bool dropped = Pair(corrected, agreed, pixels);
        if (dropped && live) dropped_in_trial_ = true;
        return dropped;
    }

    // Our own experiment ended. A camera dropped while it was live is heard again (within the hearings).
    bool TrialEnded()
    {
        if (!dropped_in_trial_) return false;
        dropped_in_trial_ = false;
        if (trusted_ || acc_.drops >= cfg_.hearings) return false;
        Rehear();
        ++acc_.after_trial;
        return true;
    }

    // The pictures showed a new scene. A dropped camera is heard again there, a limited number of times:
    // another scene can come with another camera. Returns true when the camera came back.
    bool NewScene()
    {
        if (trusted_ || acc_.drops >= cfg_.hearings) return false;
        Rehear();
        return true;
    }

    bool Trusted() const { return trusted_; }
    bool Final() const { return !trusted_ && acc_.drops >= cfg_.hearings; }
    const Account& Told() const { return acc_; }
    const Config& Rules() const { return cfg_; }

private:
    void Rehear()
    {
        trusted_ = true;
        history_ = 0;
        filled_ = 0;
        dropped_in_trial_ = false;
        ++acc_.rehearings;
    }
    Config cfg_{};
    Account acc_{};
    uint64_t history_ = 0; // newest speaking pair in bit 0: 1 = against the camera
    unsigned filled_ = 0;
    bool trusted_ = true;
    bool dropped_in_trial_ = false;
};

} // namespace na::referee
