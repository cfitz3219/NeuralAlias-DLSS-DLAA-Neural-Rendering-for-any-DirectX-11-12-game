// Which optical flow engine measures a game (core/referee_flow_ladder.hpp): the owner's ladder of 2026-12-10.
#include "test_support.hpp"
#include "core/referee_flow_ladder.hpp"

using namespace na::referee;
using E = FlowLadder::Engine;

namespace {
// Feeds pairs until the ladder answers or the count runs out; returns the number of engine changes asked.
int Feed(FlowLadder& l, int count, double motion_ms, double frame_ms, double fail, bool moving = true)
{
    int changes = 0;
    for (int i = 0; i < count; ++i) changes += l.Observe({motion_ms, frame_ms, fail, moving}) ? 1 : 0;
    return changes;
}
constexpr int kWindow = 10 + 40;
}

int main() { return test::run({
    {"an ordinary cost and agreeing motion: NVIDIA, settled after one window, no change of engine", [] {
        FlowLadder l;
        CHECK(l.Running() == E::Nvidia && !l.Settled());
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 0);
        CHECK(Feed(l, 1000, 5.0, 16.6, 0.9) == 0); // settled: nothing moves it again
        CHECK(l.Running() == E::Nvidia);
    }},
    {"still pairs do not count: a menu or a loading screen never settles the question", [] {
        FlowLadder l;
        CHECK(Feed(l, 5000, 0.6, 16.6, 0.0, false) == 0);
        CHECK(!l.Settled() && l.Running() == E::Nvidia);
    }},
    {"step 4: NVIDIA's motion fails the picture check on most moving pairs: AMD, once, for good", [] {
        FlowLadder l;
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.40) == 1);
        CHECK(l.Settled() && l.Running() == E::Amd && l.Numbers().changes == 1);
        CHECK(l.Numbers().distorted > 0.99);
    }},
    {"a few distorted pairs are not enough", [] {
        FlowLadder l;
        int changes = 0;
        for (int i = 0; i < kWindow; ++i) changes += l.Observe({0.6, 16.6, i % 3 == 0 ? 0.5 : 0.05, true}) ? 1 : 0;
        CHECK(changes == 0 && l.Settled() && l.Running() == E::Nvidia);
    }},
    {"step 3: an extraordinary cost asks for an AMD trial; AMD clearly cheaper stays", [] {
        FlowLadder l;
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.05) == 1); // 27 % of the frame, over 2 ms
        CHECK(!l.Settled() && l.Now() == FlowLadder::Phase::AmdTrial && l.Running() == E::Amd);
        CHECK(Feed(l, kWindow, 1.5, 16.6, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Amd && l.Numbers().changes == 1);
    }},
    {"step 3: AMD about as costly: back to NVIDIA, and it stays (two changes in all)", [] {
        FlowLadder l;
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.05) == 1);
        CHECK(Feed(l, kWindow, 4.2, 16.6, 0.05) == 1); // under 15 % cheaper
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 2);
        CHECK(Feed(l, 1000, 9.0, 16.6, 0.9) == 0);
    }},
    {"step 3 then 4: AMD about as costly but NVIDIA distorted: AMD stays, no second change", [] {
        FlowLadder l;
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.60) == 1);
        CHECK(Feed(l, kWindow, 4.7, 16.6, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Amd && l.Numbers().changes == 1);
    }},
    {"under two milliseconds nothing is extraordinary, even at a high frame rate", [] {
        FlowLadder l;
        CHECK(Feed(l, kWindow, 1.9, 4.2, 0.05) == 0); // 45 % of a 240 fps frame, but under 2 ms
        CHECK(l.Settled() && l.Running() == E::Nvidia);
    }},
    {"A Call of Duty WWII run of 2026-12-10: 2.35 ms of a 14 ms frame is ordinary: NVIDIA stays, no trial", [] {
        FlowLadder l;
        CHECK(Feed(l, kWindow, 2.35, 14.0, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 0);
    }},
    {"a window holds one picture: a change of mode starts it again", [] {
        FlowLadder l;
        for (int i = 0; i < kWindow - 1; ++i) CHECK(!l.Observe({0.6, 16.6, 0.05, true, 1}));
        CHECK(!l.Observe({0.6, 16.6, 0.05, true, 2}) && !l.Settled()); // the level came on: nothing settled on a mixed window
        for (int i = 0; i < kWindow - 2; ++i) CHECK(!l.Observe({0.6, 16.6, 0.05, true, 2}));
        CHECK(!l.Settled());
        l.Observe({0.6, 16.6, 0.05, true, 2});
        CHECK(l.Settled() && l.Running() == E::Nvidia);
    }},
    {"the AMD trial counts only the picture NVIDIA's window was measured on", [] {
        FlowLadder l;
        int changes = 0;
        for (int i = 0; i < kWindow; ++i) changes += l.Observe({4.5, 16.6, 0.05, true, 7}) ? 1 : 0;
        CHECK(changes == 1 && l.Now() == FlowLadder::Phase::AmdTrial);
        for (int i = 0; i < 500; ++i) CHECK(!l.Observe({0.5, 16.6, 0.05, true, 9})); // another picture: cheap there proves nothing
        CHECK(!l.Settled());
        for (int i = 0; i < kWindow; ++i) changes += l.Observe({4.4, 16.6, 0.05, true, 7}) ? 1 : 0;
        CHECK(l.Settled() && l.Running() == E::Nvidia && changes == 2);
    }},
    {"steps 1 and 2: NVIDIA cannot run, or could not keep up: AMD for good", [] {
        FlowLadder l;
        CHECK(l.NvidiaCannot("the engine did not start on this card"));
        CHECK(l.Settled() && l.Running() == E::Amd);
        CHECK(!l.NvidiaCannot("again")); // already AMD: no change
        CHECK(Feed(l, kWindow, 0.1, 16.6, 0.0) == 0 && l.Running() == E::Amd);
    }},
    {"a remembered verdict settles at once and is never retried", [] {
        FlowLadder a, b;
        a.Remembered(E::Amd); b.Remembered(E::Nvidia);
        CHECK(a.Settled() && a.Running() == E::Amd && a.Numbers().changes == 0);
        CHECK(b.Settled() && b.Running() == E::Nvidia);
        CHECK(Feed(a, kWindow, 0.1, 16.6, 0.0) == 0 && Feed(b, kWindow, 9.0, 16.6, 0.9) == 0);
    }},
}); }
