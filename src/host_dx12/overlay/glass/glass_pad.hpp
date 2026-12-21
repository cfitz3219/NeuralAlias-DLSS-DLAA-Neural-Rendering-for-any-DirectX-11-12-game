// The controller (and Escape) in the glass menu, one set of rules for DX11, DX12 and Vulkan
// (glass_menu.cpp and src/host_vk/menu/vk_menu.cpp both drive their menu through it):
//  - the D-pad or left stick moves the focus between controls; held, it keeps moving;
//  - A is Enter on the focused control;
//  - on a slider, hold A and push left or right (stick or D-pad) to change it; held, it keeps
//    going and speeds up; without A, left and right move to the neighbouring controls;
//  - B goes back one step: the LOD list, then the Debug menu (to the main cards), then More, and
//    when nothing is open it closes the menu;
//  - the shoulder buttons step to the previous / next control.
// The mouse and keyboard keep working beside it; whichever is used last simply acts.
// Include after <RmlUi/Core.h>.
#pragma once

#include "glass_model.hpp"
#include "glass_view.hpp"

#include <cstdint>

namespace na::glass {

class PadDriver {
public:
    // The menu opened with `held` already down: those belong to the game (or to the held Select that opened it)
    // and act only once let go.
    void Opened(uint32_t held)
    {
        held_ = held;
        keys_down_ = 0;
        repeat_bit_ = 0;
    }

    // One menu frame. `pad` is the PadBit values held now, `escape` the Escape key went down,
    // `now` seconds on any steady clock. True: close the menu.
    bool Apply(Rml::Context* context, View& view, uint32_t pad, bool escape, double now)
    {
        const uint32_t pressed = pad & ~held_, released = held_ & ~pad;
        held_ = pad;
        const uint32_t kDirections = kPadUp | kPadDown | kPadLeft | kPadRight;
        const uint32_t kSideways = kPadLeft | kPadRight;

        // Let go: whatever Enter or arrow key the menu is holding down for the controller goes up.
        for (const Map& k : kKeys)
            if ((released & k.bit) && (keys_down_ & k.bit)) { context->ProcessKeyUp(k.key, 0); keys_down_ &= ~k.bit; }

        const bool slider = view.ControlFocused() && view.SliderFocused();
        const bool adjusting = slider && (pad & kPadAccept);
        view.SetAdjusting(adjusting);

        // Which direction acts this frame: a fresh press at once, a held one again after a pause.
        uint32_t act = 0;
        const uint32_t dir = pad & kDirections;
        if (pressed & kDirections) {
            repeat_bit_ = pressed & kDirections;
            repeat_bit_ &= ~(repeat_bit_ - 1); // one of them
            repeat_since_ = now;
            repeat_next_ = now + (adjusting ? kAdjustDelay : kMoveDelay);
            act = repeat_bit_;
        } else if (repeat_bit_ && (dir & repeat_bit_)) {
            if (now >= repeat_next_) {
                act = repeat_bit_;
                repeat_next_ = now + (adjusting ? kAdjustEvery : kMoveEvery);
            }
        } else {
            repeat_bit_ = 0;
        }

        if (act) {
            if (!view.ControlFocused()) {
                Step(context, true); // the first press only shows where the focus is
            } else if (adjusting) {
                if (act & kSideways) {
                    // Held longer than a second: bigger steps, so the whole range is a few seconds away.
                    const int steps = now - repeat_since_ > 1.0 ? 4 : 1;
                    const auto key = act == kPadRight ? Rml::Input::KI_RIGHT : Rml::Input::KI_LEFT;
                    for (int i = 0; i < steps; ++i) { context->ProcessKeyDown(key, 0); context->ProcessKeyUp(key, 0); }
                }
                // Up and down do nothing while A holds the slider: the value is being set.
            } else if (slider) {
                // A slider takes left/right as its own; without A they move on, as up and down do.
                Step(context, act == kPadDown || act == kPadRight);
            } else {
                const Rml::Input::KeyIdentifier key = act == kPadUp ? Rml::Input::KI_UP : act == kPadDown ? Rml::Input::KI_DOWN
                                                    : act == kPadLeft ? Rml::Input::KI_LEFT : Rml::Input::KI_RIGHT;
                context->ProcessKeyDown(key, 0);
                context->ProcessKeyUp(key, 0);
            }
        }

        if (pressed & kPadAccept) {
            if (!view.ControlFocused()) Step(context, true);
            else if (!slider) { context->ProcessKeyDown(Rml::Input::KI_RETURN, 0); keys_down_ |= kPadAccept; }
        }
        if (pressed & kPadPrevious) Step(context, false);
        if (pressed & kPadNext) Step(context, true);
        if (escape || (pressed & kPadBack)) {
            view.SetAdjusting(false);
            if (!view.Back()) return true;
        }
        return false;
    }

private:
    static void Step(Rml::Context* context, bool forward)
    {
        context->ProcessKeyDown(Rml::Input::KI_TAB, forward ? 0 : Rml::Input::KM_SHIFT);
        context->ProcessKeyUp(Rml::Input::KI_TAB, forward ? 0 : Rml::Input::KM_SHIFT);
    }
    struct Map { uint32_t bit; Rml::Input::KeyIdentifier key; };
    static constexpr Map kKeys[] = {{kPadAccept, Rml::Input::KI_RETURN}};
    static constexpr double kMoveDelay = 0.40, kMoveEvery = 0.16;    // moving between controls
    static constexpr double kAdjustDelay = 0.30, kAdjustEvery = 0.04; // a slider: 25 steps a second once held

    uint32_t held_ = 0, keys_down_ = 0, repeat_bit_ = 0;
    double repeat_since_ = 0, repeat_next_ = 0;
};

} // namespace na::glass
