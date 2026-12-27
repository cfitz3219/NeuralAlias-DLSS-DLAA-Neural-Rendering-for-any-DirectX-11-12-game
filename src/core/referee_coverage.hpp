#pragma once
#include "core/referee_ledger.hpp"

// VARIANT: referee/coverage-trial (coordinator 2026-11-27)
// The Referee moves scene draws left off the jitter onto the frame's sample, one class at a time, only after two
// windows with too many edges off the jitter, or one such window with a confirmed visible wobble (the tester's 0f63301 Hearts of Iron IV run: the share of
// edges not following the jitter was 0.01-0.3 % in quiet stretches and 1-2.8 % exactly while 2 to 20 scene-colour
// draws a frame were left off the jitter, the "fuzzy, noisy, comes and goes" picture).
//
// What is measured, per Referee window (a few seconds of sampled frame pairs):
//   share   the Referee's unjittered-edge share: points whose picture did not shift with the jitter DLSS was told,
//           over the points where the jitter shows (follows + reverse + none), judged windows only, less the share
//           that chance alone explains (UnjitteredShare). Only points at rest in the view (since 2026-12-27);
//   black   the dropout watch's pairs where surfaces dropped to black or came back, and the cells black on both
//           frames of a pair (lasting black), per pair;
//   left    the host's scene-colour draws left off the jitter this window, by class.
// A trial: one class moved onto the sample, one window to settle, then two measured windows. It is kept when the
// share drops to at most 75 % of what it was and below the threshold (or by 0.2 points), with no new black
// (transition or lasting); otherwise the class goes back on the game's grid. New black, looked for on every pair, or
// repeated jitter entering the camera correction takes it back at once. Full-screen passes are tried last, only while the measure still fails after every other class. A
// class put back is not tried again for some minutes (a zoom level or map mode may differ by then). Classes the
// host leaves still on purpose are never in the list: draws after the hand-over (not part of what DLSS resolves)
// and draws whose own signature was put back before (the host keeps those per draw signature).
// The jitter's strength is never changed (referee/no-strength-reduction).
//
// 2026-12-03:
//   - A class put back again and again waits 5, 10, 20, then 40 minutes (black counts double): before, a class
//     that turned surfaces black was moved again every five minutes for as long as the game ran.
//   - Pictures where black is normal (night, space; the frame kind's trait dark): things moving in front of a
//     black background change black cells all the time, so every trial was taken back "for black" and such a
//     game could never have a class kept. There, only flashes of black count (an onset answered by a return
//     within a few pairs, core/referee_dropout.hpp FlashCount), against the flashes the scene had before.
//   - What goes with the game picture to its next scene (CoverageCarry) now includes the classes put back, with
//     the time each still has to wait, so DLAA off and on does not try a harmful class again at once.
//
// VARIANT: referee/missing-proof-is-not-failure (2026-12-27)
// Until now a class also had to pass a statistical test at 99.5 % over its two measured windows. Two windows can hardly
// ever pass it (a repair that takes away nine tenths of the wobble passed 9 times in 100), so in 84 logs of real games no
// class was ever kept, though 5 of 17 had met the rule above. A repair that shows is worth keeping: a class kept for
// nothing does no harm by itself, and one that harms is taken back at once. So:
//   - the rule above decides alone, over windows in which both the jitter and the black were measured;
//   - "harmed", "changed nothing" and "could not be measured" are three answers. Only harm keeps the draws themselves on
//     the game's grid for good. Nothing gained waits minutes (below); not measured waits 30 s, 1, 2, 5 minutes;
//   - a class can be kept because the scene happened to calm down. When the share is high again later and no other class
//     is waiting, a kept class is checked: off, then on again, two windows each. One that does not take away a fifth of
//     the share goes back. The check never runs in a quiet picture, so a repair that works is left alone.
//
// VARIANT: referee/still-share (2026-12-27)
//   - The share is taken on points at rest only (core/referee.hpp, eyes-for-a-still-view). In a healthy moving scene 1 to
//     11 % of the edges look as if they stood off the jitter, more than the repair of a real fault takes away. A window
//     without enough points at rest is not judged.
//   - A window that was not judged, or one whose independent checks failed once, neither answers nor wipes what was
//     measured before it: a check that fails in two windows of a trial ends it. (Two healthy windows of 16 fail one.)
//   - Kept at 75 % of what it was or less (it was 60 %): a class is often only one part of what stands off the jitter.
//   - Nothing gained waits 1, 2, 4, 10 minutes. Trying for nothing costs the picture nothing.

