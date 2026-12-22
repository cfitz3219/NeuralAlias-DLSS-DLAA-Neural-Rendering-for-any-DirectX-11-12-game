#pragma once
// Start-of-frame rule on every DX11 and DX12 route and any graphics card, with Frame Generation on or off.
// With it on, "one frame" is the real frame and the generated pictures the card makes with it.
// A finished frame can wait in two places after the game read its input: queued in front of the graphics
// card, or stuck inside the call that hands the picture over while the screen catches up. Both add delay.
// The pacer spends that time at the start of the next frame instead, BEFORE the game reads input.
//
// One rule: wait = time per frame of whatever is slower (the card, or the screen at its refresh limit)
//                  - the time the frame's own work takes (the game's and NeuralAlias's)
//                  + a quarter of (the line now - the line we want).
// The line we want is short. When frames vary and the card runs dry, it is made a little longer; it shrinks
// back slowly. The wait itself is never scaled down: a wait even slightly too short lets the line refill
// completely, and the delay with it. Nothing is re-measured on a schedule.
//
// Plain logic only (no Windows or Direct3D), so it can be run against a simulated game and card.
#include <algorithm>
#include <array>
#include <cstdint>
#include "host_dx12/latency/policy.hpp"

namespace na::latency {

// One real frame as the frame clock saw it.
struct PacerInput {
    float work_ms = 0;     // frame start to the end of its Present, minus stuck_ms: the game's work and ours
    float stuck_ms = 0;    // time blocked while handing the picture over
    float queue_ms = 0;    // work still in front of the card when this frame was handed over (0: none or unknown)
    float interval_ms = 0; // time since the previous frame's hand-over returned
    float card_ms = 0;     // card time for one frame, from a frame the card went straight on to (0: no such sample)
    float screen_ms = 0;   // one refresh of the screen per picture of the frame, when its V-Sync limits the game (0: no limit or unknown)
};

struct PacerRule {
    static constexpr float kTargetMs = 0.5f; // the line kept so the card always has work ready...
    static constexpr float kTargetMaxMs = 3.f, kTargetMaxPart = 0.4f; // ...and the longest it grows to (ms, or this part of a frame)
    static constexpr float kGain = 0.25f, kCapMs = 50.f;
    static constexpr uint32_t kSettleFrames = 16, kWarmFrames = 40; // no wait at first: the line fills again, then the menu's "Off" reading
    static constexpr uint32_t kLineFrames = 6; // this many frames without a line: the game is the limit

    float wait = 0;                       // the wait for the next frame
    float work = 0, card = 0, interval = 0; // running estimates
    float target = kTargetMs;
    uint32_t n = 0;                       // frames since the last Reset (stops counting after the warm-up)
    uint32_t since_card = 1000, since_screen = 1000; // frames since each kind of line was seen
    uint64_t resets = 0, dry = 0;         // dry: frames that found the card with nothing to do while we waited
    const char* why = "measuring with no wait";

    // A scene cut or a change of level, resolution, Frame Generation or Neural Rendering: old estimates
    // describe another workload. Let go of the wait and measure again.
    void Reset()
    {
        const uint64_t r = resets + 1, d = dry;
        *this = {};
        resets = r; dry = d;
        why = "settings or scene changed; measuring again with no wait";
    }
    bool Measuring() const { return n < kWarmFrames; }

