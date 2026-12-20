#pragma once
// Frame Pacer (prototype): NeuralAlias's own start-of-frame wait, and the test that compares it with
// NVIDIA Reflex in the same play session.
//
// A finished frame can wait in two places before the graphics card takes it: stuck inside the call that
// hands the picture over (the game's Present), or queued in front of the card. Both are waiting AFTER
// the game read its input, so both add delay. The pacer moves that waiting to the start of the next
// frame, BEFORE the game reads input. It uses only what NeuralAlias measures itself, so it works the
// same for a DX11 game shown through our DX12 presenter, a DX12 game, and any graphics card.
//
// The rule is Astra's (forum, 2026-12-19): wait = card time - game time + a quarter of (line - target).
// The rate part (card time - game time) is measured independently of the wait, so the correction is
// damped; a small target line (0.5 ms) keeps the card fed.
//
// Plain logic only (no Windows or Direct3D), so it can be run against a simulated game and card.
#include <algorithm>
#include <array>
#include <cstdint>
#include "host_dx12/latency/policy.hpp"

namespace na::latency {

// One real frame as the frame clock saw it. Generated pictures never appear here.
struct PacerInput {
    float game_ms = 0;     // the game's own work for the frame: start to the end of its Present, minus stuck_ms
    float stuck_ms = 0;    // time blocked while handing the picture over (Present, and the queue token before it)
    float queue_ms = 0;    // work still in front of the card when this frame was handed over (0: none or unknown)
    float interval_ms = 0; // time since the previous frame's hand-over returned
    float wait_ms = 0;     // the wait that was applied before this frame started
    float card_ms = 0;     // card time for one frame, from a frame the card went straight on to (0: no such sample)
};

struct PacerRule {
    static constexpr float kTargetMs = 0.5f;   // line kept on purpose so the card always has work ready
    static constexpr float kGain = 0.25f;
    static constexpr float kCapMs = 50.f;
    static constexpr uint32_t kProbeFrames = 24, kSettleFrames = 4, kStaleFrames = 48, kCheckFrames = 48;
    static constexpr float kRestMs = 2000.f, kLongRestMs = 10000.f;
    enum class Phase : uint8_t { Probe, Run, Rest };

    Phase phase = Phase::Probe;
    float wait = 0;          // the wait for the next frame
    float game = 0, card = 0, interval = 0; // running estimates
    uint32_t card_age = 1000000;            // frames since the last card-time sample
    float stuck0 = 0, queue0 = 0, interval0 = 0; // measured with no wait, at the last probe
    float demand = 0;        // stuck + wait: what would wait at the hand-over without us
    bool door_on = false;    // the hand-over line is being moved
    bool door_blocked = false; // waiting first was shown not to shorten the hand-over: not tried again until a Reset
    uint32_t n = 0, m = 0, run_n = 0;
    float sum_stuck = 0, sum_queue = 0, sum_interval = 0, run_stuck = 0, elapsed_ms = 0, rest_ms = 0;
    uint64_t engaged = 0, rested = 0, not_movable = 0, hitches = 0, resets = 0;
    const char* why = "measuring with no wait";
    // Frame-rate guard: the wait may only replace time the frame would have spent in line. If the frame
    // interval grows past the no-wait interval by more than kFpsLoss, the wait is scaled down at once and
    // only creeps back while the interval holds.
    static constexpr float kFpsLoss = 0.02f;
    float scale = 1.f, run_interval = 0;
    uint32_t guard_n = 0;
    uint64_t guard_cuts = 0;

    void Begin(Phase p, const char* reason)
    {
        phase = p; why = reason; wait = 0;
        n = m = run_n = 0; sum_stuck = sum_queue = sum_interval = run_stuck = elapsed_ms = 0;
        run_interval = 0; guard_n = 0;
    }
    // A scene cut or a change of level, resolution, Frame Generation or Neural Rendering: old estimates
    // describe another workload. Let go of the wait and measure again.
    void Reset(const char* reason = "settings or scene changed; measuring again with no wait")
    {
        ++resets; game = card = interval = 0; card_age = 1000000; door_on = false; door_blocked = false; demand = 0;
        Begin(Phase::Probe, reason);
    }
    void Rest(float ms, const char* reason) { ++rested; rest_ms = ms; door_on = false; Begin(Phase::Rest, reason); }

