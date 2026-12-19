#pragma once
// The Referee's coordinator: one experiment on the picture at a time.
//
// The ledger (core/referee_ledger.hpp) records what every decider does. The coordinator adds the rule
// the deciders did not have: before a decider leaves watching to try a change, it asks here, and the
// answer is "go" only when
//   - no other decider is in the middle of an experiment (so no judge measures another's test),
//   - its own control has not changed within the hold time (no flapping), and
//   - the rest after its last experiment that was taken back is over. That rest doubles with every
//     take-back in a row, from kRestMs up to kRestMostMs, and starts afresh after an experiment that
//     was kept.
// A decider that is told "not now" keeps watching and keeps its evidence; it asks again on its next
// sample. Taking a change back never asks: an experiment in progress always may end.
//
// The deciders still report their state as before (value in force, experimenting or not). From those
// states the coordinator sees for itself when an experiment begins and ends and whether its change
// stayed, so a judge cannot hold the floor without being seen.
//
// Deciders that do not ask yet keep working under their own guards and do not hold the floor (one of
// them stuck in a search must not silence the judges for good). Their experiments are recorded as
// "unasked", and a change of theirs that falls inside an asking judge's experiment is counted against
// that experiment (`disturbed`).
//
// Units: milliseconds. Not thread-safe; the host wraps it in one lock.
#include "core/referee_ledger.hpp"
#include "core/referee_look_budget.hpp"

namespace na::referee {

class Coordinator {
public:
    static constexpr uint64_t kHoldMs = Ledger::kCalmMs; // a control that changed is left alone this long
    static constexpr uint64_t kRestMs = 10000;           // rest after the first take-back in a row
    static constexpr uint64_t kRestMostMs = 300000;      // ... doubling up to this

    static constexpr uint64_t kLongestTrialMs = 60000;

    enum class Answer : uint8_t { Go, Busy, Holding, Resting, Count };
    static const char* AnswerName(Answer a)
    {
        return a == Answer::Go ? "go" : a == Answer::Busy ? "busy" : a == Answer::Holding ? "holding" : a == Answer::Resting ? "resting" : "never_asked";
    }

    struct Counts {
        uint32_t asked = 0, go = 0, busy = 0, holding = 0, resting = 0;
        uint32_t unasked = 0;   // experiments that began without a "go"
        uint32_t kept = 0, taken_back = 0;
        uint32_t disturbed = 0; // changes of other controls that fell inside this control's experiment
        uint32_t stale = 0, overran = 0, exposed_unqualified = 0;
    };

    struct ProvenRecipe {
        Control control = Control::Count;
        unsigned lane = 0;
        uint64_t value = 0, decision = 0, proved_at = 0;
    };

    void Tick(uint64_t now_ms)
    {
        Expire(now_ms);
        ledger_.Tick(now_ms);
        budget_.Presented(now_ms);
        if (!pending_proofs_) return;
        for (auto& s : slots_) {
            if (!s.pending_at || now_ms < s.pending_at) continue;
            s.proven_value = s.value;
            s.proven_at = now_ms;
            s.pending_at = 0;
            s.proof_ready = true;
            --pending_proofs_;
        }
    }

    // An observation that earned its own verdict without an experimental
    // picture change, or a stage-specific record of a coordinated verdict.
    void ObserveRecipe(Control c, unsigned lane, uint64_t value, uint64_t now)
    {
        if (!Valid(c, lane)) return;
        auto& s = slots_[Index(c, lane)];
        if (s.value == value && (s.pending_at || s.proven_at)) return;
        CancelProof(s);
        s.value = value;
        s.pending_at = now + kHoldMs;
        s.proven_decision = next_decision_++;
        ++pending_proofs_;
    }

    void CancelRecipe(Control c, unsigned lane, uint64_t value)
    {
        if (!Valid(c, lane)) return;
        auto& s = slots_[Index(c, lane)];
        if (s.value == value) CancelProof(s);
    }

    bool MayLook(uint64_t now_ms, bool settled = true, bool damage = false)
    {
        return budget_.MayLook(now_ms, settled, damage);
    }

    uint64_t Proven(Control c, unsigned lane) const
    {
        return Valid(c, lane) ? slots_[Index(c, lane)].proven_value : 0;
    }

    uint64_t Restore(Control c, unsigned lane, uint64_t fallback) const
    {
        return Valid(c, lane) && slots_[Index(c, lane)].proven_at ? Proven(c, lane) : fallback;
    }

