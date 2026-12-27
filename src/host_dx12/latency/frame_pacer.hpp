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
#include <cstdio>
#include <cmath>
#include <array>
#include <cstdint>
#include "host_dx12/latency/policy.hpp"

namespace na::latency {

// The copy can finish before the presenter decides whether it also needs
// an upscale/generation list. Keep both timestamps until Present closes,
// then report exactly one completion regardless of which thread got there first.
struct CardCompletion {
    uint64_t copy = 0, done = 0;
    bool final_list = false, sealed = false, reported = false;
    uint64_t Finished() const { return sealed ? (final_list ? done : copy) : 0; }
    uint64_t Take() {
        const auto stamp = Finished();
        if (!stamp || reported) return 0;
        reported = true;
        return stamp;
    }
};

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
    static constexpr uint32_t kWarmFrames = 16; // no wait at first, while the estimates form
    static constexpr uint32_t kLineFrames = 6; // this many frames without a line: the game is the limit
    // A frame longer than the first is a hitch (a shader being built, a file being read): it says nothing about the
    // next frames. One longer than the second is a loading screen or a pause: what comes after may be another scene.
    static constexpr float kHitchMs = 100.f, kPauseMs = 1000.f;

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

    // Does a frame that took this long end what was learned? After a hitch it did, once: the line in front of the card
    // filled up again for the sixteen frames of a new warm-up, a quarter of a second of full delay after each hitch.
    static bool Forgets(float frame_ms) { return frame_ms > kPauseMs; }

