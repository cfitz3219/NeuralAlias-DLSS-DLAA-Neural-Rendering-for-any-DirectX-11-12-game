// Object motion (draw replay) switching itself on and off (core/replay_governor.hpp).
#include "test_support.hpp"
#include "core/replay_governor.hpp"
using namespace na::replay_governor;
namespace {
void Run(Governor& g, uint32_t seconds, uint32_t fps, int32_t unmeasured) { for (uint32_t i = 0; i < seconds; ++i) g.Step(fps, unmeasured); }
} // namespace
int main() { return test::run({
    {"replay starts off and stays off while optical flow measures the picture", [] {
        Governor g;
        CHECK(!g.On() && g.Reason() == Why::Starting);
        Run(g, 60, 90, 2);
        CHECK(!g.On() && g.Reason() == Why::FlowEnough);
    }},
    {"flow short for three seconds with room in the frame rate: replay starts", [] {
        Governor g;
        Run(g, 2, 90, 20);
        CHECK(!g.On());
        CHECK(g.Step(90, 20) && g.On() && g.Reason() == Why::FlowShort);
        // One good second does not stop it; five in a row do.
        Run(g, 4, 90, 1);
        CHECK(g.On());
        CHECK(g.Step(90, 1) && !g.On() && g.Reason() == Why::FlowEnough);
    }},
    {"a share between the two marks changes nothing", [] {
        Governor g;
        Run(g, 30, 90, 6);
        CHECK(!g.On());
        Run(g, 3, 90, 20);
        CHECK(g.On());
        Run(g, 30, 90, 6);
        CHECK(g.On());
    }},
    {"no flow measurement counts as flow not being enough", [] {
        Governor g;
        Run(g, 3, 90, -1);
        CHECK(g.On() && g.Reason() == Why::FlowShort);
    }},
    {"frame rate at 51 for two seconds stops replay, and it rests before trying again", [] {
        Governor g;
        Run(g, 3, 90, 20);
        CHECK(g.On());
        g.Step(51, 20);
        CHECK(g.On());
        CHECK(g.Step(51, 20) && !g.On() && g.Reason() == Why::FpsLow && g.RestLeft() == 30);
        Run(g, 29, 90, 20);
        CHECK(!g.On() && g.Reason() == Why::FpsLow);
        g.Step(90, 20); // the rest is over; the picture is looked at afresh
        CHECK(!g.On() && g.Reason() == Why::Starting);
        Run(g, 3, 90, 20);
        CHECK(g.On());
    }},
    {"one slow second between fast ones does not stop it", [] {
        Governor g;
        Run(g, 3, 90, 20);
        for (int i = 0; i < 10; ++i) { g.Step(50, 20); g.Step(60, 20); }
        CHECK(g.On());
    }},
    {"each frame-rate stop makes the rest longer, up to the longest", [] {
        Governor g;
        uint32_t expect = 30;
        for (int round = 0; round < 8; ++round) {
            Run(g, 3, 90, 20);
            CHECK(g.On());
            Run(g, 2, 40, 20);
            CHECK(!g.On() && g.RestLeft() == expect);
            Run(g, expect, 90, 20);
            expect = expect * 2 > 480 ? 480 : expect * 2;
        }
        CHECK(g.FpsStops() == 8 && g.NextRest() == 480);
    }},
    {"a stop because flow is enough brings the first rest back", [] {
        Governor g;
        Run(g, 3, 90, 20); Run(g, 2, 40, 20); Run(g, 30, 90, 20);
        Run(g, 3, 90, 20);
        CHECK(g.On() && g.NextRest() == 60);
        Run(g, 5, 90, 0);
        CHECK(!g.On() && g.Reason() == Why::FlowEnough && g.NextRest() == 30);
    }},
    {"replay on with nothing moving by itself for ten seconds stops, and looks again after a minute", [] {
        Governor g;
        Run(g, 3, 90, 20);
        CHECK(g.On());
        for (int i = 0; i < 9; ++i) g.Step(90, 20, 0);
        CHECK(g.On());
        g.Step(90, 20, 2); // a mover: the count starts again
        for (int i = 0; i < 9; ++i) g.Step(90, 20, 0);
        CHECK(g.On());
        CHECK(g.Step(90, 20, 0) && !g.On() && g.Reason() == Why::NothingMoves && g.RestLeft() == 60);
        Run(g, 60, 90, 20);
        CHECK(!g.On() && g.Reason() == Why::Starting && g.NextRest() == 30);
        Run(g, 3, 90, 20);
        CHECK(g.On());
    }},
    {"flow short but the frame rate has no room: replay does not start, and says so", [] {
        Governor g;
        Run(g, 10, 54, 20);
        CHECK(!g.On() && g.Reason() == Why::NoRoom);
        Run(g, 1, 60, 20);
        CHECK(g.On());
    }},
    {"flow short but nothing moves by itself: each stop in a row waits twice as long, and a mover resets the wait", [] {
        Governor g;
        Run(g, 3, 90, 20);
        CHECK(g.On());
        for (int i = 0; i < 10; ++i) g.Step(90, 20, 0);
        CHECK(!g.On() && g.Reason() == Why::NothingMoves && g.RestLeft() == 60 && g.NextStillRest() == 120);
        Run(g, 60, 90, 20); // the wait; the picture is looked at afresh afterwards
        Run(g, 3, 90, 20);
        CHECK(g.On());
        for (int i = 0; i < 10; ++i) g.Step(90, 20, 0);
        CHECK(!g.On() && g.RestLeft() == 120 && g.StillStops() == 2);
        Run(g, 120, 90, 20);
        Run(g, 3, 90, 20);
        CHECK(g.On());
        g.Step(90, 20, 3); // something moves by itself now
        CHECK(g.NextStillRest() == 60);
        Governor h; // the wait never passes the longest rest
        for (int round = 0; round < 8; ++round) {
            for (int i = 0; i < 2000 && !h.On(); ++i) h.Step(90, 20);
            CHECK(h.On());
            for (int i = 0; i < 10; ++i) h.Step(90, 20, 0);
            CHECK(!h.On() && h.RestLeft() <= 480);
        }
        CHECK(h.RestLeft() == 480);
    }},
}); }