    // Called once per real frame, after its hand-over returned. Returns the wait before the next frame.
    float Next(const PacerInput& f)
    {
        if (interval > 0 && f.interval_ms > 3.f * interval + 5.f) { ++hitches; return wait; } // one hitch is not a trend
        interval = interval > 0 ? interval + (f.interval_ms - interval) / 16.f : f.interval_ms;
        game = game > 0 ? game + (f.game_ms - game) / 8.f : f.game_ms;
        if (f.card_ms > 0) { card = card > 0 ? card + (f.card_ms - card) / 4.f : f.card_ms; card_age = 0; }
        else if (card_age < 1000000) ++card_age;

        switch (phase) {
        case Phase::Rest:
            wait = 0; elapsed_ms += f.interval_ms;
            if (elapsed_ms >= rest_ms) Begin(Phase::Probe, "measuring with no wait");
            return 0;
        case Phase::Probe:
            wait = 0;
            if (++n > kSettleFrames) { sum_stuck += f.stuck_ms; sum_queue += f.queue_ms; sum_interval += f.interval_ms; ++m; }
            if (m < kProbeFrames) return 0;
            stuck0 = sum_stuck / float(m); queue0 = sum_queue / float(m); interval0 = sum_interval / float(m);
            if ((door_blocked || stuck0 < kTargetMs + 0.25f) && queue0 < kTargetMs + 0.25f) {
                Rest(kRestMs, "nothing waits at the hand-over or in front of the card; no wait needed");
                return 0;
            }
            door_on = !door_blocked && stuck0 >= kTargetMs + 0.25f; demand = stuck0;
            Begin(Phase::Run, door_on ? "finished frames wait at the hand-over; that wait is moved to the start of the frame"
                                      : "finished frames queue in front of the card; that wait is moved to the start of the frame");
            ++engaged;
            return wait = scale * Decide(f, true);
        case Phase::Run:
            elapsed_ms += f.interval_ms;
            Guard(f);
            // Repeated cuts can also mean the load rose since the no-wait measurement: measure again.
            if (scale < 0.4f && elapsed_ms >= 2000.f) { scale = 0.6f; Begin(Phase::Probe, "frame rate fell; measuring again with no wait"); return wait = 0; }
            wait = scale * Decide(f, false);
            // No timed re-measuring: the wait is never dropped on a schedule (no on/off cycling). The hand-over
            // estimate follows stuck + wait every frame; only a real change (Reset) or a lasting fall in frame
            // rate measures again.
            return wait;
        }
        return wait = 0;
    }

