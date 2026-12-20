#pragma once
#include <algorithm>
#include <cstdint>

namespace na::referee {

// One accepted real frame and the intermediate pictures that preceded it.
// All times share the same monotonic clock. The worker's scheduled gap from
// first intermediate to real is intentionally excluded from available time.
struct PacerFeedback {
    unsigned expected = 0, accepted = 0, backlog = 0, replaced = 0;
    bool real = false, missed = false;
    float producer_ms = 0, output_ms = 0, game_ms = 0, blocked_ms = 0, applied_ms = 0;
    float queue_ms = 0, ready_lead_ms = 0, generation_ms = 0, slot_ms = 0, slot_error_ms = 0;
    float producer_period_ms = 0, card_ms = 0;
};

struct FramePacer {
    unsigned samples = 0;
    float baseline = 0, output = 0, input = 0, wait = 0, pressure = 0, limit = 1;
    uint64_t cuts = 0, releases = 0, skipped = 0;
    unsigned over_budget = 0;
    const char* why = "waiting_for_generation";

    // One irregular presentation vetoes the current delay only. Keep the
    // measured cadence, but never carry the old wait into a clean group.
    float Skip(const char* reason) {
        ++skipped;
        why = reason;
        wait = 0;
        return 0;
    }

    float Release(const char* reason) {
        if (wait > 0) ++releases;
        samples = over_budget = 0;
        baseline = output = input = pressure = wait = 0;
        limit = 1;
        why = reason;
        return 0;
    }

    float Next(const PacerFeedback& f) {
        if (!f.expected || !f.real) return Release("no_real_group");
        if (f.accepted + f.replaced != f.expected || f.missed)
            return Skip("missed_or_vetoed");
        if (!(f.slot_ms > 0 && f.output_ms > 0 && f.producer_ms > 0 && f.game_ms > 0))
            return Release("incomplete");
        // With replaceable output, the worker spaces pictures by the
        // game's work alone. That excludes the queue time we want to
        // move. Judge the producer against real arrivals and completed
        // GPU groups. Only the display worker knows which slots survived.
        const bool independent = f.producer_period_ms > 0 && f.card_ms > 0;
        const float group = independent ? f.producer_period_ms : f.slot_ms * float(f.expected + 1);
        if (f.backlog > 2) return Skip("slot_at_risk");
        if (independent) {
            if (f.output_ms > 2.f * group || f.card_ms > 1.5f * group || f.producer_ms > 1.5f * group ||
                (std::max)(f.game_ms, f.generation_ms) > group + .5f)
                return Skip("producer_at_risk");
        } else if (f.slot_error_ms > (std::max)(1.f, .55f * f.slot_ms) ||
                   f.output_ms > group + f.slot_ms * .85f || f.producer_ms > group + f.slot_ms ||
                   f.game_ms + f.generation_ms > group + f.slot_ms) {
            return Skip("slot_at_risk");
        }

        // Learn the real cadence without adding any delay. Track both ends:
        // a healthy producer average alone can hide a missed display slot.
        const float a = samples < 8 ? 1.f / float(samples + 1) : .125f;
        input += a * (f.producer_ms - input);
        output += a * ((independent ? f.card_ms : f.output_ms) - output);
        const float margin = (std::max)(.5f, .15f * f.slot_ms);
        // Only transfer observed queueing or ring pressure. A deliberate
        // RealSlot hold or a display alignment wait by itself earns nothing.
        const float line = (std::max)(f.queue_ms, (std::min)(f.blocked_ms, f.ready_lead_ms));
        const float room = (std::max)(0.f, line + f.applied_ms - margin);
        pressure += a * (room - pressure);
        if (++samples <= 8) {
            baseline = (std::max)(input, output);
            why = "measuring";
            return 0;
        }
        if (input > baseline * 1.02f || output > baseline * 1.02f) {
            if (wait > 0) { ++cuts; limit *= .65f; }
            if (++over_budget >= 4) return Release("cadence_changed");
            why = "protecting_cadence";
            return wait *= .5f;
        }
        over_budget = 0;
        // Recover the safety cap after clean intervals. Isolated slow
        // frames must not permanently ratchet it down to zero.
        limit = (std::min)(1.f, limit + .025f);
        if (wait == 0) baseline += .1f * ((std::max)(input, output) - baseline);
        // A small change per real frame and a hard fraction of the *observed*
        // slot. There is no refresh-rate target or second output clock here.
        const float cap = (std::min)(.6f * f.slot_ms, 4.f) * limit;
        const float target = (std::min)({cap, pressure, room});
        wait = target > .05f ? (std::min)(target, wait + .2f) : 0.f;
        why = wait > 0 ? "moving_queue" : "no_spare_time";
        return wait;
    }
};
} // namespace na::referee
