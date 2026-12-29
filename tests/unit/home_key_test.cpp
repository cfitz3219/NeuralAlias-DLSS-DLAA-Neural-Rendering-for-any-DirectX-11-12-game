#include "test_support.hpp"
#include "core/home_key.hpp"

using neural_alias::HomeKey;

int main()
{
    return test::run({
        {"a press with its message counts once, whichever is seen first", [] {
            HomeKey k;
            CHECK(!k.Look(false, true, 1000));
            CHECK(!k.Look(true, true, 1010)); // the state first
            CHECK(k.Message(1009));
            for (uint32_t t = 1020; t < 1600; t += 10) CHECK(!k.Look(true, true, t));
            CHECK(!k.Look(false, true, 1610));
            CHECK(k.Message(2000)); // the message first, and the next look long after
            for (uint32_t t = 2100; t < 2600; t += 100) CHECK(!k.Look(true, true, t));
            CHECK(!k.Look(false, true, 2610));
        }},
        {"without a message the press counts after a moment, once, however long it is held", [] {
            HomeKey k;
            k.Look(false, true, 0);
            int counted = 0;
            for (uint32_t t = 10; t < 3000; t += 10) counted += k.Look(true, true, t);
            CHECK(counted == 1);
            k.Look(false, true, 3000);
            for (uint32_t t = 3010; t < 3400; t += 10) counted += k.Look(t < 3040, true, t); // a short tap
            CHECK(counted == 2);
        }},
        {"a message that comes after the press was believed does not undo it", [] {
            HomeKey k;
            k.Look(false, true, 0);
            k.Look(true, true, 100);
            CHECK(k.Look(true, true, 260));
            CHECK(!k.Message(98)); // the window was busy for a while
            CHECK(!k.Look(false, true, 300));
            CHECK(k.Message(900)); // the next press
        }},
        {"a tap too short to be seen does not swallow the next press", [] {
            HomeKey k;
            k.Look(false, true, 0);
            CHECK(k.Message(5));
            CHECK(!k.Look(false, true, 20));
            CHECK(!k.Look(true, true, 500));
            CHECK(k.Look(true, true, 700)); // whose message never came
        }},
        {"a key held since another program was in front opens nothing until it is pressed again", [] {
            HomeKey k;
            CHECK(!k.Look(false, true, 0));
            CHECK(!k.Look(false, false, 10));
            CHECK(!k.Look(true, false, 20)); // pressed in the other program
            for (uint32_t t = 30; t < 1000; t += 10) CHECK(!k.Look(true, true, t));
            CHECK(!k.Message(500)); // its repeats reach the game's window now
            CHECK(!k.Look(false, true, 1000));
            CHECK(k.Message(1100)); // the next press is the game's
            CHECK(!k.Look(false, true, 1200));
            // A game that shows no picture while it is behind sees the key only on its return.
            CHECK(!k.Look(false, false, 2000));
            for (uint32_t t = 5000; t < 5400; t += 10) CHECK(!k.Look(true, true, t));
            CHECK(!k.Look(false, true, 5400));
            CHECK(!k.Look(true, true, 6000));
            CHECK(k.Look(true, true, 6200)); // without messages
            // Held in the game, away and back: still the one press.
            for (uint32_t t = 6300; t < 7000; t += 10) CHECK(!k.Look(true, t < 6500 || t > 6700, t));
        }},
        {"the clock may wrap", [] {
            HomeKey k;
            k.Look(false, true, 0xfffffff0u);
            CHECK(!k.Look(true, true, 0xfffffff8u));
            CHECK(k.Look(true, true, 200));
            CHECK(!k.Message(0xfffffff7u));
        }},
    });
}