    void EndScope(Control c, unsigned lane, uint64_t now)
    {
        if (!Valid(c, lane)) return;
        auto& s = slots_[Index(c, lane)];
        if (s.live || holder_ == int(Index(c, lane))) State(c, lane, s.value, false, now, false);
        s.waiting = false;
        InvalidateRecipe(c, lane);
    }

    bool TakeProof(ProvenRecipe& out)
    {
        for (unsigned i = 0; i < kSlots; ++i) {
            auto& s = slots_[i];
            if (!s.proof_ready) continue;
            s.proof_ready = false;
            out = {Control(i / kLanes), i % kLanes, s.proven_value, s.proven_decision, s.proven_at};
            return true;
        }
        return false;
    }

    void Exposed(Control c, unsigned lane)
    {
        if (!Valid(c, lane)) return;
        auto& s = slots_[Index(c, lane)];
        ++s.n.exposed_unqualified;
        CancelProof(s);
        dirty_ = true;
    }

    void Want(Control c, unsigned lane, unsigned urgency, uint64_t now_ms)
    {
        if (!Valid(c, lane)) return;
        Slot& s = slots_[Index(c, lane)];
        s.managed = true;
        if (s.live || holder_ == int(Index(c, lane))) return;
        if (!s.waiting || (s.refresh_until && now_ms >= s.refresh_until)) {
            s.want_at = now_ms;
            s.waiting = true;
        }
        s.urgency = urgency <= 3 ? urgency : 3;
    }

    void NewUserSetting(Control c, unsigned lane)
    {
        if (!Valid(c, lane)) return;
        Slot& s = slots_[Index(c, lane)];
        InvalidateRecipe(c, lane);
        s.changed_at = s.rest_until = 0;
        s.failures = 0;
        s.waiting = false;
        ledger_.NewUserSetting(c, lane);
    }

    void Withdraw(Control c, unsigned lane)
    {
        if (Valid(c, lane)) slots_[Index(c, lane)].waiting = false;
    }

    // Claim and check under the same host lock. No other writer can reserve the floor
    // between permission and the first state report.
    uint64_t Claim(Control c, unsigned lane, unsigned urgency, uint64_t now_ms)
    {
        if (!Valid(c, lane)) return 0;
        Expire(now_ms);
        Want(c, lane, urgency, now_ms);
        const unsigned i = Index(c, lane);
        Slot& s = slots_[i];
        // A real host writer renews its request while evidence is still arriving.
        s.refresh_until = now_ms + kHoldMs;
        const Answer answer = Decide(i, now_ms);
        if (answer != Answer::Go) {
            CountWait(s, answer);
            return 0;
        }
        if (holder_ == int(i) || s.live) return 0;
        s.asks = true;
        s.waiting = false;
        s.began_at = now_ms;
        s.decision = next_decision_++;
        holder_ = int(i);
        return s.decision;
    }

    bool Transfer(Control from, Control to, unsigned lane, uint64_t now_ms)
    {
        if (!Valid(from, lane) || !Valid(to, lane) || from == to) return false;
        Expire(now_ms);
        const unsigned next = Index(to, lane);
        Slot& s = slots_[next];
        if (holder_ != int(Index(from, lane)) || s.live || EligibleAt(s) > now_ms) return false;
        s.managed = s.asks = true;
        s.waiting = false;
        s.began_at = now_ms;
        s.decision = next_decision_++;
        holder_ = int(next);
        return true;
    }

    uint64_t Decision(Control c, unsigned lane) const
    {
        return Valid(c, lane) ? slots_[Index(c, lane)].decision : 0;
    }

    bool Current(Control c, unsigned lane, uint64_t decision) const
    {
        return decision && Valid(c, lane) && slots_[Index(c, lane)].live && Decision(c, lane) == decision;
    }

    bool Expired(Control c, unsigned lane, uint64_t now_ms)
    {
        Expire(now_ms);
        return Valid(c, lane) && slots_[Index(c, lane)].live && !Decision(c, lane);
    }

    bool SampleFor(Control c, unsigned lane, uint64_t decision, uint64_t now_ms)
    {
        Expire(now_ms);
        if (!Valid(c, lane)) return false;
        const Slot& s = slots_[Index(c, lane)];
        if (!decision && !s.decision && !s.live) return true;
        return Accept(c, lane, decision, now_ms);
    }