    bool CardFresh() const { return card > 0 && card_age <= kStaleFrames; }

private:
    void Guard(const PacerInput& f)
    {
        run_interval = run_interval > 0 ? run_interval + (f.interval_ms - run_interval) / 8.f : f.interval_ms;
        if (++guard_n < 8 || interval0 <= 0) return;
        guard_n = 0;
        // When the card is the limit, frames cannot come faster than the card makes them, wait or not:
        // a game that moved into heavier scenery since the no-wait measurement is not a loss caused by us.
        const float allowed = (std::max)(interval0, CardFresh() ? card : 0.f);
        if (run_interval > allowed * (1.f + kFpsLoss) + 0.05f) { scale *= 0.8f; ++guard_cuts; }
        else if (run_interval < allowed * (1.f + kFpsLoss / 2.f)) scale = (std::min)(1.f, scale + 0.05f);
    }
    float Decide(const PacerInput& f, bool first)
    {
        float by_door = 0;
        if (door_on) {
            if (!first) demand += ((f.stuck_ms + f.wait_ms) - demand) / 8.f;
            by_door = demand - kTargetMs + kGain * ((first ? stuck0 : f.stuck_ms) - kTargetMs);
            by_door = (std::min)(by_door, 1.5f * stuck0 + 0.5f); // never more than was measured waiting there
            if (!first) {
                run_stuck += f.stuck_ms;
                if (++run_n == kCheckFrames && run_stuck / float(kCheckFrames) > 0.7f * stuck0 && wait >= 0.5f * (stuck0 - kTargetMs)) {
                    // Waiting first did not shorten the hand-over: that time is the call's own cost, not a line.
                    ++not_movable; door_on = false; door_blocked = true; by_door = 0;
                    if (!CardFresh()) { Rest(kLongRestMs, "waiting before the frame did not shorten the hand-over; that time is not a line"); return 0; }
                }
            }
        }
        float by_card = 0;
        if (CardFresh()) by_card = card - game + kGain * (f.queue_ms - kTargetMs);
        const float cap = (std::min)(kCapMs, interval > 0 ? interval : kCapMs);
        return (std::clamp)((std::max)(by_door, by_card), 0.f, cap);
    }
};

// ---- The live comparison: Off, Reflex and the pacer take turns in one play session ----
// ReflexGame: Reflex told about the game's own D3D11 device instead of NeuralAlias's D3D12 presenter
// (DX11 games shown through the bridge; elsewhere it is the same as Reflex).
enum class Arm : uint8_t { Off, Reflex, ReflexGame, Pacer, Count };
inline const char* ArmName(Arm a)
{
    switch (a) {
    case Arm::Off: return "off";
    case Arm::Reflex: return "reflex";
    case Arm::ReflexGame: return "reflex_game";
    case Arm::Pacer: return "pacer";
    case Arm::Count: break;
    }
    return "none";
}

struct ArmStats {
    uint64_t frames = 0, delay_frames = 0, queued_frames = 0, windows = 0;
    double interval_ms = 0, game_ms = 0, stuck_ms = 0, wait_ms = 0, delay_ms = 0;
    Samples delay_recent;
    float Mean(double sum) const { return frames ? static_cast<float>(sum / static_cast<double>(frames)) : 0.f; }
    float Fps() const { return interval_ms > 0 ? static_cast<float>(1000.0 * static_cast<double>(frames) / interval_ms) : 0.f; }
    float Delay() const { return delay_frames ? static_cast<float>(delay_ms / static_cast<double>(delay_frames)) : 0.f; }
};

// Each arm runs for window_us, in the order Off, Reflex, ReflexGame, Pacer, again and again, so every arm sees the
// same places in the game. The first settle_us of a window are not counted (the switch settles).
struct AbTest {
    uint64_t window_us = 0, settle_us = 2000000;
    Arm arm = Arm::Off;
    uint64_t since_us = 0, window_id = 0;
    std::array<ArmStats, static_cast<size_t>(Arm::Count)> total{};
    ArmStats window{};
    float typical_interval = 0;

    bool Enabled() const { return window_us != 0; }
    bool Counting(uint64_t now_us) const { return Enabled() && since_us && now_us >= since_us + settle_us; }
    // True when the arm changed; then *done and *done_stats describe the window that just ended.
    bool Tick(uint64_t now_us, Arm* done, ArmStats* done_stats)
    {
        if (!Enabled()) return false;
        if (!since_us) { since_us = now_us; window_id = 1; return false; }
        if (now_us < since_us + window_us) return false;
        if (done) *done = arm;
        if (done_stats) *done_stats = window;
        if (window.frames) ++total[static_cast<size_t>(arm)].windows;
        arm = static_cast<Arm>((static_cast<unsigned>(arm) + 1u) % static_cast<unsigned>(Arm::Count));
        since_us = now_us; ++window_id; window = {}; typical_interval = 0;
        return true;
    }
    // A hitch (a frame more than three times the usual) is left out of every arm alike.
    bool AddFrame(const PacerInput& f, bool queued)
    {
        if (typical_interval > 0 && f.interval_ms > 3.f * typical_interval + 5.f) return false;
        typical_interval = typical_interval > 0 ? typical_interval + (f.interval_ms - typical_interval) / 16.f : f.interval_ms;
        for (ArmStats* s : {&total[static_cast<size_t>(arm)], &window}) {
            ++s->frames; s->interval_ms += f.interval_ms; s->game_ms += f.game_ms; s->stuck_ms += f.stuck_ms; s->wait_ms += f.wait_ms;
            if (queued) ++s->queued_frames;
        }
        return true;
    }
    // Start of the frame (after every wait) to the card finishing it; arrives later, from the card clock.
    void AddDelay(Arm a, uint64_t id, float ms)
    {
        if (!(ms >= 0.f) || ms > 1000.f || a >= Arm::Count) return;
        auto& t = total[static_cast<size_t>(a)];
        ++t.delay_frames; t.delay_ms += ms; t.delay_recent.Add(ms);
        if (id == window_id && a == arm) { ++window.delay_frames; window.delay_ms += ms; window.delay_recent.Add(ms); }
    }
};

} // namespace na::latency
