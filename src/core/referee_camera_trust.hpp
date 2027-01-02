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
// Our own experiments are not evidence: the camera agreed with
// the pictures on 98% and 99.7% of pairs until one of the Referee's own trials changed the picture (a
// full-screen raster trial; a trial on another target); about two seconds later 12 of 16 pairs spoke against
// it and it was dropped for the rest of the session, although the trial itself was taken back. Now a pair
// measured while one of our own experiments changes the picture (or within `settle_ms` after it ends, the
// pairs still in flight) is set aside: it neither speaks for nor against the camera. A trial that stays live
// longer than `longest_aside_ms` stops shielding it (a stuck experiment must never keep a wrong camera). A
// camera dropped while it was not shielded stays dropped as before. If one was dropped while an experiment
// was live (only possible past that limit), the end of that experiment gives it one new hearing, counted
// with the scenes' hearings. A camera the pictures really contradict is still dropped (see below for how long that takes).
// VARIANT: camera/own-trials-not-evidence
//
// A disagreement that lasts in time, and a dropped camera that is kept scoring (2026-12-11, the tester's WWII run of
// efa62198, pid 35836): the camera agreed on 858 speaking pairs, then 12 pairs against in 0.19 s with no trial live
// dropped it for the whole session, and every frame after it was measured without it. The old rule counted
// PAIRS (12 of the newest 16), so a fifth of a second at 60 fps was enough, and only a new scene could bring the
// camera back. Now:
//   - The votes of the last `window_ms` are kept, by time. The camera is contradicted while at least
//     `drop_share` of them (and `min_votes` at least) are against it, and it is dropped only when it has been
//     contradicted without a break for `drop_ms`. A brief moment (a quick turn the camera leads or lags) does
//     not drop it; a camera the pictures really contradict is still dropped, in one to two seconds.
//   - A dropped camera keeps being scored: each measured pair compares the camera's movement with the
//     pictures' own whole-picture movement (core/camera_shadow_vote.hpp). It is taken back once at most
//     `readmit_share` of the window's votes are against it, without a break, for `readmit_ms`, and not before
//     a holding time after the drop. The holding time starts at `hold_ms` and doubles with each drop, up to
//     `hold_max_ms`, so the camera cannot flip back and forth.
// Pairs our own experiments change are set aside for both kinds of vote, as before.
// VARIANT: camera/disagreement-lasts-in-time
// VARIANT: camera/kept-scoring-when-dropped
//
// Portable, no host calls: the hosts feed it the flow's own counters (j2/compute_flow Stats::sum).
// VARIANT: camera/judged-by-pictures
#include <cstdint>

namespace na::referee {

// VARIANT: camera/verify-after-pose-jump
// A pose may stay on the wrong camera for several frames after a jump. Keep
// using measured motion until two consecutive picture pairs support it again.
class CameraCutRecovery {
public:
    void Hold(uint64_t frame)
    {
        cut_frame_ = frame;
        last_pair_ = 0;
        agreeing_ = 0;
        in_time_ = true;
    }

    bool Pending() const { return cut_frame_ != 0; }