    bool Accept(Control c, unsigned lane, uint64_t decision, uint64_t now_ms)
    {
        Expire(now_ms);
        if (Current(c, lane, decision)) return true;
        if (Valid(c, lane)) {
            ++slots_[Index(c, lane)].n.stale;
            dirty_ = true;
        }
        return false;
    }

    // May this control's decider begin an experiment now? Asked before the decider looks at its sample;
    // it costs nothing and promises nothing. The decider that is told no and would have begun says so
    // in State() (`held_back`), which is what the counts are made of.
    bool Free(Control c, unsigned lane, uint64_t now_ms)
    {
        if (!Valid(c, lane)) return false;
        Expire(now_ms);
        Slot& s = slots_[Index(c, lane)];
        s.asks = true;
        return Decide(unsigned(c) * kLanes + lane, now_ms) == Answer::Go;
    }
    Answer Why(Control c, unsigned lane, uint64_t now_ms) const
    {
        if (unsigned(c) >= kControls || lane >= kLanes) return Answer::Busy;
        return Decide(unsigned(c) * kLanes + lane, now_ms);
    }

    // The state of one control now (as for the ledger). `judged_by_value`: when its experiment ends with
    // the value it began with, the change was taken back and the rest grows; false for a decider whose
    // experiment only looks and changes no value of its own.
    // `held_back`: its decider had the evidence to begin on this sample and did not, because Free() said no.
    void State(Control c, unsigned lane, uint64_t value, bool experimenting, uint64_t now_ms, bool judged_by_value = true,
               bool held_back = false)
    {
        if (unsigned(c) >= kControls || lane >= kLanes) return;
        Expire(now_ms);
        const unsigned i = Index(c, lane);
        Slot& s = slots_[i];
        if (held_back && !s.live) {
            CountWait(s, Decide(i, now_ms));
        }
        const bool changed = s.seen && s.value != value;
        const bool take_back = s.managed && changed && !experimenting &&
            ((s.n.go && value == s.began_value) || (s.proven_at && value == s.proven_value));
        if (changed || experimenting) CancelProof(s);
        if (changed) {
            // Withholding generated pictures invalidates queued work immediately. It is
            // not a tuning change. A fresh picture that passes the HUD and GPU checks can
            // ask for its normal permit as soon as it is ready, even just after a menu.
            const bool safety_hold = c == Control::FrameGen && lane == kLaneShared &&
                                     !experimenting && !judged_by_value && value == 0;
            s.changed_at = safety_hold ? 0 : (now_ms ? now_ms : 1);
            if (holder_ >= 0 && holder_ != int(i)) ++slots_[holder_].n.disturbed;
        }
        if (experimenting && !s.live) {
            if (s.asks) {
                ++s.n.asked;
                ++s.n.go;
                s.last_answer = Answer::Go;
                if (!s.decision) {
                    s.decision = next_decision_++;
                    s.began_at = now_ms;
                }
            } else ++s.n.unasked;
            s.waiting = false;
            s.live = true;
            s.live_since = now_ms;
            s.began_value = s.seen ? s.value : value;
            if (s.asks && holder_ < 0) holder_ = int(i);
            dirty_ = true;
        } else if (!experimenting && (s.live || holder_ == int(i))) {
            const bool was_live = s.live;
            const uint64_t finished_decision = s.decision;
            const bool expired_trial = was_live && s.asks && !finished_decision;
            const bool restored = value == s.began_value || (s.proven_at && value == s.proven_value);
            if (was_live && ChangesPicture(c)) picture_ended_at_ = now_ms ? now_ms : 1;
            s.live = false;
            s.decision = 0;
            if (was_live && judged_by_value && (restored || expired_trial)) {
                ++s.n.taken_back;
                if (s.failures < 31) ++s.failures;
                uint64_t rest = kRestMs;
                for (uint32_t k = 1; k < s.failures && rest < kRestMostMs; ++k) rest *= 2;
                s.rest_until = now_ms + (rest < kRestMostMs ? rest : kRestMostMs);
            } else {
                if (was_live && judged_by_value) {
                    ++s.n.kept;
                    if (finished_decision) {
                        s.pending_at = now_ms + kHoldMs;
                        s.proven_decision = finished_decision;
                        ++pending_proofs_;
                    }
                }
                s.failures = 0;
                s.rest_until = 0;
            }
            if (holder_ == int(i)) {
                holder_ = -1;
                for (unsigned j = 0; j < kSlots; ++j)
                    if (slots_[j].live && slots_[j].decision) { holder_ = int(j); break; }
            }
            dirty_ = true;
        }
        s.seen = true;
        s.value = value;
        ledger_.State(c, lane, value, experimenting, now_ms, take_back);
    }

