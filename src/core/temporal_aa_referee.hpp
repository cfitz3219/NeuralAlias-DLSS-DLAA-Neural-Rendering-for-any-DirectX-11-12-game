// DLAA taking the place of the game's own temporal anti-aliasing (temporal_aa.hpp) is a change of the picture like every
// other one the Referee allows: it asks for the floor (referee_coordinator.hpp), is an experiment until DLAA has
// delivered there for a while, and is then kept, or taken back when it did not work. Working before the game's pass
// (Way::Under) is no experiment: DLAA is only told the shift that is in the picture anyway, so it needs no permission
// and is what runs while the Referee is busy with something else.
//
// `Host` answers for the Referee: bool Claim(), void State(uint64_t value, bool experimenting), void NewSetting().
#pragma once
#include "temporal_aa.hpp"

namespace na::taa {

class RefereeFloor {
public:
    static constexpr uint32_t kProvenFrames = 60; // delivered in a row: the change is kept
    // A try that has not been proven by then is taken back: DLAA's picture reached the pass's place on some frames and
    // not on others, which shows as a flicker between two pictures, and the Referee's floor is not held for it any
    // longer (it ends a try by itself after a minute). The Referee's rest, longer after each take-back, spaces the tries.
    static constexpr uint32_t kTrialFrames = 600;

    // After RouteLedger::Decide, once a frame: the way the Referee allows. `delivered`: DLAA's picture stood in the
    // pass's place on the frame that just ended.
    template<class Host>
    RoutePlan Ask(RoutePlan plan, const RouteOne& r, bool delivered, Host&& host)
    {
        const uint64_t sig = r.shader ? RouteLedger::Signature(r) : 0;
        if (uint8_t(plan.way) < uint8_t(Way::Cover)) {
            if (way_ != Way::None) {
                // Never worked there: taken back, and the Referee rests before the next try. It had worked, or the game,
                // the player or DLAA itself changed something in the middle of the try: nothing was wrong with the change.
                kept_ = kept_ || !plan.failed;
                host.State(0, false);
                way_ = Way::None;
                trial_ = false;
            }
            return plan;
        }
        if (way_ != Way::None && sig != sig_) { // the game draws another pass now (its TAA setting was changed)
            host.State(0, false);
            way_ = Way::None;
            trial_ = false;
            kept_ = true;
        }
        if (way_ == Way::None) {
            if (kept_ || (sig_ && sig != sig_)) host.NewSetting(); // the game's doing, not a failed try: no rest to wait out
            kept_ = false;
            sig_ = sig;
            // What was in force before: the Referee judges an experiment by whether it ends where it began.
            if (!before_told_) host.State(0, false);
            before_told_ = true;
            if (!host.Claim()) return {Way::Under, "the Referee does not give the floor now (another try on the picture, or a rest after one taken back): DLAA works before the pass"};
            way_ = plan.way;
            trial_ = true;
            run_ = tried_ = 0;
            host.State(uint64_t(way_), true);
            return plan;
        }
        if (way_ != plan.way) { // the next weaker way, or back to the stronger one: the same question, asked anew
            way_ = plan.way;
            run_ = 0;
            host.State(uint64_t(way_), trial_);
        }
        run_ = delivered ? run_ + 1 : 0;
        if (trial_ && run_ >= kProvenFrames) {
            trial_ = false;
            kept_ = true;
            host.State(uint64_t(way_), false);
        } else if (trial_ && ++tried_ >= kTrialFrames) {
            host.State(0, false); // back where it began: the Referee counts it as taken back, and rests
            way_ = Way::None;
            trial_ = false;
            return {Way::Under, "DLAA's picture did not hold the pass's place steadily: it works before the pass, and tries again after a rest"};
        }
        return plan;
    }
    bool trial() const { return trial_; }
    // The graphics device went away with everything on it: nothing of ours is in force any more.
    template<class Host> void Release(Host&& host)
    {
        if (way_ != Way::None) host.State(0, false);
        *this = RefereeFloor{};
    }

private:
    Way way_ = Way::None; // what the Referee was told is in force (None: nothing in the pass's place)
    bool trial_ = false, before_told_ = false;
    bool kept_ = false; // the last change was kept, or ended through no fault of its own: the next one has no rest to wait out
    uint32_t run_ = 0, tried_ = 0;
    uint64_t sig_ = 0;
};

} // namespace na::taa