    bool Observe(uint64_t frame, bool agrees)
    {
        if (!Pending() || frame <= cut_frame_ || frame <= last_pair_) return false;
        agreeing_ = agrees ? (frame == last_pair_ + 1 ? agreeing_ + 1 : 1) : 0;
        last_pair_ = frame;
        // Pictures of which nobody can say how they move as a whole (someone walks right before the camera, smoke) agree with
        // nothing for as long as they last. A camera that is really wrong is dropped by its own votes (CameraTrust) in a second.
        const bool in_time = agreeing_ >= 2;
        if (!in_time && frame - cut_frame_ < kLongest) return false;
        *this = {};
        in_time_ = in_time;
        return true;
    }
    // After Observe said true: two pairs agreed. False: the hold ended because it had lasted long enough.
    bool Agreed() const { return in_time_; }
    static constexpr uint64_t kLongest = 30; // pictures

private:
    bool in_time_ = true;
    uint64_t cut_frame_ = 0;
    uint64_t last_pair_ = 0;
    unsigned agreeing_ = 0;
};

class CameraTrust {
public:
    struct Config {
        float judged_min = 0.20f;   // a pair speaks only when the pictures could judge this share of the screen
        float contradicted = 0.50f; // corrected / judged at or above this: the pair speaks against the camera
        // false: the rule before 2026-12-11, kept as its variant: `needed` of the newest `window` speaking pairs
        // against drop the camera at once, and a dropped camera is only heard again at a new scene or trial end.
        bool in_time = true;
        unsigned window = 16, needed = 12;
        uint64_t window_ms = 1000;  // the votes kept, by age
        unsigned min_votes = 8;     // fewer votes than this in the window: no verdict either way
        float drop_share = 0.75f;   // the camera is contradicted while at least this share of the window is against it
        uint64_t drop_ms = 1000;    // contradicted without a break this long: dropped
        float readmit_share = 0.10f;// a dropped camera agrees while at most this share of the window is against it
        uint64_t readmit_ms = 2000; // agreeing without a break this long: taken back
        uint64_t hold_ms = 3000;    // a dropped camera is not taken back sooner than this after the drop,
        uint64_t hold_max_ms = 30000; // doubled with each drop up to this
        unsigned hearings = 3;      // drops after which no new scene brings the camera back (it can still earn its way back)
        uint64_t settle_ms = 500;   // after our own experiment ends, pairs this young are still its pictures
        uint64_t longest_aside_ms = 60000; // an experiment live longer than this no longer shields the camera
    };
    struct Account {
        uint64_t pairs = 0, speaking = 0, against = 0; // every pair fed; those that could judge; those against the camera
        uint64_t drops = 0, rehearings = 0;
        uint64_t set_aside = 0;     // pairs not counted: measured while our own experiment changed the picture
        uint64_t after_trial = 0;   // of the rehearings, those given when our own experiment ended
        uint64_t readmitted = 0;    // of the rehearings, those the camera earned by agreeing again while dropped
        uint64_t shadow_speaking = 0, shadow_against = 0; // votes on the camera while it was dropped
        float last_share = 0;                         // corrected / judged of the newest speaking pair
        float drop_share = 0;                         // the share of the pair that completed the drop
        unsigned window_votes = 0, window_against = 0; // the window at the newest vote
        uint64_t run_ms = 0;        // how long the current verdict has held (contradicted while trusted, agreeing while dropped)
        uint64_t hold_ms = 0;       // the holding time of the current drop
    };

    CameraTrust() = default;
    explicit CameraTrust(const Config& c) : cfg_(c) {}

    // Count one retired pair measured against the trusted camera, with its own coverage and correction share.
    // Returns true when this pair completed a drop.
    bool Pair(uint64_t corrected, uint64_t agreed, uint64_t pixels, uint64_t now_ms)
    {
        if (!pixels) return false;
        ++acc_.pairs;
        if (!trusted_) return false;
        const uint64_t judged = corrected + agreed;
        if (float(judged) < cfg_.judged_min * float(pixels)) return false; // nothing moved, or nothing could be measured
        const float share = float(corrected) / float(judged);
        acc_.last_share = share;
        const bool against = share >= cfg_.contradicted;
        ++acc_.speaking;
        if (against) ++acc_.against;
        Add(now_ms, against);
        if (!cfg_.in_time) {
            if (acc_.window_against < cfg_.needed) return false;
        } else {
            const bool contradicted = acc_.window_votes >= cfg_.min_votes && float(acc_.window_against) >= cfg_.drop_share * float(acc_.window_votes);
            if (!Run(contradicted, now_ms) || acc_.run_ms < cfg_.drop_ms) return false;
        }
        trusted_ = false;
        ++acc_.drops;
        acc_.drop_share = share;
        dropped_at_ = now_ms;
        const unsigned doublings = acc_.drops - 1 < 16 ? unsigned(acc_.drops - 1) : 16u;
        const uint64_t hold = cfg_.hold_ms << doublings;
        acc_.hold_ms = hold < cfg_.hold_max_ms && hold >= cfg_.hold_ms ? hold : cfg_.hold_max_ms;
        Clear();
        return true;
    }