#include <array>
#include <cstdint>
#include <cstdio>

namespace na::referee {

// 2026-12-11 (core/screen_depth_reader.hpp): two classes for a full-screen pass that reads the scene depth onto a side
// picture with no depth bound (fog, atmosphere): give it the game's real depth, or move it (not its copy-back) onto the
// sample. Added at the end so a saved Referee memory keeps its meaning. Tried after every other class, before full_screen.
enum class LeftClass : uint8_t { OtherTarget, OwnViewport, RuleOff, StationarySource, Deferred, Other, FullScreen,
                                 DepthReaderRealDepth, DepthReaderOnSample, Count };
constexpr unsigned kLeftClasses = unsigned(LeftClass::Count);
inline const char* LeftClassName(unsigned c)
{
    constexpr const char* names[kLeftClasses] = {"other_target", "own_viewport", "rule_off", "stationary_source", "deferred",
                                                 "other", "full_screen", "depth_reader_real_depth", "depth_reader_on_sample"};
    return c < kLeftClasses ? names[c] : "none";
}

// Hard edges and fine repeating detail match a wrong place nearly as well as the right one: in a test scene where every
// draw is on the jitter, 3 to 5 % of the points were taken for standing still. Such a point is as easily taken for one that
// moved AGAINST the jitter, which nothing real does while most points follow it. So those give the measure of chance.
inline float UnjitteredShare(uint32_t follows, uint32_t reverse, uint32_t none)
{
    return none > reverse ? float(none - reverse) / float(follows + reverse + none) : 0.f;
}

struct CoverageWindow {
    bool failed_check = false;     // independent motion, presentation, or reversed jitter check failed
    bool confirmed_wobble = false; // same delivered detail vibrated with jitter in two independent observations: one window is enough then
    bool judged = false;            // the jitter was measured (enough points, vectors not wrong, the picture matches)
    float share = 0;                // unjittered-edge share, 0..1
    float black_events = 0;         // pairs with a black onset or return, per measured pair
    float black_cells = 0;          // cells black on both frames of a pair, per measured pair
    bool black_measured = true;     // there was a pair to look for black on: without one nothing can be kept
    std::array<uint64_t, kLeftClasses> left{}; // scene-colour draws left off the jitter by class, this window
    bool dark = false;              // the frame kind: black is the picture here (core/referee_kind.hpp, trait dark)
    float black_flashes = 0;        // flashes of black (FlashCount), per measured pair
};

// What a scene's trial hands to the next scene of the same game picture.
struct CoverageCarry {
    uint32_t kept = 0;                                  // classes proved on the sample
    std::array<uint64_t, kLeftClasses> still_until{};   // classes put back: not tried before this time (ms)
    std::array<uint8_t, kLeftClasses> put_backs{};      // times each class was put back in a row
    std::array<uint8_t, kLeftClasses> unclear{};        // trials in a row that could not be measured
    float black_events = 0, black_cells = 0, black_flashes = 0; // the black the scene had, in quiet windows
    bool Any() const
    {
        for (unsigned c = 0; c < kLeftClasses; ++c) if (put_backs[c]) return true;
        return kept != 0;
    }
};

class CoverageTrial {
public:
    static constexpr float kThreshold = .006f;   // above 0.6 %: quiet stretches measured 0.01-0.3 %, noisy ones 1-2.8 %
    static constexpr uint64_t kEvidenceMs = 15000; // at most two normal sampling windows plus scheduling slack
    static constexpr unsigned kTrialWindows = 2; // measured windows after the settling one
    static constexpr uint64_t kRetryMs = 5 * 60 * 1000;
    static constexpr unsigned kRetryGrowth = 3;  // 5, 10, 20, then 40 minutes for a class that did harm again and again
    static constexpr float kKeepAt = .75f, kKeepLess = .002f; // kept when the share falls to this part of it, by this much
    static constexpr uint64_t kCheckAfterMs = 60 * 1000; // a kept class is left alone this long before it can be checked
    static constexpr float kFlashMore = .05f;    // flashes of black a pair above the baseline that count as new black
    enum class Phase : uint8_t { Watch, Settle, Trial };
    enum class Verdict : uint8_t { Unknown, Move, Still };
    enum class Ended : uint8_t { Kept, NoGain, Unclear, Harm };

