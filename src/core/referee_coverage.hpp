#pragma once
#include "core/referee_ledger.hpp"
#include "core/referee_verdict.hpp"

// VARIANT: referee/coverage-trial (coordinator 2026-11-27)
// The Referee moves scene draws left off the jitter onto the frame's sample, one class at a time, only after repeated visible wobble
// and two windows with too many edges off the jitter (Cort's 0f63301 Hearts of Iron IV run: the share of
// edges not following the jitter was 0.01-0.3 % in quiet stretches and 1-2.8 % exactly while 2 to 20 scene-colour
// draws a frame were left off the jitter, the "fuzzy, noisy, comes and goes" picture).
//
// What is measured, per Referee window (a few seconds of sampled frame pairs):
//   share   the Referee's unjittered-edge share: points whose picture did not shift with the jitter DLSS was told,
//           over the points where the jitter shows (follows + reverse + none), judged windows only;
//   black   the dropout watch's pairs where surfaces dropped to black or came back, and the cells black on both
//           frames of a pair (lasting black), per pair;
//   left    the host's scene-colour draws left off the jitter this window, by class.
// A trial: one class moved onto the sample, one window to settle, then two measured windows. It is kept when the
// share drops to at most 60 % of what it was and below the threshold (or by 0.3 points), with no new black
// (transition or lasting); otherwise the class goes back on the game's grid. New black or repeated jitter entering the camera correction takes it back
// at once. Full-screen passes are tried last, only while the measure still fails after every other class. A
// class put back is not tried again for five minutes (a zoom level or map mode may differ by then). Classes the
// host leaves still on purpose are never in the list: draws after the hand-over (not part of what DLSS resolves)
// and draws whose own signature was put back before (the host keeps those per draw signature).
// The jitter's strength is never changed (referee/no-strength-reduction).
//
// 2026-12-03 (Cort: games not seen yet; on, off, on):
//   - A class put back again and again waits 5, 10, 20, then 40 minutes (black counts double): before, a class
//     that turned surfaces black was moved again every five minutes for as long as the game ran.
//   - Pictures where black is normal (night, space; the frame kind's trait dark): things moving in front of a
//     black background change black cells all the time, so every trial was taken back "for black" and such a
//     game could never have a class kept. There, only flashes of black count (an onset answered by a return
//     within a few pairs, core/referee_dropout.hpp FlashCount), against the flashes the scene had before.
//   - What goes with the game picture to its next scene (CoverageCarry) now includes the classes put back, with
//     the time each still has to wait, so DLAA off and on does not try a harmful class again at once.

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

struct CoverageWindow {
    bool failed_check = false;     // independent motion, presentation, or reversed jitter check failed
    bool confirmed_wobble = false; // same delivered detail vibrated with jitter in two independent observations
    bool judged = false;            // the jitter was measured (enough points, vectors not wrong, the picture matches)
    float share = 0;                // unjittered-edge share, 0..1
    float black_events = 0;         // pairs with a black onset or return, per measured pair
    float black_cells = 0;          // cells black on both frames of a pair, per measured pair
    std::array<uint64_t, kLeftClasses> left{}; // scene-colour draws left off the jitter by class, this window
    bool dark = false;              // the frame kind: black is the picture here (core/referee_kind.hpp, trait dark)
    float black_flashes = 0;        // flashes of black (FlashCount), per measured pair
};

// What a scene's trial hands to the next scene of the same game picture.
struct CoverageCarry {
    uint32_t kept = 0;                                  // classes proved on the sample
    std::array<uint64_t, kLeftClasses> still_until{};   // classes put back: not tried before this time (ms)
    std::array<uint8_t, kLeftClasses> put_backs{};      // times each class was put back in a row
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
    static constexpr unsigned kRetryGrowth = 3;  // 5, 10, 20, then 40 minutes for a class put back again and again
    static constexpr float kFlashMore = .05f;    // flashes of black a pair above the baseline that count as new black
    enum class Phase : uint8_t { Watch, Settle, Trial };
    enum class Verdict : uint8_t { Unknown, Move, Still };

