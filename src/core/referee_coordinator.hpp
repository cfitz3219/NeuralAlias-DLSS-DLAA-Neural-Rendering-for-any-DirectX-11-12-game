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

namespace na::referee {

class Coordinator {
public:
    static constexpr uint64_t kHoldMs = Ledger::kCalmMs; // a control that changed is left alone this long
    static constexpr uint64_t kRestMs = 10000;           // rest after the first take-back in a row
    static constexpr uint64_t kRestMostMs = 300000;      // ... doubling up to this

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
    };

    void Tick(uint64_t now_ms) { ledger_.Tick(now_ms); }

    // May this control's decider begin an experiment now? Asked before the decider looks at its sample;
    // it costs nothing and promises nothing. The decider that is told no and would have begun says so
    // in State() (`held_back`), which is what the counts are made of.
    bool Free(Control c, unsigned lane, uint64_t now_ms)
    {
        if (unsigned(c) >= kControls || lane >= kLanes) return false;
        Slot& s = slots_[unsigned(c) * kLanes + lane];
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
        const unsigned i = unsigned(c) * kLanes + lane;
        Slot& s = slots_[i];
        if (held_back && !s.live) {
            const Answer a = Decide(i, now_ms);
            ++s.n.asked;
            if (a == Answer::Busy) ++s.n.busy;
            else if (a == Answer::Holding) ++s.n.holding;
            else if (a == Answer::Resting) ++s.n.resting;
            if (a != s.last_answer) { s.last_answer = a; dirty_ = true; }
        }
        const bool changed = s.seen && s.value != value;
        if (changed) {
            s.changed_at = now_ms ? now_ms : 1;
            if (holder_ >= 0 && holder_ != int(i)) ++slots_[holder_].n.disturbed;
        }
        if (experimenting && !s.live) {
            if (s.asks) { ++s.n.asked; ++s.n.go; s.last_answer = Answer::Go; }
            else ++s.n.unasked;
            s.live = true;
            s.began_value = s.seen ? s.value : value;
            if (s.asks && holder_ < 0) holder_ = int(i);
            dirty_ = true;
        } else if (!experimenting && s.live) {
            s.live = false;
            if (judged_by_value && value == s.began_value) {
                ++s.n.taken_back;
                if (s.failures < 31) ++s.failures;
                uint64_t rest = kRestMs;
                for (uint32_t k = 1; k < s.failures && rest < kRestMostMs; ++k) rest *= 2;
                s.rest_until = now_ms + (rest < kRestMostMs ? rest : kRestMostMs);
            } else {
                if (judged_by_value) ++s.n.kept;
                s.failures = 0;
                s.rest_until = 0;
            }
            if (holder_ == int(i)) {
                holder_ = -1;
                for (unsigned j = 0; j < kSlots; ++j)
                    if (slots_[j].live && slots_[j].asks) { holder_ = int(j); break; }
            }
            dirty_ = true;
        }
        s.seen = true;
        s.value = value;
        ledger_.State(c, lane, value, experimenting, now_ms);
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
            char part[224];
            const int n = std::snprintf(part, sizeof part,
                " permit.%s%s{asked=%u go=%u busy=%u holding=%u resting=%u unasked=%u kept=%u taken_back=%u disturbed=%u last=%s}",
                ControlName(Control(i / kLanes)), LaneName(i % kLanes), s.n.asked, s.n.go, s.n.busy, s.n.holding, s.n.resting,
                s.n.unasked, s.n.kept, s.n.taken_back, s.n.disturbed, AnswerName(s.last_answer));
            if (n <= 0) continue;
            size_t len = size_t(n) < sizeof part ? size_t(n) : sizeof part - 1;
            if (len > size - 1 - at) len = size - 1 - at;
            for (size_t k = 0; k < len; ++k) out[at + k] = part[k];
            at += len;
            out[at] = 0;
        }
        return at;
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

private:
    struct Slot {
        bool seen = false, live = false, asks = false;
        uint64_t value = 0, began_value = 0, changed_at = 0, rest_until = 0;
        uint32_t failures = 0;
        Answer last_answer = Answer::Count;
        Counts n;
    };
    Answer Decide(unsigned i, uint64_t now_ms) const
    {
        const Slot& s = slots_[i];
        if (s.live) return Answer::Go; // its own experiment is running: it may go on
        if (holder_ >= 0) return Answer::Busy;
        if (s.changed_at && now_ms - s.changed_at < kHoldMs) return Answer::Holding;
        if (now_ms < s.rest_until) return Answer::Resting;
        return Answer::Go;
    }

    Ledger ledger_;
    Slot slots_[kSlots];
    int holder_ = -1;
    uint64_t summary_at_ = 0;
    bool dirty_ = false;
};

} // namespace na::referee