    Phase Current() const { return phase_; }
    const char* Name() const
    {
        if (check_ == Check::Off) return phase_ == Phase::Settle ? "check_off_settle" : "check_off";
        if (check_ == Check::On) return phase_ == Phase::Settle ? "check_on_settle" : "check_on";
        return phase_ == Phase::Watch ? "watch" : phase_ == Phase::Settle ? "settle" : "trial";
    }
    // Classes on the sample: kept ones, and the one on trial (a kept class being checked is off it for a moment).
    uint32_t MoveMask() const
    {
        const uint32_t kept = KeptMask();
        return trial_ < 0 ? kept : check_ == Check::Off ? kept & ~(1u << unsigned(trial_)) : kept | (1u << unsigned(trial_));
    }
    // Kept classes only (not the one on trial).
    uint32_t KeptMask() const
    {
        uint32_t m = 0;
        for (unsigned c = 0; c < kLeftClasses; ++c) if (verdict_[c] == Verdict::Move) m |= 1u << c;
        return m;
    }
    // A new scene of the same game picture (another level of the game, DLAA switched off and on, a change the
    // scene's identity does not survive) starts with the classes the scene before it had proved, instead of
    // with nothing: before, the proof was dropped with the scene and the noise it had removed came back until
    // every class had been tried again. Carried classes are on probation for kCarryWindows windows: black
    // (which the earlier scene did not have with them moved) puts all of them back to "not tried", and the
    // ordinary trial then proves each one afresh.
    static constexpr unsigned kCarryWindows = 2;
    void Carry(uint32_t kept_mask)
    {
        CoverageCarry from;
        from.kept = kept_mask;
        Carry(from, 0);
    }
    // The whole hand-over: proved classes on probation (black is compared with what the scene before had with
    // them moved), classes put back keep waiting for what is left of their time, and the count of put-backs
    // goes on, so the waits keep growing across scenes.
    void Carry(const CoverageCarry& from, uint64_t now_ms)
    {
        carried_ = 0;
        for (unsigned c = 0; c < kLeftClasses; ++c) {
            put_backs_[c] = from.put_backs[c];
            unclear_[c] = from.unclear[c];
            if (verdict_[c] != Verdict::Unknown) continue;
            if ((from.kept >> c) & 1u) { verdict_[c] = Verdict::Move; still_until_[c] = now_ms + kCheckAfterMs; carried_ |= 1u << c; }
            else if (from.still_until[c] > now_ms) { verdict_[c] = Verdict::Still; still_until_[c] = from.still_until[c]; }
        }
        probation_ = carried_ ? kCarryWindows : 0;
        carry_black_events_ = from.black_events;
        carry_black_cells_ = from.black_cells;
        carry_black_flashes_ = from.black_flashes;
        if (carried_) why_ = "classes the scene before this one had proved are kept on the sample, on probation";
    }
    CoverageCarry CarryOut() const
    {
        CoverageCarry out;
        out.kept = KeptMask();
        for (unsigned c = 0; c < kLeftClasses; ++c) {
            out.put_backs[c] = put_backs_[c];
            out.unclear[c] = unclear_[c];
            if (verdict_[c] == Verdict::Still) out.still_until[c] = still_until_[c];
        }
        out.black_events = seen_black_events_;
        out.black_cells = seen_black_cells_;
        out.black_flashes = seen_black_flashes_;
        return out;
    }
    uint32_t Carried() const { return carried_; }
    unsigned PutBacks(unsigned c) const { return c < kLeftClasses ? put_backs_[c] : 0; }
    uint64_t StillUntil(unsigned c) const { return c < kLeftClasses && verdict_[c] == Verdict::Still ? still_until_[c] : 0; }
    int TrialClass() const { return trial_; }
    Verdict VerdictOf(unsigned c) const { return c < kLeftClasses ? verdict_[c] : Verdict::Unknown; }
    // The Referee's coordinator (core/referee_coordinator.hpp): whether an experiment may begin on the next
    // sample. Told no, the judge keeps watching and keeps its evidence, and says that it was held back.
    void Allow(bool may_begin) { may_begin_ = may_begin; }
    bool HeldBack() const { return held_back_; }
    // Earlier launches order the candidates. Only a comparison in this
    // launch can move a class onto the jitter and keep it there.
    void SetHints(uint32_t preferred, uint32_t avoided)
    {
        preferred_ = preferred;
        avoided_ = avoided;
    }

