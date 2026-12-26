// Opening the menu with a controller must not act in the game. Select + Start came first and also opened the games' own
// settings; holding Select replaced it, and then the end of the hold reached the game. Each case names its repair.
#include "test_support.hpp"
#include "core/gamepad/pad_map.hpp"
using namespace na::pad;

namespace {
// The controller, the thread that watches it, and a game that asks for it only at some moments.
struct Play {
    HoldToOpen hold;
    SelectGate gate;
    uint64_t now = 1000;
    bool down = false, used = false, menu = false, seen = false; // seen: the game was shown Select at least once
    void Pass(uint64_t ms, uint16_t buttons, bool game_asks)
    {
        for (uint64_t end = now + ms; now < end; now += 10) {
            const bool pressed = (buttons & kBack) != 0;
            if (pressed && !down) used = false; // a new press starts afresh
            down = pressed;
            if (hold.Update(buttons, now)) { used = true; menu = !menu; }
            if (game_asks && (gate.Filter(buttons, used, now) & kBack)) seen = true;
        }
    }
};
} // namespace

int main() { return test::run({
    {"Select + Start opens nothing, and Start stays the game's own (7c9a1ea1)", [] {
        HoldToOpen hold; SelectGate gate;
        CHECK(!hold.Update(kBack | kStart, 1000) && !hold.Update(kBack | kStart, 1500));
        CHECK(gate.Filter(kStart, false, 2000) == kStart);
    }},
    {"a quick press of Select still reaches the game when it is let go", [] {
        Play p;
        p.Pass(200, kBack, true); CHECK(!p.seen && !p.menu);
        p.Pass(50, 0, true); CHECK(p.seen);
    }},
    {"a two second hold opens the menu once and the game never sees Select", [] {
        Play p;
        p.Pass(3000, kBack, true); CHECK(p.menu && !p.seen);
        p.Pass(500, 0, true); CHECK(p.menu && !p.seen);
    }},
    {"nor when the game only looked at the pad again after the menu had opened (9153273d)", [] {
        Play p;
        p.Pass(2100, kBack, false); CHECK(p.menu);
        p.Pass(200, kBack, true);  // the game looks again: Select is still down
        p.Pass(500, 0, true);
        CHECK(!p.seen);
    }},
    {"a change made only by us moves the packet number on, or games skip it (9153273d)", [] {
        PacketCounter c;
        const uint32_t a = c.Shown(7, 0, false);
        const uint32_t tap = c.Shown(7, kBack, false); // the held-back Select arrives; the pad itself did not change
        CHECK(tap != a);
        CHECK(c.Shown(7, kBack, false) == tap);        // nothing new: the same number
        CHECK(c.Shown(7, kBack, true) != tap);         // the menu opens: the pad rests
    }},
}); }