    // One vote on a DROPPED camera (core/camera_shadow_vote.hpp): `speaks`, `against` as that vote says.
    // Returns true when the camera is taken back.
    bool Shadow(bool speaks, bool against, uint64_t now_ms)
    {
        if (trusted_ || !speaks) return false;
        ++acc_.shadow_speaking;
        if (against) ++acc_.shadow_against;
        Add(now_ms, against);
        if (!cfg_.in_time) return false;
        const bool agreeing = acc_.window_votes >= cfg_.min_votes && float(acc_.window_against) <= cfg_.readmit_share * float(acc_.window_votes);
        if (!Run(agreeing, now_ms) || acc_.run_ms < cfg_.readmit_ms || now_ms < dropped_at_ + acc_.hold_ms) return false;
        Rehear();
        ++acc_.readmitted;
        return true;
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
        const bool dropped = Pair(corrected, agreed, pixels, now_ms);
        if (dropped && live) dropped_in_trial_ = true;
        return dropped;
    }

    // A vote on a dropped camera with our own experiment's state: set aside when shielded, else as Shadow().
    bool ShadowDuring(bool speaks, bool against, bool live, uint64_t since, uint64_t ended, uint64_t now_ms)
    {
        if (trusted_ || !speaks) return false;
        if (Shielded(live, since, ended, now_ms)) { ++acc_.set_aside; return false; }
        return Shadow(speaks, against, now_ms);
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
    // Dropped, and no new scene will bring it back (it can still earn its way back by agreeing).
    bool Final() const { return !trusted_ && acc_.drops >= cfg_.hearings; }
    // Dropped, and the holding time has not passed yet.
    bool Holding(uint64_t now_ms) const { return !trusted_ && now_ms < dropped_at_ + acc_.hold_ms; }
    const Account& Told() const { return acc_; }
    const Config& Rules() const { return cfg_; }

private:
    static constexpr unsigned kRing = 512; // more votes than a window holds at any frame rate a game runs at
    struct Vote { uint64_t t; bool against; };
    void Add(uint64_t now_ms, bool against)
    {
        // Votes older than the window leave it (and any vote stamped later than now: a clock step back).
        // The rule before 2026-12-11 keeps the newest `window` votes, whatever their age.
        const unsigned keep = cfg_.window < kRing ? (cfg_.window ? cfg_.window : 1u) : kRing;
        while (count_ && (cfg_.in_time ? votes_[first_].t + cfg_.window_ms <= now_ms || votes_[first_].t > now_ms : count_ >= keep)) {
            first_ = (first_ + 1) % kRing;
            --count_;
        }
        if (count_ == kRing) { first_ = (first_ + 1) % kRing; --count_; }
        votes_[(first_ + count_) % kRing] = {now_ms, against};
        ++count_;
        unsigned a = 0;
        for (unsigned i = 0; i < count_; ++i) a += votes_[(first_ + i) % kRing].against ? 1u : 0u;
        acc_.window_votes = count_;
        acc_.window_against = a;
    }
    // The verdict of this vote; true while it has held without a break (acc_.run_ms: for how long).
    bool Run(bool holds, uint64_t now_ms)
    {
        if (!holds) { run_since_ = 0; acc_.run_ms = 0; return false; }
        if (!run_since_) run_since_ = now_ms ? now_ms : 1;
        acc_.run_ms = now_ms >= run_since_ ? now_ms - run_since_ : 0;
        return true;
    }
    void Clear()
    {
        first_ = count_ = 0;
        run_since_ = 0;
        acc_.run_ms = 0;
        acc_.window_votes = acc_.window_against = 0;
    }
    void Rehear()
    {
        trusted_ = true;
        Clear();
        dropped_in_trial_ = false;
        ++acc_.rehearings;
    }
    Config cfg_{};
    Account acc_{};
    Vote votes_[kRing] = {};
    unsigned first_ = 0, count_ = 0;
    uint64_t run_since_ = 0, dropped_at_ = 0;
    bool trusted_ = true;
    bool dropped_in_trial_ = false;
};

} // namespace na::referee