    // The time for a comparison ran out: that says nothing about the class.
    bool CancelTrial(uint64_t now_ms)
    {
        if (trial_ < 0) return false;
        if (check_ != Check::None) return CheckOver(now_ms, "the check ran out of time without enough measured windows");
        return TakeBack(now_ms, CoverageWindow{}, "the comparison ran out of time without enough measured windows", Ended::Unclear);
    }
    bool RejectMotion(uint64_t now_ms)
    {
        if (trial_ < 0) return false;
        if (check_ == Check::Off) return CheckOver(now_ms, "the camera correction changed while the class was off the sample");
        return TakeBack(now_ms, CoverageWindow{}, "the camera correction followed the experimental jitter", Ended::Harm);
    }
    // One measured pair of frames taken under the present trial. Black is looked for here too, so that it is on the
    // screen for about two pairs and not for a whole window. Returns true when the class was taken back.
    bool NotePair(bool black_event, float black_cells, bool black_flash, bool dark, uint64_t now_ms)
    {
        if (trial_ < 0 || check_ == Check::Off) return false;
        ++pairs_;
        pair_events_ += black_event ? 1.f : 0.f;
        pair_cells_ += black_cells;
        pair_flashes_ += black_flash ? 1.f : 0.f;
        if (pairs_ < 2) return false;
        const float n = float(pairs_);
        CoverageWindow w;
        w.judged = true;
        w.dark = dark;
        w.share = base_share_;
        w.black_events = pair_events_ / n;
        w.black_cells = pair_cells_ / n;
        w.black_flashes = pair_flashes_ / n;
        // The marks of a whole window (Blacked), and because these are few pairs an excess of more than one or two of them.
        const bool black = dark ? w.black_flashes >= base_black_flashes_ + kFlashMore && pair_flashes_ >= base_black_flashes_ * n + 2.f
                                : (w.black_events >= base_black_events_ + .5f && pair_events_ >= base_black_events_ * n + 2.5f) ||
                                      w.black_cells >= 1.5f * base_black_cells_ + 3.f;
        return black && TakeBack(now_ms, w, BlackWhat(w, phase_ == Phase::Settle), Ended::Harm, true);
    }
    // The last experiment was a check of a kept class: it ends with the value it began with when all is well.
    bool LastWasCheck() const { return last_check_; }
    // The last class was put back because it did harm: only then its draws stay on the game's grid from now on.
    bool LastHarm() const { return last_harm_; }
    const char* Why() const { return why_; }
    float Baseline() const { return base_share_; }
    float Measured() const { return measured_; }
    // The last decision: class, kept or put back; `decisions` counts them (the host promotes or demotes the draw
    // signatures it moved during the trial on each new decision).
    int LastClass() const { return last_class_; }
    bool LastKept() const { return last_kept_; }
    uint64_t Decisions() const { return decisions_; }
    // Times the share stayed high with no class left to try: the fault lies outside every class the host counts.
    uint64_t Unexplained() const { return unexplained_; }