    Phase Current() const { return phase_; }
    const char* Name() const { return phase_ == Phase::Watch ? "watch" : phase_ == Phase::Settle ? "settle" : "trial"; }
    // Classes on the sample: kept ones, and the one on trial.
    uint32_t MoveMask() const
    {
        uint32_t m = 0;
        for (unsigned c = 0; c < kLeftClasses; ++c) if (verdict_[c] == Verdict::Move) m |= 1u << c;
        if (trial_ >= 0) m |= 1u << unsigned(trial_);
        return m;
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
            if (verdict_[c] != Verdict::Unknown) continue;
            if ((from.kept >> c) & 1u) { verdict_[c] = Verdict::Move; carried_ |= 1u << c; }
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

    bool CancelTrial(uint64_t now_ms)
    {
        return trial_ >= 0 && TakeBack(now_ms, CoverageWindow{}, "the comparison expired", false);
    }
    bool RejectMotion(uint64_t now_ms)
    {
        return trial_ >= 0 && TakeBack(now_ms, CoverageWindow{}, "the camera correction followed the experimental jitter", false);
    }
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
            previous_ = {};
            return trial_ >= 0 && TakeBack(now_ms, w, "motion, delivery or jitter direction failed during the trial", false);
        }
        switch (phase_) {
        case Phase::Watch: {
            // A high share can come from intentional screen-space detail. Require a
            // second, independent observation of visible wobble in this scene.
            if (!w.judged || !(w.share >= kThreshold)) { previous_ = {}; return false; }
            const CoverageWindow before = previous_;
            const bool recent = before.judged && now_ms >= previous_ms_ && now_ms - previous_ms_ <= kEvidenceMs;
            previous_ = w;
            previous_ms_ = now_ms;
            if (!recent) return false;
            const bool confirmed = w.confirmed_wobble || before.confirmed_wobble;
            if (!may_begin_) { held_back_ = confirmed; return false; }
            const int c = Next(w);
            const float base = .5f * (before.share + w.share);
            if (c < 0) {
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
            if (!confirmed) return false;
            if (!permit.Begin()) { held_back_ = true; return false; }
            previous_ = {};
            evidence_ = {};
            evidence_.Baseline(before.share);
            evidence_.Baseline(w.share);
            said_none_ = false;
            // The retained recipe may only restore classes that still have
            // a valid proof in this scene. Never revive an invalidated class.
            kept_before_ = uint32_t(permit.Restore(KeptMask())) & KeptMask();
            trial_ = c;
            coordinated_ = permit.claim != nullptr;
            evidence_.Begin();
            base_share_ = base;
            base_black_events_ = .5f * (before.black_events + w.black_events);
            base_black_cells_ = .5f * (before.black_cells + w.black_cells);
            base_black_flashes_ = .5f * (before.black_flashes + w.black_flashes);
            sum_share_ = sum_black_events_ = sum_black_cells_ = 0;
            measured_n_ = 0;
            measured_ = 0;
            std::snprintf(why_buf_, sizeof why_buf_, "confirmed visible wobble and unjittered-edge share %.2f %% above %.2f %% with %llu draws a window left off the jitter "
                          "as %s: trying them on the sample", base_share_ * 100.f, kThreshold * 100.f,
                          static_cast<unsigned long long>(w.left[unsigned(c)]), LeftClassName(unsigned(c)));
            why_ = why_buf_;
            phase_ = Phase::Settle;
            return true;
        }
        case Phase::Settle:
            if (Blacked(w)) return TakeBack(now_ms, w, BlackWhat(w, true), true);
            if (!w.judged) return false; // a window with no measurement settles nothing: wait for a judged one
            phase_ = Phase::Trial;
            return true;
        case Phase::Trial: {
            if (Blacked(w)) return TakeBack(now_ms, w, BlackWhat(w, false), true);
            if (!w.judged) return false;
            sum_share_ += w.share;
            evidence_.Candidate(w.share);
            sum_black_events_ += w.black_events;
            sum_black_cells_ += w.black_cells;
            if (++measured_n_ < kTrialWindows) return false;
            measured_ = sum_share_ / float(measured_n_);
            const bool improved = measured_ <= .6f * base_share_ && (measured_ < kThreshold || base_share_ - measured_ >= .003f);
            const float needed = (std::max)(.4f * base_share_, (std::min)(.003f, base_share_ - kThreshold));
            if (!improved || (coordinated_ && verdict::Finish(evidence_.Measure(), needed) != verdict::Verdict::Keep))
                return TakeBack(now_ms, w, "the unjittered-edge share did not drop enough across comparable windows", false);
            const unsigned c = unsigned(trial_);
            if (c >= kLeftClasses) return false;
            verdict_[c] = Verdict::Move;
            put_backs_[c] = 0;
            std::snprintf(why_buf_, sizeof why_buf_, "%s kept on the sample: unjittered-edge share %.2f %% -> %.2f %%, no new black "
                          "(onsets/returns %.2f -> %.2f a pair, lasting black cells %.2f -> %.2f)", LeftClassName(c),
                          base_share_ * 100.f, measured_ * 100.f, base_black_events_, sum_black_events_ / float(measured_n_),
                          base_black_cells_, sum_black_cells_ / float(measured_n_));
            why_ = why_buf_;
            Decide(int(c), true);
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
    static const char* BlackWhat(const CoverageWindow& w, bool settling)
    {
        if (w.dark) return settling ? "surfaces flashed black while settling (dark picture: only flashes of black are counted)"
                                    : "surfaces flashed black with the class moved (dark picture: only flashes of black are counted)";
        return settling ? "surfaces dropped to black or stayed black while settling" : "surfaces dropped to black or stayed black with the class moved";
    }
    bool TakeBack(uint64_t now_ms, const CoverageWindow& w, const char* what, bool black)
    {
        const unsigned c = unsigned(trial_);
        if (c >= kLeftClasses) return false;
        preferred_ &= ~(1u << c);
        for (unsigned i = 0; i < kLeftClasses; ++i)
            if (verdict_[i] == Verdict::Move && !(kept_before_ & (1u << i))) verdict_[i] = Verdict::Unknown;
        verdict_[c] = Verdict::Still;
        // Put back again and again: 5, 10, 20, then 40 minutes. Black is a fault the player sees, so it counts double.
        const unsigned count = put_backs_[c] + (black ? 1u : 0u);
        const uint64_t wait = kRetryMs << (count < kRetryGrowth ? count : kRetryGrowth);
        still_until_[c] = now_ms + wait;
        put_backs_[c] = uint8_t(put_backs_[c] + (black ? 2 : 1) > 200 ? 200 : put_backs_[c] + (black ? 2 : 1));
        if (!w.judged && !black) {
            std::snprintf(why_buf_, sizeof why_buf_, "%s put back on the game's grid: %s, retry in %u minutes",
                          LeftClassName(c), what, unsigned(wait / 60000));
        } else std::snprintf(why_buf_, sizeof why_buf_, "%s put back on the game's grid: %s (share %.2f %% -> %.2f %%, onsets/returns %.2f -> %.2f a "
                      "pair, lasting black cells %.2f -> %.2f, flashes of black %.3f -> %.3f a pair); tried again in %u minutes",
                      LeftClassName(c), what, base_share_ * 100.f,
                      measured_n_ ? sum_share_ / float(measured_n_) * 100.f : w.share * 100.f, base_black_events_, w.black_events,
                      base_black_cells_, w.black_cells, base_black_flashes_, w.black_flashes, unsigned(wait / 60000));
        why_ = why_buf_;
        measured_ = measured_n_ ? sum_share_ / float(measured_n_) : w.share;
        Decide(int(c), false);
        return true;
    }
    void Decide(int c, bool kept)
    {
        last_class_ = c;
        last_kept_ = kept;
        ++decisions_;
        trial_ = -1;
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
        for (int pass = 0; pass < 2; ++pass)
            for (unsigned c = 0; c < kLeftClasses; ++c) {
                if (Late(c)) continue;
                const bool avoided = (avoided_ >> c) & 1u;
                if ((pass == 0) == avoided) continue;
                if (ready(c)) return int(c);
            }
        constexpr LeftClass late[] = {LeftClass::DepthReaderRealDepth, LeftClass::DepthReaderOnSample, LeftClass::FullScreen};
        for (const LeftClass c : late)
            if (ready(unsigned(c))) return int(c);
        return -1;
    }

    Phase phase_ = Phase::Watch;
    verdict::Windows<kTrialWindows, 1> evidence_;
    bool coordinated_ = false;
    bool may_begin_ = true, held_back_ = false;
    std::array<Verdict, kLeftClasses> verdict_{};
    std::array<uint64_t, kLeftClasses> still_until_{};
    int trial_ = -1, last_class_ = -1;
    bool last_kept_ = false, said_none_ = false;
    uint64_t decisions_ = 0, unexplained_ = 0;
    uint32_t preferred_ = 0, avoided_ = 0, carried_ = 0;
    uint32_t kept_before_ = 0;
    unsigned probation_ = 0;
    CoverageWindow previous_{};
    uint64_t previous_ms_ = 0;
    unsigned measured_n_ = 0;
    std::array<uint8_t, kLeftClasses> put_backs_{};
    float base_share_ = 0, base_black_events_ = 0, base_black_cells_ = 0, base_black_flashes_ = 0;
    float carry_black_events_ = 0, carry_black_cells_ = 0, carry_black_flashes_ = 0;
    float seen_black_events_ = 0, seen_black_cells_ = 0, seen_black_flashes_ = 0;
    bool seen_black_n_ = false;
    float sum_share_ = 0, sum_black_events_ = 0, sum_black_cells_ = 0, measured_ = 0;
    const char* why_ = "";
    char why_buf_[400] = "";
};

} // namespace na::referee