    // Called once per real frame, after its hand-over returned. Returns the wait before the next frame.
    float Next(const PacerInput& f)
    {
        if (!(f.work_ms > 0 && f.interval_ms > 0)) return wait;
        // One spike moves an estimate by at most its own size, so a hitch passes and a lasting change is followed.
        Follow(work, f.work_ms, 8.f);
        Follow(interval, f.interval_ms, 8.f);
        const bool line = f.queue_ms > 0 && f.card_ms > 0;
        if (line) { Follow(card, f.card_ms, 8.f); since_card = 0; }
        else if (since_card < 1000) ++since_card;
        // Held up by the screen: stuck at the hand-over with nothing in front of the card, at the refresh rate.
        const bool held = !line && f.screen_ms > 0 && f.stuck_ms > kTargetMs &&
                          interval > f.screen_ms * .97f && interval < f.screen_ms * 1.03f;
        if (held) since_screen = 0;
        else if (since_screen < 1000) ++since_screen;

        if (n < kWarmFrames) { ++n; return wait = 0; }

        const bool by_card = since_card <= kLineFrames, by_screen = !by_card && since_screen <= kLineFrames && f.screen_ms > 0;
        const bool ran_dry = by_card ? wait > .05f && f.queue_ms <= 0 : by_screen && (f.stuck_ms <= .1f || interval > f.screen_ms * 1.02f);
        if (ran_dry) { ++dry; target = (std::min)(target + .12f, (std::max)(kTargetMaxMs, kTargetMaxPart * card)); }
        else target = (std::max)(target - .006f, kTargetMs);

        if (by_card) {
            wait = card - work + kGain * (f.queue_ms - target);
            why = "the card is the limit; frames wait before input instead of in front of the card";
        } else if (by_screen) {
            // Never more than the refresh leaves room for: the screen must not miss a picture because of us.
            wait = (std::min)(wait + kGain * (f.stuck_ms - target), f.screen_ms - work - (std::max)(target, 1.f));
            why = "the screen is the limit; the wait at the hand-over is moved before input";
        } else {
            wait *= .9f; // no line anywhere: let go quickly, a line that returns is measured again at once
            if (wait < .05f) wait = 0;
            why = "the game is the limit; nothing waits, so no wait is needed";
        }
        return wait = (std::clamp)(wait, 0.f, (std::min)(kCapMs, 1.2f * (by_screen ? f.screen_ms : (std::max)(card, work))));
    }

private:
    static void Follow(float& mean, float now, float over)
    {
        if (mean <= 0) mean = now;
        else mean += ((std::min)(now, 2.f * mean) - mean) / over;
    }
};

// ---- Never more pictures than the screen can show ----
// NVIDIA's own Frame Generation behaves this way: with a fixed multiplier and V-Sync, the GAME is held so
// that real rate x multiplier stays at the screen's ceiling; every generated picture is shown, evenly
// spaced, none is made to be thrown away. Without Frame Generation the same ceiling applies to the game
// itself (one picture per real frame) on a variable-refresh screen with V-Sync on: at the full refresh rate
// finished frames would queue behind the screen. On a variable-refresh screen the ceiling sits a little under the
// maximum refresh rate (hz - hz*hz/3600: 116 at 120, 138 at 144, 157 at 165, 224 at 240), so the screen
// stays inside its variable range; on a fixed-refresh screen it is the refresh rate itself.
struct RefreshHold {
    static float CeilingFps(float hz, bool variable_refresh)
    {
        if (!(hz > 1.f)) return 0.f;
        return variable_refresh ? hz - hz * hz / 3600.f : hz;
    }
    // The shortest time between two real frames, in microseconds (0: no hold).
    static uint64_t IntervalUs(unsigned pictures_per_real_frame, float hz, bool variable_refresh)
    {
        const float fps = CeilingFps(hz, variable_refresh);
        if (!pictures_per_real_frame || !(fps > 1.f)) return 0;
        return static_cast<uint64_t>(1000000.0 * double(pictures_per_real_frame) / double(fps) + 0.5);
    }
    uint64_t previous = 0; // when the previous real frame was allowed to start
    // When the next real frame may start. A game slower than the ceiling is never held; time lost to a
    // slow frame is not made up afterwards.
    uint64_t Start(uint64_t now_us, uint64_t interval_us)
    {
        const uint64_t due = previous && interval_us ? previous + interval_us : now_us;
        previous = due > now_us ? due : now_us;
        return previous;
    }
};

} // namespace na::latency