    // Called once per real frame, after its hand-over returned. Returns the wait before the next frame.
    float Next(const PacerInput& f)
    {
        if (!(f.work_ms > 0 && f.interval_ms > 0)) return wait;
        if (f.interval_ms > kHitchMs) { // nothing waits after it: the card ran dry meanwhile
            why = "a hitch; what was learned before it stays";
            return wait = 0;
        }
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

// ---- What the menu says about the delay ----
// Start of a frame to the card finishing it, by our own clock, on every card, with the switch Off or On, with
// or without generated pictures and with the menu open. One number for what runs now. Off against On is only
// ever the last seconds before a flip of the switch against the first seconds after it, at the same frame rate:
// two moments further apart show how the scene changed, not what the switch did.
struct DelayReading {
    static constexpr unsigned kSettle = 48, kEnough = 48, kOtherKind = 16;
    static constexpr uint64_t kGapMs = 30000, kShowMs = 120000;
    struct Side {
        float ms = 0, interval = 0, wait = 0;
        unsigned n = 0;
        uint64_t at = 0;
        void Add(float m, float i, float w, uint64_t now)
        {
            const float a = 1.f / float((std::min)(++n, kEnough));
            if (ms > 0) { m = (std::min)(m, 3.f * ms); i = (std::min)(i, 3.f * interval); }
            ms += (m - ms) * a; interval += (i - interval) * a; wait += (w - wait) * a;
            at = now;
        }
    };
    struct Kind { // without generated pictures, or with them
        Side live, before, pair[2];
        bool on = false, compared = false;
        unsigned settle = kSettle;
        uint64_t paired_at = 0;
    };
    Kind kinds[2];
    unsigned current = 0, other = 0;

    void Reset() { *this = {}; }
    // A hitch or a scene change: leave out the frames until the line in front of the card is itself again.
    void Disturbed() { for (auto& k : kinds) k.settle = kSettle; }
    void Add(bool on, bool pictures, float ms, float interval, float wait, uint64_t now)
    {
        if (!(ms > 0 && ms < 1000.f && interval > 0 && interval < 1000.f)) return;
        if (pictures != (current != 0)) { // Frame Generation leaves single frames out; that is not a change
            if (++other < kOtherKind) return;
            current = pictures; Disturbed();
        }
        other = 0;
        Kind& k = kinds[current];
        if (k.on != on) {
            k.before = k.live.n >= kEnough ? k.live : Side{};
            k.live = {};
            k.on = on; k.compared = false; k.paired_at = 0; k.settle = (std::max)(k.settle, kSettle);
        }
        if (k.settle) { --k.settle; return; }
        if (!k.live.n && k.before.n && now - k.before.at > kGapMs) k.before = {};
        k.live.Add(ms, interval, wait, now);
        if (k.compared || k.live.n < kEnough) return;
        k.compared = true;
        if (!k.before.n || !SameRate(k.before, k.live)) return;
        k.pair[on] = k.live; k.pair[!on] = k.before;
        k.paired_at = now;
    }
    static bool SameRate(const Side& a, const Side& b) { return a.interval <= 1.1f * b.interval && b.interval <= 1.1f * a.interval; }
    // generating: Frame Generation is switched on. It rests while the menu is open, so what was measured
    // while playing is shown then.
    template<size_t N>
    void Text(char (&text)[N], bool on, bool generating, uint64_t now) const
    {
        const bool played = generating && kinds[1].on == on && kinds[1].live.n >= kEnough;
        const Kind& k = kinds[played ? 1 : current];
        const char* name = played ? "Latency with Frame Generation" : "Latency";
        if (k.on != on || k.live.n < 8) { std::snprintf(text, N, "%s   measuring...", name); return; }
        if (k.paired_at && now - k.paired_at <= kShowMs && SameRate(k.live, k.pair[on])) {
            const float off_ms = k.pair[0].ms, on_ms = k.pair[1].ms;
            // Without a wait the switch did nothing: any difference came from the scene.
            if (k.pair[1].wait > .2f && std::fabs(off_ms - on_ms) > (std::max)(.5f, .05f * off_ms)) {
                std::snprintf(text, N, "%s   Off %.1f ms   |   On %.1f ms", name, off_ms, on_ms);
                return;
            }
            std::snprintf(text, N, on ? "%s   %.1f ms. Already as low as frame pacing can make it." :
                                        "%s   %.1f ms. Frame pacing would not lower it here.", name, k.live.ms);
            return;
        }
        std::snprintf(text, N, on && k.live.wait <= .2f ? "%s   %.1f ms. Already as low as frame pacing can make it." :
                                                          "%s   %.1f ms", name, k.live.ms);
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

// Does the screen follow the game (variable refresh: G-Sync, FreeSync, Adaptive-Sync) or keep its own rate?
// Measured from Windows' statistics of the game's own swap chain, so every graphics card is treated the same:
// a fixed screen goes on refreshing at its full rate while the game shows fewer pictures; a variable one
// refreshes exactly as often as pictures arrive. At the full rate the two look alike, so while the answer is
// unknown the game is held just under the limit for a few seconds, which tells them apart.
struct ScreenWatch {
    enum class Kind : uint8_t { Unknown, Fixed, Variable };
    static constexpr uint64_t kTrialUs = 10000000; // no answer after this long at the limit: treat as fixed
    static constexpr float kSlowest = 50.f; // under its own minimum a variable screen repeats pictures too
    Kind kind = Kind::Unknown, pending = Kind::Unknown;
    float hz = 0, top = 0;          // Windows' current rate, the display's highest
    float refreshed = 0, shown = 0; // both per second, over the last window
    uint64_t trial_us = 0;

    // From IDXGISwapChain::GetFrameStatistics. A failed answer includes a change of display mode.
    void Sample(uint64_t now_us, bool ok, uint32_t refreshes, uint32_t presents, uint64_t sync_us, float hz_now, float top_now)
    {
        if (!ok || !sync_us || hz_now != hz || top_now != top) {
            const uint64_t spent = hz_now == hz && top_now == top ? trial_us : 0; // failing answers earn no new trial
            *this = {};
            hz = hz_now; top = top_now; trial_us = spent;
        }
        if (!ok || !sync_us || !(hz > 1.f) || top < hz) return;
        // A successful call can keep returning the same old refresh.
        if (sync_us == last_sync) return;
        if (sync_us < last_sync) { kind = Kind::Unknown; base_us = asked = 0; }
        last_sync = sync_us;
        answered = now_us;
        if (!base_us) {
            pending = Kind::Unknown;
            refreshed = shown = 0;
            invalid = false;
            Base(refreshes, presents, sync_us);
            return;
        }
        const uint64_t span = sync_us - base_us;
        if (span < (hz < 100.f ? 2000000u : 1000000u)) return;
        const float seconds = float(double(span) * 1e-6);
        const float r = float(refreshes - base_refreshes) / seconds, p = float(presents - base_presents) / seconds;
        Base(refreshes, presents, sync_us);
        // A pause, an empty window or a counter restart breaks the evidence
        // chain. Neither side of a gap can prove that the screen changed rate.
        const float tolerance = (std::max)(.01f * top, 1.5f / seconds);
        invalid = seconds > 5.f || !r || !p || r > top + tolerance || p > r + tolerance;
        if (invalid || r < kSlowest || p < kSlowest) {
            pending = Kind::Unknown;
            refreshed = shown = 0;
            return;
        }
        const float full = r > hz * 1.01f ? top : hz; // Windows can report a lowered desktop rate
        const float under = RefreshHold::CeilingFps(full, true), middle = (under + full) / 2.f;
        const bool together = std::fabs(r - p) <= (std::max)(.01f * p, 1.5f / seconds);
        const bool as_held = std::fabs(r - under) <= .006f * under, moved = refreshed > 0 && std::fabs(r - refreshed) > .01f * r;
        Kind says = Kind::Unknown;
        // Equal counts at the midpoint (e.g. 119 and 119 in two seconds
        // on a 60 Hz screen) cannot prove an extra fixed refresh.
        if (r >= middle && p <= middle && !together) says = Kind::Fixed;
        else if (r < middle && together && (as_held || moved)) says = Kind::Variable;
        refreshed = r; shown = p;
        // Confirm the rate along with the type. A later slow scene can
        // interrupt voting without changing the display's established mode.
        if (says != Kind::Unknown && says == pending && (says != Kind::Fixed || pending_hz == full)) {
            kind = says;
            fixed_hz = says == Kind::Fixed ? full : 0.f;
            // Only a confirmed answer ends this trial. After a later pause
            // the next probe gets its full budget, even on the same display.
            trial_us = 0;
        }
        pending_hz = full;
        pending = says; // only consecutive, decisive windows can agree
    }
    void Expire(uint64_t now_us)
    {
        if (answered && now_us > answered + 1000000) {
            kind = pending = Kind::Unknown;
            refreshed = shown = 0;
            base_us = answered = asked = 0;
        }
    }
    // Windows can list a faster mode than the one actually scanning out.
    // Only use the lower rate when the fixed-refresh observations support it.
    float FixedLimit(float maximum) const
    {
        return kind == Kind::Fixed && fixed_hz > 1.f ? fixed_hz : maximum;
    }
    // Hold the game just under the limit? driver: a graphics driver already says the refresh is variable.
    bool Holds(uint64_t now_us, bool driver)
    {
        Expire(now_us);
        if (kind != Kind::Unknown) return kind == Kind::Variable;
        if (driver) return true;
        if (!answered || invalid) return false; // no open-ended trial on broken counters
        // Allow the initial probe, but only charge time observed near the
        // ceiling. A slow or discarded window has no such evidence.
        if (asked && now_us > asked && now_us - asked < 250000 && shown > .9f * hz) trial_us += now_us - asked;
        asked = now_us;
        return trial_us < kTrialUs;
    }
    const char* Name() const { return kind == Kind::Variable ? "variable" : kind == Kind::Fixed ? "fixed" : "not known yet"; }

private:
    float fixed_hz = 0, pending_hz = 0;
    bool invalid = false;
    void Base(uint32_t r, uint32_t p, uint64_t at) { base_refreshes = r; base_presents = p; base_us = at; }
    uint32_t base_refreshes = 0, base_presents = 0;
    uint64_t base_us = 0, answered = 0, asked = 0, last_sync = 0;
};

} // namespace na::latency