    void Refused(Control c, unsigned lane) { ledger_.Refused(c, lane); }

    bool SummaryDue(uint64_t now_ms)
    {
        const bool ledger = ledger_.SummaryDue(now_ms);
        if (!ledger && (!dirty_ || (summary_at_ && now_ms - summary_at_ < Ledger::kSummaryMs))) return false;
        summary_at_ = now_ms ? now_ms : 1;
        dirty_ = false;
        return true;
    }

    // The ledger's totals, then one block per control that asked or experimented.
    size_t Format(char* out, size_t size) const
    {
        if (!out || !size) return 0;
        size_t at = ledger_.Format(out, size);
        for (unsigned i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[i];
            if (!s.n.asked && !s.n.unasked && !s.n.kept && !s.n.taken_back) continue;
            char extra[96] = {};
            if (s.managed || s.n.stale || s.n.overran || s.n.exposed_unqualified)
                std::snprintf(extra, sizeof extra, " stale=%u overran=%u exposed_unqualified=%u",
                              s.n.stale, s.n.overran, s.n.exposed_unqualified);
            char part[288];
            const int n = std::snprintf(part, sizeof part,
                " permit.%s%s{asked=%u go=%u busy=%u holding=%u resting=%u unasked=%u kept=%u taken_back=%u disturbed=%u last=%s%s}",
                ControlName(Control(i / kLanes)), LaneName(i % kLanes), s.n.asked, s.n.go, s.n.busy, s.n.holding, s.n.resting,
                s.n.unasked, s.n.kept, s.n.taken_back, s.n.disturbed, AnswerName(s.last_answer), extra);
            if (n <= 0) continue;
            size_t len = size_t(n) < sizeof part ? size_t(n) : sizeof part - 1;
            if (len > size - 1 - at) len = size - 1 - at;
            for (size_t k = 0; k < len; ++k) out[at + k] = part[k];
            at += len;
            out[at] = 0;
        }
        if (at < size - 1) {
            const int wrote = std::snprintf(out + at, size - at, " looks=%llu looks_refused=%llu acquisition_looks=%llu damage_looks=%llu",
                static_cast<unsigned long long>(budget_.Looks()), static_cast<unsigned long long>(budget_.Refused()),
                static_cast<unsigned long long>(budget_.Acquisition()), static_cast<unsigned long long>(budget_.Damage()));
            if (wrote > 0) at += size_t(wrote) < size - at ? size_t(wrote) : size - at - 1;
        }
        return at;
    }

    struct Verification {
        uint64_t frames = 0, overlaps = 0, rapid = 0, exposed = 0, looks = 0;
    };
    Verification Verify() const
    {
        Verification v{ledger_.Frames(), ledger_.Overlaps(), 0, 0, budget_.Looks()};
        for (unsigned i = 0; i < kSlots; ++i) {
            v.rapid += ledger_.Of(Control(i / kLanes), i % kLanes).rapid;
            v.exposed += slots_[i].n.exposed_unqualified;
        }
        return v;
    }

    const Counts& Of(Control c, unsigned lane) const { return slots_[unsigned(c) * kLanes + lane].n; }
    const Ledger& Book() const { return ledger_; }
    // The control whose experiment has the floor (false: nobody).
    bool Holder(Control& c, unsigned& lane) const
    {
        if (holder_ < 0) return false;
        c = Control(unsigned(holder_) / kLanes);
        lane = unsigned(holder_) % kLanes;
        return true;
    }
    uint64_t RestUntil(Control c, unsigned lane) const { return slots_[unsigned(c) * kLanes + lane].rest_until; }