    // One Referee window. Returns true when the phase or the moved classes changed (the caller logs and publishes).
    bool Observe(const CoverageWindow& w, uint64_t now_ms, TrialPermission permit = {})
    {
        held_back_ = false;
        for (unsigned c = 0; c < kLeftClasses; ++c)
            if (verdict_[c] == Verdict::Still && now_ms >= still_until_[c]) verdict_[c] = Verdict::Unknown;
        // The black a scene shows in quiet windows (nothing on trial): what the next scene's probation compares with.
        if (w.judged && trial_ < 0) {
            const float keep = seen_black_n_ ? .7f : 0.f;
            seen_black_events_ = keep * seen_black_events_ + (1.f - keep) * w.black_events;
            seen_black_cells_ = keep * seen_black_cells_ + (1.f - keep) * w.black_cells;
            seen_black_flashes_ = keep * seen_black_flashes_ + (1.f - keep) * w.black_flashes;
            seen_black_n_ = true;
        }
        if (probation_) {
            // No baseline of this scene yet: black beyond what the scene before had with these classes moved counts
            // (the dropout watch owns black that was there before). In a dark picture only flashes of black count.
            const bool black = w.dark ? w.black_flashes >= carry_black_flashes_ + kFlashMore
                                      : w.black_events >= carry_black_events_ + .5f || w.black_cells >= carry_black_cells_ + 3.f;
            if (black) {
                for (unsigned c = 0; c < kLeftClasses; ++c) if ((carried_ >> c) & 1u) verdict_[c] = Verdict::Unknown;
                std::snprintf(why_buf_, sizeof why_buf_, "classes carried from the scene before (mask 0x%02x) put back: surfaces dropped to black "
                              "or stayed black in this scene (onsets/returns %.2f a pair, lasting black cells %.2f); each is tried afresh",
                              carried_, w.black_events, w.black_cells);
                why_ = why_buf_;
                carried_ = 0;
                probation_ = 0;
                return true;
            }
            if (w.judged && !--probation_) carried_ = 0;
            if (probation_) return false; // isolate carried decisions before moving another class
        }
        // A failed check can leave jitter unmeasurable. Never wait for
        // the missing metric while the changed draws are still on screen.
        if (w.failed_check) {
            if (trial_ < 0 || ++failed_n_ < 2) return false;
            if (check_ == Check::Off) return CheckOver(now_ms, "motion, delivery or jitter direction failed twice with the class off the sample");
            return TakeBack(now_ms, w, "motion, delivery or jitter direction failed twice during the trial", Ended::NoGain);
        }
        switch (phase_) {
        case Phase::Watch: {
            // Two windows in a row, or one when the same detail was seen to vibrate with the jitter.
            if (!w.judged) return false;
            if (!(w.share >= kThreshold)) { previous_ = {}; return false; }
            const CoverageWindow before = previous_;
            const bool recent = before.judged && now_ms >= previous_ms_ && now_ms - previous_ms_ <= kEvidenceMs;
            previous_ = w;
            previous_ms_ = now_ms;
            if (!recent && !w.confirmed_wobble) return false;
            const CoverageWindow& first = recent ? before : w;
            const int c = Next(w);
            const int kept = c < 0 ? Suspect(now_ms) : -1;
            const float base = .5f * (first.share + w.share);
            if (c < 0 && kept < 0) {
                std::snprintf(why_buf_, sizeof why_buf_, "unjittered-edge share %.2f %% above %.2f %%, but no class of draws left off the "
                              "jitter is waiting for a trial (all tried, put back for now, or none left this window)",
                              base * 100.f, kThreshold * 100.f);
                why_ = why_buf_;
                ++unexplained_; // the host is asked who painted the pixels (core/referee_painter.hpp)
                previous_ = {};
                const bool changed = !said_none_;
                said_none_ = true;
                return changed;
            }
            if (!may_begin_ || !permit.Begin()) { held_back_ = true; return false; }
            previous_ = {};
            said_none_ = false;
            // The retained recipe may only restore classes that still have
            // a valid proof in this scene. Never revive an invalidated class.
            kept_before_ = kept >= 0 ? KeptMask() : uint32_t(permit.Restore(KeptMask())) & KeptMask();
            trial_ = kept >= 0 ? kept : c;
            check_ = kept >= 0 ? Check::Off : Check::None;
            base_share_ = base;
            base_black_events_ = .5f * (first.black_events + w.black_events);
            base_black_cells_ = .5f * (first.black_cells + w.black_cells);
            base_black_flashes_ = .5f * (first.black_flashes + w.black_flashes);
            Fresh();
            if (kept >= 0)
                std::snprintf(why_buf_, sizeof why_buf_, "unjittered-edge share %.2f %% above %.2f %% again with %s on the sample: "
                              "checking whether it still helps, off and then on again", base_share_ * 100.f, kThreshold * 100.f, LeftClassName(unsigned(kept)));
            else
                std::snprintf(why_buf_, sizeof why_buf_, "%sunjittered-edge share %.2f %% above %.2f %% with %llu draws a window left off the jitter "
                              "as %s: trying them on the sample", w.confirmed_wobble || before.confirmed_wobble ? "confirmed visible wobble and " : "",
                              base_share_ * 100.f, kThreshold * 100.f, static_cast<unsigned long long>(w.left[unsigned(c)]), LeftClassName(unsigned(c)));
            why_ = why_buf_;
            return true;
        }
        case Phase::Settle:
            if (check_ != Check::Off && Blacked(w)) return TakeBack(now_ms, w, BlackWhat(w, true), Ended::Harm, true);
            if (!w.judged) return false; // a window with no measurement settles nothing: wait for a judged one
            phase_ = Phase::Trial;
            return true;
        case Phase::Trial: {
            if (check_ != Check::Off && Blacked(w)) return TakeBack(now_ms, w, BlackWhat(w, false), Ended::Harm, true);
            if (!w.judged || !w.black_measured) return false;
            sum_share_ += w.share;
            sum_black_events_ += w.black_events;
            sum_black_cells_ += w.black_cells;
            ++measured_n_;
            if (check_ != Check::None) return Checked(now_ms, w);
            const char* const too_little = "the unjittered-edge share did not drop enough across comparable windows";
            if (sum_share_ > kKeepAt * base_share_ * float(kTrialWindows)) return TakeBack(now_ms, w, too_little, Ended::NoGain); // the rest cannot mend it
            if (measured_n_ < kTrialWindows) return false;
            measured_ = sum_share_ / float(measured_n_);
            if (!(measured_ < kThreshold || base_share_ - measured_ >= kKeepLess)) return TakeBack(now_ms, w, too_little, Ended::NoGain);
            const unsigned c = unsigned(trial_);
            if (c >= kLeftClasses) return false;
            verdict_[c] = Verdict::Move;
            put_backs_[c] = unclear_[c] = checks_[c] = 0;
            still_until_[c] = now_ms + kCheckAfterMs;
            std::snprintf(why_buf_, sizeof why_buf_, "%s kept on the sample: unjittered-edge share %.2f %% -> %.2f %%, no new black "
                          "(onsets/returns %.2f -> %.2f a pair, lasting black cells %.2f -> %.2f)", LeftClassName(c),
                          base_share_ * 100.f, measured_ * 100.f, base_black_events_, sum_black_events_ / float(measured_n_),
                          base_black_cells_, sum_black_cells_ / float(measured_n_));
            why_ = why_buf_;
            Decide(int(c), Ended::Kept);
            return true;
        }
        }
        return false;
    }

private:
    bool Blacked(const CoverageWindow& w) const
    {
        // A dark picture: cells turn black and back all the time as things move, and lasting black is the picture.
        if (w.dark) return w.black_flashes >= base_black_flashes_ + kFlashMore;
        return w.black_events >= base_black_events_ + .5f || w.black_cells >= base_black_cells_ + 3.f;
    }
    // A new stretch of measuring: nothing summed, nothing settled.
    void Fresh()
    {
        sum_share_ = sum_black_events_ = sum_black_cells_ = measured_ = 0;
        pair_events_ = pair_cells_ = pair_flashes_ = 0;
        measured_n_ = pairs_ = failed_n_ = 0;
        phase_ = Phase::Settle;
    }
    // A kept class to look at again: the one that has waited longest since its proof or its last check.
    int Suspect(uint64_t now_ms) const
    {
        int found = -1;
        for (unsigned c = 0; c < kLeftClasses; ++c)
            if (verdict_[c] == Verdict::Move && now_ms >= still_until_[c] && (found < 0 || still_until_[c] < still_until_[unsigned(found)])) found = int(c);
        return found;
    }
    // One measured window of a check: two with the class off, then two with it on again.
    bool Checked(uint64_t now_ms, const CoverageWindow& w)
    {
        if (measured_n_ < kTrialWindows) return false;
        const float mean = sum_share_ / float(measured_n_);
        if (check_ == Check::Off) {
            measured_ = mean;
            if (mean < kThreshold) return CheckOver(now_ms, "the picture is quiet with the class off the sample too: nothing to compare");
            base_share_ = mean;
            check_ = Check::On;
            Fresh();
            why_ = "the class is on the sample again: measuring the same share with it";
            return true;
        }
        if (mean > .8f * base_share_) return TakeBack(now_ms, w, "checked again: the share is about the same without the class on the sample", Ended::NoGain);
        measured_ = mean;
        return CheckOver(now_ms, "the share is clearly lower with the class on the sample");
    }
    // The check ends and the class stays on the sample. Asked again and again: after 5, 10, 20, then 40 minutes.
    bool CheckOver(uint64_t now_ms, const char* what)
    {
        const unsigned c = unsigned(trial_);
        if (c >= kLeftClasses) return false;
        still_until_[c] = now_ms + (kRetryMs << (checks_[c] < kRetryGrowth ? checks_[c] : kRetryGrowth));
        if (checks_[c] < 200) ++checks_[c];
        std::snprintf(why_buf_, sizeof why_buf_, "%s stays on the sample after a check: %s (share %.2f %% -> %.2f %%)", LeftClassName(c), what,
                      base_share_ * 100.f, measured_ * 100.f);
        why_ = why_buf_;
        Decide(int(c), Ended::Kept);
        return true;
    }
    static const char* BlackWhat(const CoverageWindow& w, bool settling)
    {
        if (w.dark) return settling ? "surfaces flashed black while settling (dark picture: only flashes of black are counted)"
                                    : "surfaces flashed black with the class moved (dark picture: only flashes of black are counted)";
        return settling ? "surfaces dropped to black or stayed black while settling" : "surfaces dropped to black or stayed black with the class moved";
    }
    bool TakeBack(uint64_t now_ms, const CoverageWindow& w, const char* what, Ended how, bool black = false)
    {
        const unsigned c = unsigned(trial_);
        if (c >= kLeftClasses) return false;
        preferred_ &= ~(1u << c);
        for (unsigned i = 0; i < kLeftClasses; ++i)
            if (verdict_[i] == Verdict::Move && !(kept_before_ & (1u << i))) verdict_[i] = Verdict::Unknown;
        verdict_[c] = Verdict::Still;
        uint64_t wait;
        if (how == Ended::Unclear) {
            constexpr uint64_t waits[] = {30000, 60000, 120000, 300000};
            wait = waits[unclear_[c] < 3 ? unclear_[c] : 3];
            if (unclear_[c] < 200) ++unclear_[c];
        } else if (how == Ended::NoGain) {
            constexpr uint64_t waits[] = {60000, 120000, 240000, 600000};
            wait = waits[put_backs_[c] < 3 ? put_backs_[c] : 3];
            if (put_backs_[c] < 200) ++put_backs_[c];
        } else {
            // Harm again and again: 5, 10, 20, then 40 minutes. Black is a fault the player sees, so it counts double.
            const unsigned count = put_backs_[c] + (black ? 1u : 0u);
            wait = kRetryMs << (count < kRetryGrowth ? count : kRetryGrowth);
            put_backs_[c] = uint8_t(put_backs_[c] + (black ? 2 : 1) > 200 ? 200 : put_backs_[c] + (black ? 2 : 1));
        }
        still_until_[c] = now_ms + wait;
        if (!w.judged && !black) {
            std::snprintf(why_buf_, sizeof why_buf_, "%s put back on the game's grid: %s, retry in %u seconds",
                          LeftClassName(c), what, unsigned(wait / 1000));
        } else std::snprintf(why_buf_, sizeof why_buf_, "%s put back on the game's grid: %s (share %.2f %% -> %.2f %%, onsets/returns %.2f -> %.2f a "
                      "pair, lasting black cells %.2f -> %.2f, flashes of black %.3f -> %.3f a pair); tried again in %u minutes",
                      LeftClassName(c), what, base_share_ * 100.f,
                      measured_n_ ? sum_share_ / float(measured_n_) * 100.f : w.share * 100.f, base_black_events_, w.black_events,
                      base_black_cells_, w.black_cells, base_black_flashes_, w.black_flashes, unsigned(wait / 60000));
        why_ = why_buf_;
        measured_ = measured_n_ ? sum_share_ / float(measured_n_) : w.share;
        Decide(int(c), how);
        return true;
    }
    void Decide(int c, Ended how)
    {
        last_class_ = c;
        last_kept_ = how == Ended::Kept;
        last_harm_ = how == Ended::Harm;
        last_check_ = check_ != Check::None;
        ++decisions_;
        trial_ = -1;
        check_ = Check::None;
        phase_ = Phase::Watch;
    }
    // Classes tried only once every ordinary class has had its turn, in this order: a depth-reading screen pass
    // with the game's real depth (changes no position), then moved onto the sample, then full-screen passes.
    static bool Late(unsigned c)
    {
        return c == unsigned(LeftClass::FullScreen) || c == unsigned(LeftClass::DepthReaderRealDepth) ||
               c == unsigned(LeftClass::DepthReaderOnSample);
    }
    int Next(const CoverageWindow& w) const
    {
        const auto ready = [&](unsigned c) { return verdict_[c] == Verdict::Unknown && w.left[c] > 0; };
        for (unsigned c = 0; c < kLeftClasses; ++c)
            if (!Late(c) && ((preferred_ >> c) & 1u) && ready(c)) return int(c);
        for (int pass = 0; pass < 2; ++pass) {
            int best = -1; // the class that has failed least here goes first
            for (unsigned c = 0; c < kLeftClasses; ++c) {
                if (Late(c) || !ready(c) || (pass == 0) == bool((avoided_ >> c) & 1u)) continue;
                if (best < 0 || put_backs_[c] < put_backs_[unsigned(best)]) best = int(c);
            }
            if (best >= 0) return best;
        }
        constexpr LeftClass late[] = {LeftClass::DepthReaderRealDepth, LeftClass::DepthReaderOnSample, LeftClass::FullScreen};
        for (const LeftClass c : late)
            if (ready(unsigned(c))) return int(c);
        return -1;
    }

