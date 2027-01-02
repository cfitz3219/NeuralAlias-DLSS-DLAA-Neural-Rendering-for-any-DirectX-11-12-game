#pragma once

#include <cstdint>
#include <string>

namespace na::overlay::msaa {

// Present owns this state. No menu, device or game-setting access is needed to decide what the player sees.
enum class Stage { Quiet, Blocked, Testing, Active, Restored, Unsupported, NativeOff };
enum class Change { None, Remember, Stop };
struct Observation {
    uint64_t now;
    uint32_t samples; // 0 unknown, 1 single-sampled, >1 selected scene
    bool enabled, requested, trial, supported, restored, in_force, delivered;
    bool loading = false; // DLSS is still loading beside the game: no picture yet says nothing about this scene
};

struct Guide {
    Stage stage = Stage::Quiet;
    uint32_t samples = 0;
    uint64_t since = 0, last_delivery = 0, until = 0;
    bool prompted = false, dismissed = false, failed = false, was_blocked = false;
    bool notified_active = false;
    unsigned observations = 0;

    constexpr void Dismiss() { dismissed = true; until = 0; }
    constexpr void Choose(bool on)
    {
        failed = false;
        notified_active = false;
        last_delivery = since = until = 0;
        observations = 0;
        stage = Stage::Quiet;
        dismissed = !on;
        prompted = true;
    }

    constexpr Change Observe(const Observation& o)
    {
        if (!o.enabled || !o.samples) {
            since = last_delivery = until = 0;
            observations = 0;
            stage = Stage::Quiet;
            return Change::None;
        }
        if (!observations || samples != o.samples) {
            samples = o.samples;
            since = o.now;
            observations = 0;
            last_delivery = until = 0;
            stage = Stage::Quiet;
        }
        if (observations < 3) ++observations;
        if (o.loading) { since = o.now; last_delivery = 0; }
        if (o.delivered && (samples == 1 || (o.requested && o.in_force))) last_delivery = o.now;
        const bool delivered = last_delivery && o.now - last_delivery < 1000;
        // Filter brief loading, resize and target changes. Never infer "forced" from elapsed time.
        if (observations < 3 || o.now - since < 500) return Change::None;
        if (samples == 1) {
            if (was_blocked && delivered) {
                was_blocked = failed = dismissed = false;
                stage = Stage::NativeOff;
                until = o.now + 4000;
            }
            if (!delivered || o.now >= until) stage = Stage::Quiet;
            // The player turned MSAA off while a trial was pending. Never carry that
            // unfinished trial forward to another scene.
            return o.trial && delivered ? Change::Stop : Change::None;
        }
        // The player can opt in before the driver has proved it supports the operation.
        if (!o.supported) {
            if (stage != Stage::Unsupported) {
                dismissed = false;
                stage = Stage::Unsupported;
                until = prompted && !o.requested ? 0 : o.now + 8000;
                prompted = was_blocked = true;
            }
            return o.requested ? Change::Stop : Change::None;
        }
        if (o.requested) {
            // The runtime guard covers failed delivery after sample placement. Also cover a
            // continuous blocked scene where the driver never manages to place samples at all.
            if (o.restored || (!delivered && o.now - (last_delivery ? last_delivery : since) >= 10000)) {
                if (stage != Stage::Restored) { // told once each time
                    dismissed = false;
                    until = o.now + 8000;
                }
                failed = was_blocked = prompted = true;
                stage = Stage::Restored;
                // Only a first try ends here. A choice that worked and was saved stays the player's: a long loading
                // screen or DLSS starting again also passes ten seconds without a picture, and the guard
                // (game_msaa::Allow) tries again by itself.
                return o.trial ? Change::Stop : Change::None;
            }
            if (delivered && o.in_force) {
                if (!notified_active) {
                    notified_active = true;
                    dismissed = false;
                    until = o.trial ? o.now + 5000 : 0;
                }
                stage = Stage::Active;
                was_blocked = true;
                return o.trial ? Change::Remember : Change::None;
            }
            stage = Stage::Testing;
            until = 0;
            return Change::None;
        }
        was_blocked = true;
        stage = failed ? Stage::Restored : Stage::Blocked;
        return Change::None;
    }

    // Loading in the background or skipping a busy menu frame must not spend the only hint.
    constexpr void Drawn(uint64_t now, bool passive)
    {
        if (stage != Stage::Blocked) return;
        if (!passive) until = 0;
        else if (!prompted) until = now + 8000;
        prompted = true;
    }
    constexpr bool Toast(uint64_t now) const
    {
        return !dismissed && stage != Stage::Quiet && ((stage == Stage::Blocked && !prompted) || now < until);
    }
    constexpr bool Offer() const { return stage == Stage::Blocked || stage == Stage::Restored; }
    constexpr bool Visible(uint64_t now) const
    {
        return !dismissed && stage != Stage::Quiet && (stage != Stage::Active || now < until);
    }
    std::string Title() const
    {
        switch (stage) {
        case Stage::Blocked:
        case Stage::Unsupported: return std::to_string(samples) + "x MSAA detected";
        case Stage::Testing: return "Trying MSAA override…";
        case Stage::Restored: return "MSAA override unsuccessful";
        case Stage::Active: return "MSAA override active";
        case Stage::NativeOff: return "In-game MSAA disabled";
        default: return {};
        }
    }
    const char* Help() const
    {
        switch (stage) {
        case Stage::Blocked: return "For best performance, turn off MSAA in the game's graphics settings. If you can't, try the override for this game. It may lower FPS.";
        case Stage::Unsupported: return "Turn off MSAA in the game's graphics settings. The override is unavailable on this setup.";
        case Stage::Testing: return "Waiting for NeuralAlias to deliver the picture.";
        case Stage::Restored: return "The game's MSAA is back on. Turn it off in graphics settings or try again.";
        case Stage::Active: return "NeuralAlias is running. You can turn the override off under More.";
        case Stage::NativeOff: return "NeuralAlias is running.";
        default: return "";
        }
    }
    constexpr const char* Hint(bool controller) const
    {
        if (stage == Stage::Restored) return controller ? "Game MSAA restored. Hold Select / View / Share for 2 seconds." :
                                                        "Game MSAA restored. Press Home for options.";
        if (stage == Stage::Active || stage == Stage::NativeOff) return "NeuralAlias is running.";
        return controller ? "NeuralAlias is waiting. Hold Select / View / Share for 2 seconds for options." :
                            "NeuralAlias is waiting. Press Home for options.";
    }
};

} // namespace na::overlay::msaa