    // Does an experiment of this control change the pictures the motion stage measures? The ones that only
    // decide what is shown after the pictures (generated frames), restart DLSS, or judge without changing
    // the picture do not. VARIANT camera/own-trials-not-evidence.
    static bool ChangesPicture(Control c)
    {
        return c != Control::FrameGen && c != Control::StartRetry && c != Control::Anisotropic && c != Control::SceneTraits &&
               c != Control::GameMotion;
    }
    // Is one of our own experiments on the picture live now? `since`: when the oldest live one began;
    // `ended`: when the last one ended (0 if none has). For the camera's judge: pairs measured while our
    // own experiment changes the picture are not evidence about the game's camera.
    bool PictureTrial(uint64_t& since, uint64_t& ended) const
    {
        since = 0;
        bool live = false;
        for (unsigned i = 0; i < kSlots; ++i) {
            const Slot& s = slots_[i];
            if (!s.live || !ChangesPicture(Control(i / kLanes))) continue;
            if (!live || s.live_since < since) since = s.live_since;
            live = true;
        }
        ended = picture_ended_at_;
        return live;
    }

private:
    struct Slot {
        bool seen = false, live = false, asks = false;
        bool waiting = false, managed = false;
        uint64_t live_since = 0; // when its current experiment began (asked or not)
        uint64_t value = 0, began_value = 0, changed_at = 0, rest_until = 0;
        uint64_t decision = 0, began_at = 0, want_at = 0, refresh_until = 0;
        uint64_t proven_value = 0, proven_at = 0, proven_decision = 0, pending_at = 0;
        bool proof_ready = false;
        unsigned urgency = 0;
        uint32_t failures = 0;
        Answer last_answer = Answer::Count;
        Counts n;
    };
    void InvalidateRecipe(Control c, unsigned lane)
    {
        auto& s = slots_[Index(c, lane)];
        CancelProof(s);
        s.proven_value = s.proven_at = s.proven_decision = 0;
        s.proof_ready = false;
    }

    void CancelProof(Slot& s)
    {
        if (!s.pending_at) return;
        s.pending_at = 0;
        --pending_proofs_;
    }

    static unsigned Index(Control c, unsigned lane) { return unsigned(c) * kLanes + lane; }
    static bool Valid(Control c, unsigned lane) { return unsigned(c) < kControls && lane < kLanes; }

    static uint64_t EligibleAt(const Slot& s)
    {
        const uint64_t hold = s.changed_at ? s.changed_at + kHoldMs : 0;
        return hold > s.rest_until ? hold : s.rest_until;
    }

    void CountWait(Slot& s, Answer answer)
    {
        ++s.n.asked;
        if (answer == Answer::Busy) ++s.n.busy;
        else if (answer == Answer::Holding) ++s.n.holding;
        else if (answer == Answer::Resting) ++s.n.resting;
        s.last_answer = answer;
        dirty_ = true;
    }

    void Expire(uint64_t now_ms)
    {
        if (holder_ < 0) return;
        Slot& s = slots_[holder_];
        if (now_ms < s.began_at || now_ms - s.began_at < kLongestTrialMs) return;
        ++s.n.overran;
        s.decision = 0;
        holder_ = -1;
        dirty_ = true;
    }

    Answer Decide(unsigned i, uint64_t now_ms) const
    {
        const Slot& s = slots_[i];
        if (holder_ == int(i)) return Answer::Go;
        if (holder_ >= 0 || (s.live && !s.decision)) return Answer::Busy;
        if (s.changed_at && now_ms - s.changed_at < kHoldMs) return Answer::Holding;
        if (now_ms < s.rest_until) return Answer::Resting;
        int first = -1;
        uint64_t best = 0;
        for (unsigned j = 0; j < kSlots; ++j) {
            const Slot& other = slots_[j];
            if (!other.waiting || other.live || EligibleAt(other) > now_ms ||
                (other.refresh_until && now_ms >= other.refresh_until)) continue;
            const uint64_t since = other.want_at > EligibleAt(other) ? other.want_at : EligibleAt(other);
            // 2k + w/30s, in integer units of 1/30000. Benefit, exposure and
            // trial cost contribute zero until the skills can measure them.
            const uint64_t score = uint64_t(other.urgency) * 60000 + (now_ms >= since ? now_ms - since : 0);
            if (first < 0 || score > best || (score == best && other.want_at < slots_[first].want_at)) {
                first = int(j);
                best = score;
            }
        }
        return first < 0 || first == int(i) ? Answer::Go : Answer::Busy;
    }

    Ledger ledger_;
    LookBudget budget_;
    unsigned pending_proofs_ = 0;
    Slot slots_[kSlots];
    int holder_ = -1;
    uint64_t picture_ended_at_ = 0; // when the last experiment that changes the picture ended
    uint64_t summary_at_ = 0, next_decision_ = 1;
    bool dirty_ = false;
};

} // namespace na::referee