    enum class Check : uint8_t { None, Off, On };
    Phase phase_ = Phase::Watch;
    Check check_ = Check::None;
    bool may_begin_ = true, held_back_ = false;
    std::array<Verdict, kLeftClasses> verdict_{};
    std::array<uint64_t, kLeftClasses> still_until_{};
    int trial_ = -1, last_class_ = -1;
    bool last_kept_ = false, last_harm_ = false, last_check_ = false, said_none_ = false;
    uint64_t decisions_ = 0, unexplained_ = 0;
    uint32_t preferred_ = 0, avoided_ = 0, carried_ = 0;
    uint32_t kept_before_ = 0;
    unsigned probation_ = 0;
    CoverageWindow previous_{};
    uint64_t previous_ms_ = 0;
    unsigned measured_n_ = 0, pairs_ = 0, failed_n_ = 0;
    std::array<uint8_t, kLeftClasses> put_backs_{}, unclear_{}, checks_{};
    float pair_events_ = 0, pair_cells_ = 0, pair_flashes_ = 0;
    float base_share_ = 0, base_black_events_ = 0, base_black_cells_ = 0, base_black_flashes_ = 0;
    float carry_black_events_ = 0, carry_black_cells_ = 0, carry_black_flashes_ = 0;
    float seen_black_events_ = 0, seen_black_cells_ = 0, seen_black_flashes_ = 0;
    bool seen_black_n_ = false;
    float sum_share_ = 0, sum_black_events_ = 0, sum_black_cells_ = 0, measured_ = 0;
    const char* why_ = "";
    char why_buf_[400] = "";
};

} // namespace na::referee
