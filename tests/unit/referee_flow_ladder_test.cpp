// Which optical flow engine measures a game (core/referee_flow_ladder.hpp): the owner's ladder of 2026-12-10,
// with one verdict for each picture (DLAA, each level) and AMD's search kept only when its motion holds up.
#include "test_support.hpp"
#include "core/referee_flow_ladder.hpp"

using namespace na::referee;
using E = FlowLadder::Engine;
using V = FlowLadder::Verdict;
using P = FlowLadder::Phase;

namespace {
// Feeds pairs of the picture being played; returns the number of engine changes asked.
int Feed(FlowLadder& l, int count, double motion_ms, double frame_ms, double fail, bool moving = true, bool camera = false)
{
    int changes = 0;
    for (int i = 0; i < count; ++i) changes += l.Observe({motion_ms, frame_ms, fail, moving, l.Picture(), camera}) ? 1 : 0;
    return changes;
}
FlowLadder Playing(uint32_t picture = 1, V earlier = V::None) { FlowLadder l; l.Play(picture, earlier); return l; }
constexpr int kWindow = 10 + 40;
}

int main() { return test::run({
    {"an ordinary cost and agreeing motion: NVIDIA, settled after one window, no change of engine", [] {
        FlowLadder l;
        CHECK(l.Running() == E::Nvidia && !l.Settled());
        CHECK(Feed(l, 1000, 9.0, 16.6, 0.9) == 0 && !l.Settled()); // no picture named yet: nothing is judged
        CHECK(l.Play(1) && l.Running() == E::Nvidia && !l.Settled());
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 0 && l.VerdictFor(1) == V::NvidiaOrdinary);
        CHECK(Feed(l, 1000, 5.0, 16.6, 0.9) == 0); // settled: nothing moves it again
        CHECK(l.Running() == E::Nvidia);
    }},
    {"still pairs do not count: a menu or a loading screen never settles the question", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, 5000, 0.6, 16.6, 0.0, false) == 0);
        CHECK(!l.Settled() && l.Running() == E::Nvidia);
    }},
    {"step 4: NVIDIA's motion fails on most moving pairs: AMD is tried, and stays when it fails clearly less", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.40) == 1);
        CHECK(!l.Settled() && l.Now() == P::AmdTrial && l.Running() == E::Amd && l.Numbers().distorted > 0.99);
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.20) == 0);
        CHECK(l.Settled() && l.Running() == E::Amd && l.Numbers().changes == 1 && l.VerdictFor(1) == V::Amd);
    }},
    {"step 4: a fast turn fails with either engine (59 against 65 %, replay of 2026-12-24): back to NVIDIA", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 1.0, 16.0, 0.585) == 1);
        CHECK(Feed(l, kWindow, 0.9, 16.0, 0.651) == 1);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 2 && l.VerdictFor(1) == V::NvidiaTried);
    }},
    {"step 4: a distorted picture is not handed to a cheaper engine that measures it no better", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 2.35, 7.4, 0.585) == 1);
        CHECK(Feed(l, kWindow, 1.2, 7.4, 0.56) == 1); // half the cost, but only 0.025 better
        CHECK(l.Settled() && l.Running() == E::Nvidia);
    }},
    {"the camera comes or goes: a window holds one kind of check only", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow - 5, 0.6, 16.6, 0.9) == 0);
        CHECK(Feed(l, kWindow - 1, 0.6, 16.6, 0.05, true, true) == 0 && !l.Settled()); // counted afresh behind the camera
        CHECK(Feed(l, 1, 0.6, 16.6, 0.05, true, true) == 0);
        CHECK(l.Settled() && l.VerdictFor(1) == V::NvidiaOrdinary && l.Numbers().distorted == 0);
    }},
    {"the camera is found in the middle of a trial: AMD does not win on another kind of check, and nothing is remembered", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.40) == 1); // no camera: AMD is tried
        CHECK(Feed(l, 20, 0.6, 16.6, 0.40) == 0);
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.10, true, true) == 1);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.VerdictFor(1) == V::None && l.Numbers().changes == 2);
        CHECK(Feed(l, 1000, 0.6, 16.6, 0.9) == 0); // no third change of engine in this launch
    }},
    {"a camera that is there for a moment during a trial does not end it", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 0.6, 16.6, 0.40) == 1);
        CHECK(Feed(l, 30, 0.6, 16.6, 0.20) == 0 && Feed(l, 8, 0.6, 16.6, 0.9, true, true) == 0);
        CHECK(Feed(l, 20, 0.6, 16.6, 0.20) == 0);
        CHECK(l.Settled() && l.Running() == E::Amd && l.VerdictFor(1) == V::Amd);
    }},
    {"a few distorted pairs are not enough", [] {
        FlowLadder l = Playing();
        int changes = 0;
        for (int i = 0; i < kWindow; ++i) changes += l.Observe({0.6, 16.6, i % 3 == 0 ? 0.5 : 0.05, true, 1}) ? 1 : 0;
        CHECK(changes == 0 && l.Settled() && l.Running() == E::Nvidia);
    }},
    {"step 3: an extraordinary cost asks for an AMD trial; AMD clearly cheaper stays", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.05) == 1); // 27 % of the frame, over 2 ms
        CHECK(!l.Settled() && l.Now() == P::AmdTrial && l.Running() == E::Amd);
        CHECK(Feed(l, kWindow, 1.5, 16.6, 0.07) == 0); // its motion fails about as often: within the mark
        CHECK(l.Settled() && l.Running() == E::Amd && l.Numbers().changes == 1);
    }},
    {"step 3: AMD cheaper but its motion fails the picture check more often: NVIDIA stays (17 against 28 %, replay of 2026-12-24)", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 2.35, 7.4, 0.167) == 1);
        CHECK(Feed(l, kWindow, 1.44, 7.4, 0.279) == 1);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.VerdictFor(1) == V::NvidiaTried);
    }},
    {"step 3: AMD about as costly: back to NVIDIA, and it stays (two changes in all)", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.05) == 1);
        CHECK(Feed(l, kWindow, 4.2, 16.6, 0.05) == 1); // under 15 % cheaper
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 2);
        CHECK(Feed(l, 1000, 9.0, 16.6, 0.9) == 0);
    }},
    {"step 3 then 4: AMD about as costly but NVIDIA distorted: AMD stays, no second change", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.60) == 1);
        CHECK(Feed(l, kWindow, 4.7, 16.6, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Amd && l.Numbers().changes == 1);
    }},
    {"under two milliseconds nothing is extraordinary, even at a high frame rate", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 1.9, 4.2, 0.05) == 0); // 45 % of a 240 fps frame, but under 2 ms
        CHECK(l.Settled() && l.Running() == E::Nvidia);
    }},
    {"A Call of Duty WWII run of 2026-12-10: 2.35 ms of a 14 ms frame is ordinary: NVIDIA stays, no trial", [] {
        FlowLadder l = Playing();
        CHECK(Feed(l, kWindow, 2.35, 14.0, 0.05) == 0);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 0);
    }},
    {"a window holds one picture: a change of mode starts it again", [] {
        FlowLadder l = Playing(1);
        CHECK(Feed(l, kWindow - 1, 0.6, 16.6, 0.05) == 0 && !l.Settled());
        CHECK(l.Play(2) && !l.Settled()); // the level came on: nothing settled on a mixed window
        CHECK(Feed(l, kWindow - 1, 0.6, 16.6, 0.05) == 0 && !l.Settled());
        CHECK(Feed(l, 1, 0.6, 16.6, 0.05) == 0 && l.Settled() && l.Running() == E::Nvidia);
        CHECK(l.VerdictFor(1) == V::None && l.VerdictFor(2) == V::NvidiaOrdinary);
        CHECK(!l.Play(2)); // the same picture again: nothing starts over
    }},
    {"the AMD trial counts only the picture NVIDIA's window was measured on", [] {
        FlowLadder l = Playing(7);
        CHECK(Feed(l, kWindow, 4.5, 16.6, 0.05) == 1 && l.Now() == P::AmdTrial);
        for (int i = 0; i < 500; ++i) CHECK(!l.Observe({0.5, 16.6, 0.05, true, 3})); // another picture: cheap there proves nothing
        CHECK(!l.Settled());
        CHECK(Feed(l, kWindow, 4.4, 16.6, 0.05) == 1);
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.Numbers().changes == 2);
    }},
    {"every picture has its own verdict: AMD at DLAA, NVIDIA at a level, and each comes back with its picture", [] {
        FlowLadder l = Playing(1);
        CHECK(Feed(l, kWindow, 2.35, 7.4, 0.05) == 1);
        CHECK(Feed(l, kWindow, 1.44, 7.4, 0.07) == 0 && l.Running() == E::Amd);
        CHECK(l.Play(4) && l.Running() == E::Nvidia && !l.Settled()); // a picture with no verdict starts from NVIDIA's engine
        CHECK(Feed(l, kWindow, 2.3, 7.4, 0.05) == 1);
        CHECK(Feed(l, kWindow, 3.0, 7.4, 0.05) == 1 && l.Running() == E::Nvidia);
        CHECK(l.VerdictFor(1) == V::Amd && l.VerdictFor(4) == V::NvidiaTried);
        CHECK(l.Play(1) && l.Settled() && l.Running() == E::Amd);
        CHECK(l.Play(4) && l.Settled() && l.Running() == E::Nvidia);
    }},
    {"windows from a fast and a crawling card are not compared, and nothing is remembered", [] {
        FlowLadder l = Playing(1);
        CHECK(Feed(l, kWindow, 6.5, 27.0, 0.05) == 1); // NVIDIA's window while the card crawls
        CHECK(Feed(l, kWindow, 3.2, 6.5, 0.05) == 1);  // AMD's after it has come back: "half the cost"
        CHECK(l.Settled() && l.Running() == E::Nvidia && l.VerdictFor(1) == V::None);
    }},
    {"a trial left for another picture is dropped, and starts again on NVIDIA's engine when that picture returns", [] {
        FlowLadder l = Playing(1);
        CHECK(Feed(l, kWindow, 2.35, 7.4, 0.05) == 1 && l.Now() == P::AmdTrial);
        CHECK(l.Play(2) && l.Running() == E::Nvidia && l.Now() == P::Watching && l.VerdictFor(1) == V::None);
        CHECK(l.Play(1) && l.Running() == E::Nvidia && l.Now() == P::Watching);
    }},
    {"a black loading screen: a vector for every plain spot is no failure and no movement, and nothing is judged", [] {
        const double screen = 3440.0 * 1440.0;
        // NVIDIA's engine on a black picture (replay of 2027-01-02): nearly every spot refused, every one of them plain.
        const double black[7]{0, 0.0389 * screen, 0, 0, 0.0055 * screen, 0.9556 * screen, 0};
        const auto p = FlowLadder::BehindCamera(black, black[5]);
        CHECK(p.camera && !p.moving && p.fail_share < 0.04 && p.plain_share > 0.95);
        FlowLadder l = Playing();
        for (int i = 0; i < 5000; ++i) { auto q = p; q.motion_ms = 1.92; q.frame_ms = 6.4; q.picture = 1; CHECK(!l.Observe(q)); }
        CHECK(!l.Settled() && l.Running() == E::Nvidia);
    }},
    {"a nearly still scene of a real game is judged, and its plain spots ask for no trial (two engines, replay of 2027-01-02)", [] {
        const double nvidia[7]{0.27, 7.49, 72.51, 0, 0.04, 18.41, 1.28}, amd[7]{1.69, 13.57, 58.11, 0, 0.01, 24.90, 1.72};
        auto n = FlowLadder::BehindCamera(nvidia, 12.68);
        const auto a = FlowLadder::BehindCamera(amd, 16.37);
        CHECK(n.moving && a.moving && n.fail_share > 0.13 && n.fail_share < 0.14 && a.fail_share > 0.22 && a.fail_share < 0.23);
        FlowLadder l = Playing();
        n.motion_ms = 0.8; n.frame_ms = 6.7; n.picture = 1;
        for (int i = 0; i < kWindow; ++i) CHECK(!l.Observe(n)); // 26 % "failed" with the plain spots: a trial
        CHECK(l.Settled() && l.VerdictFor(1) == V::NvidiaOrdinary && l.Numbers().nvidia_plain > 0.12);
    }},
    {"what the pictures spoke against still counts; the same sky costs both engines nothing", [] {
        const double nvidia[7]{10, 2, 38, 0, 5, 45, 5}, amd[7]{10, 2, 75, 0, 5, 8, 5}; // 37 of NVIDIA's 45 are sky; AMD's search left the sky alone
        const auto n = FlowLadder::BehindCamera(nvidia, 37), a = FlowLadder::BehindCamera(amd, 0);
        CHECK(n.moving && a.moving && n.fail_share == a.fail_share && n.fail_share > 0.09 && n.fail_share < 0.11);
        const double turned[7]{5, 0, 5, 0, 0, 90, 0}; // a picture really distorted: the pictures spoke against it
        CHECK(FlowLadder::BehindCamera(turned, 10).fail_share > 0.79);
        const double none[7]{};
        CHECK(!FlowLadder::BehindCamera(none, 0).moving && FlowLadder::BehindCamera(none, 0).fail_share == 0);
    }},
    {"steps 1 and 2: NVIDIA cannot run, or could not keep up: AMD for good", [] {
        FlowLadder l = Playing(2, V::NvidiaTried);
        CHECK(l.NvidiaCannot("the engine did not start on this card"));
        CHECK(l.Settled() && l.Cannot() && l.Running() == E::Amd);
        CHECK(!l.NvidiaCannot("again")); // already AMD: no change
        CHECK(Feed(l, kWindow, 0.1, 16.6, 0.0) == 0 && l.Running() == E::Amd);
        CHECK(!l.Play(3, V::NvidiaOrdinary) && l.Running() == E::Amd); // on every picture, whatever was remembered
    }},
    {"an engine that stopped in one launch is tried again at the next; one that keeps stopping is not", [] {
        CHECK(!FlowLadder::KeepsStopping(0, 0) && !FlowLadder::KeepsStopping(1, 0) && !FlowLadder::KeepsStopping(2, 0));
        CHECK(FlowLadder::KeepsStopping(3, 0) && FlowLadder::KeepsStopping(3, 3)); // it works a while and stops, every time
        CHECK(!FlowLadder::KeepsStopping(3, 20)); // three bad launches in many good ones
    }},
    {"a remembered verdict settles its picture at once and is never retried", [] {
        FlowLadder a = Playing(1, V::Amd), b = Playing(1, V::NvidiaOrdinary), c = Playing(1, V::NvidiaTried);
        CHECK(a.Settled() && a.Running() == E::Amd);
        CHECK(b.Settled() && b.Running() == E::Nvidia && b.Numbers().changes == 0);
        CHECK(c.Settled() && c.Running() == E::Nvidia && c.Numbers().changes == 0);
        CHECK(Feed(a, kWindow, 0.1, 16.6, 0.0) == 0 && Feed(b, kWindow, 9.0, 16.6, 0.9) == 0 && Feed(c, kWindow, 9.0, 16.6, 0.9) == 0);
        CHECK(a.Running() == E::Amd && b.Running() == E::Nvidia && c.Running() == E::Nvidia);
    }},
}); }
