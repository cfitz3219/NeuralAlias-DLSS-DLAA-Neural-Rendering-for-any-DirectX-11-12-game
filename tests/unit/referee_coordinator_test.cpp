// The Referee's coordinator (core/referee_coordinator.hpp): one experiment on the picture at a time, a hold
// after every change, a growing rest after a take-back; and the judges that keep their evidence when told
// "not now" (core/referee_dropout.hpp, core/referee_coverage.hpp).
#include "test_support.hpp"
#include "core/referee_coordinator.hpp"
#include "core/referee_coverage.hpp"
#include "core/referee_dropout.hpp"

#include <cstring>

using namespace na::referee;

namespace {
constexpr unsigned kCells = 220;
using Answer = Coordinator::Answer;
} // namespace

int main() { return test::run({
    {"only a kept recipe surviving the hold becomes durable", [] {
        Coordinator c;
        c.State(Control::WorldRoute, 1, 0, false, 10);
        const auto decision = c.Claim(Control::WorldRoute, 1, 2, 20);
        CHECK(decision);
        c.State(Control::WorldRoute, 1, 0, true, 20);
        c.State(Control::WorldRoute, 1, 2, false, 30);
        Coordinator::ProvenRecipe recipe;
        c.Tick(30 + Coordinator::kHoldMs - 1);
        CHECK(!c.TakeProof(recipe) && c.Proven(Control::WorldRoute, 1) == 0);
        c.Tick(30 + Coordinator::kHoldMs);
        CHECK(c.TakeProof(recipe) && recipe.decision == decision && recipe.value == 2);
        CHECK(c.Proven(Control::WorldRoute, 1) == 2 && !c.TakeProof(recipe));
    }},
    {"a recipe is scoped to the settings and its quiet interval", [] {
        Coordinator c;
        constexpr auto route = Control::WorldRoute;
        constexpr unsigned lane = 1;
        c.State(route, lane, 0, false, 10);
        CHECK(c.Claim(route, lane, 2, 20));
        c.State(route, lane, 0, true, 20);
        c.State(route, lane, 2, false, 30);
        c.Exposed(route, lane);
        c.Tick(10030);
        Coordinator::ProvenRecipe recipe;
        CHECK(!c.TakeProof(recipe));
        CHECK(c.Claim(route, lane, 2, 10040));
        c.State(route, lane, 2, true, 10040);
        c.State(route, lane, 3, false, 10050);
        c.Tick(20050);
        CHECK(c.Proven(route, lane) == 3 && c.Restore(route, lane, 1) == 3);
        CHECK(c.Claim(route, lane, 2, 20060));
        c.State(route, lane, 4, true, 20060);
        CHECK(c.Restore(route, lane, 4) == 3);
        c.EndScope(route, lane, 20065);
        CHECK(!c.TakeProof(recipe) && c.Restore(route, lane, 1) == 1);
        CHECK(!c.Current(route, lane, c.Decision(route, lane)));
    }},
    {"observed recipes share the coordinator's quiet interval and cancellation", [] {
        Coordinator c;
        constexpr auto recipe = Control::RecoveryCompositionRecipe;
        constexpr unsigned lane = 0;
        c.ObserveRecipe(recipe, lane, 16, 100);
        c.CancelRecipe(recipe, lane, 16);
        c.Tick(11000);
        Coordinator::ProvenRecipe proof;
        CHECK(!c.TakeProof(proof));
        c.ObserveRecipe(recipe, lane, 2, 12000);
        c.ObserveRecipe(recipe, lane, 2, 19000);
        c.Tick(22000);
        CHECK(c.TakeProof(proof) && proof.control == recipe && proof.value == 2 && proof.decision);
    }},
    {"an expired completion cannot qualify a configuration", [] {
        Coordinator c;
        constexpr auto route = Control::WorldRoute;
        c.State(route, 0, 0, false, 10);
        CHECK(c.Claim(route, 0, 2, 20));
        c.State(route, 0, 0, true, 20);
        c.State(route, 0, 1, false, 20 + Coordinator::kLongestTrialMs);
        CHECK(c.Of(route, 0).overran == 1);
        CHECK(c.Of(route, 0).kept == 0);
        c.Tick(20 + Coordinator::kLongestTrialMs + Coordinator::kHoldMs);
        Coordinator::ProvenRecipe recipe;
        CHECK(!c.TakeProof(recipe));
    }},
    {"outside controls wait and an active change can always be taken back", [] {
        for (const auto control : {Control::WorldRoute, Control::DepthCopy, Control::HudSplit,
                Control::ObjectReplay, Control::GameMotion, Control::FrameGen, Control::StageRecovery,
                Control::StartRetry, Control::Anisotropic}) {
            Coordinator c;
            const unsigned lane = kLaneShared;
            c.State(control, lane, 0, false, 10);
            CHECK(c.Claim(control, lane, 2, 20));
            c.State(control, lane, 1, true, 20);
            CHECK(!c.Claim(Control::JitterAmount, 0, 1, 25));
            c.State(control, lane, 0, false, 30);
            CHECK(c.Claim(Control::JitterAmount, 0, 1, 35));
            CHECK(c.Book().Of(control, lane).rapid == 0);
            CHECK(c.Of(control, lane).taken_back == 1);
            CHECK(c.Book().Overlaps() == 0);
        }
    }},
    {"a result carries its decision through a take-back and retry", [] {
        Coordinator c;
        const auto old = c.Claim(Control::Overlays, 1, 3, 1000);
        c.State(Control::Overlays, 1, 1, true, 1000);
        CHECK(old && c.Accept(Control::Overlays, 1, old, 1100));
        c.State(Control::Overlays, 1, 1, false, 1200);
        const auto next = c.Claim(Control::Overlays, 1, 3, 13000);
        c.State(Control::Overlays, 1, 0, true, 13000);
        CHECK(next && next != old && c.Current(Control::Overlays, 1, next));
        CHECK(!c.Accept(Control::Overlays, 1, old, 13001));
        CHECK(c.Of(Control::Overlays, 1).stale == 1);
    }},
    {"a holder past its deadline leaves the floor and its result is stale", [] {
        Coordinator c;
        const auto old = c.Claim(Control::WorldRoute, 0, 2, 100);
        c.State(Control::WorldRoute, 0, 0, true, 100);
        CHECK(!c.Claim(Control::JitterAmount, 1, 1, 60099));
        CHECK(c.Claim(Control::JitterAmount, 1, 1, 60100));
        CHECK(!c.Accept(Control::WorldRoute, 0, old, 60100));
        CHECK(c.Of(Control::WorldRoute, 0).overran == 1);
    }},
    {"the floor goes to the higher class among waiting controls", [] {
        Coordinator c;
        c.Want(Control::CoverageMove, 0, 1, 100);
        c.Want(Control::Overlays, 1, 3, 100);
        CHECK(!c.Free(Control::CoverageMove, 0, 100));
        CHECK(c.Free(Control::Overlays, 1, 100));
    }},
    {"time eligible to act can outweigh a higher fresh class", [] {
        Coordinator c;
        c.Want(Control::CoverageMove, 0, 1, 1000);
        c.Want(Control::WorldRoute, 1, 2, 62000);
        CHECK(!c.Free(Control::WorldRoute, 1, 62000));
        CHECK(c.Free(Control::CoverageMove, 0, 62000));
    }},
    {"with nothing running, anyone may begin; while one experiments, nobody else may", [] {
        Coordinator c;
        CHECK(c.Free(Control::StillMeshMove, 0, 1000));
        CHECK(c.Free(Control::CoverageMove, 0, 1000)); // asking promises nothing
        c.State(Control::StillMeshMove, 0, 0, false, 1000);
        c.State(Control::StillMeshMove, 0, 1, true, 1100); // the dropout watch begins
        CHECK(!c.Free(Control::CoverageMove, 0, 1200) && c.Why(Control::CoverageMove, 0, 1200) == Answer::Busy);
        CHECK(!c.Free(Control::Overlays, 1, 1200));       // the other API too: one picture, one experiment
        CHECK(c.Free(Control::StillMeshMove, 0, 1200));   // its own experiment may go on
        Control who; unsigned lane;
        CHECK(c.Holder(who, lane) && who == Control::StillMeshMove && lane == 0);
        c.State(Control::CoverageMove, 0, 0, false, 1300, true, true); // coverage had its evidence and was held back
        CHECK(c.Of(Control::CoverageMove, 0).asked == 1 && c.Of(Control::CoverageMove, 0).busy == 1);
        c.State(Control::StillMeshMove, 0, 1, false, 5000); // kept: the value stayed changed
        CHECK(c.Of(Control::StillMeshMove, 0).kept == 1 && !c.Holder(who, lane));
        CHECK(c.Free(Control::CoverageMove, 0, 5000));
        CHECK(c.Book().Overlaps() == 0);
    }},
    {"a control that changed is left alone for the hold time", [] {
        Coordinator c;
        c.State(Control::Overlays, 1, 1, false, 1000);
        c.State(Control::Overlays, 1, 0, true, 2000);
        c.State(Control::Overlays, 1, 0, false, 3000); // kept off
        CHECK(!c.Free(Control::Overlays, 1, 3000 + 1) && c.Why(Control::Overlays, 1, 3001) == Answer::Holding);
        CHECK(!c.Free(Control::Overlays, 1, 2000 + Coordinator::kHoldMs - 1));
        CHECK(c.Free(Control::Overlays, 1, 2000 + Coordinator::kHoldMs));
        CHECK(c.Free(Control::CoverageMove, 1, 3001)); // another control is not held by it
    }},
    {"a take-back rests the control, and the rest doubles each time in a row up to the cap", [] {
        Coordinator c;
        uint64_t now = 1000;
        c.State(Control::CoverageMove, 0, 0, false, now);
        uint64_t expected = Coordinator::kRestMs;
        for (unsigned k = 0; k < 8; ++k) {
            now += Coordinator::kRestMostMs + Coordinator::kHoldMs; // well past any rest and hold
            CHECK(c.Free(Control::CoverageMove, 0, now));
            c.State(Control::CoverageMove, 0, 4, true, now);          // a class is tried
            c.State(Control::CoverageMove, 0, 0, false, now + 500);   // and put back
            CHECK(c.RestUntil(Control::CoverageMove, 0) == now + 500 + expected);
            CHECK(c.Why(Control::CoverageMove, 0, now + Coordinator::kHoldMs + 600) ==
                  (expected > Coordinator::kHoldMs + 100 ? Answer::Resting : Answer::Go));
            expected = expected * 2 < Coordinator::kRestMostMs ? expected * 2 : Coordinator::kRestMostMs;
        }
        CHECK(c.Of(Control::CoverageMove, 0).taken_back == 8);
        now += Coordinator::kRestMostMs + Coordinator::kHoldMs;
        c.State(Control::CoverageMove, 0, 4, true, now);
        c.State(Control::CoverageMove, 0, 4, false, now + 500); // kept: the count of take-backs in a row starts afresh
        CHECK(c.RestUntil(Control::CoverageMove, 0) == 0 && c.Of(Control::CoverageMove, 0).kept == 1);
    }},
    {"an experiment that only looks is not judged by its value", [] {
        Coordinator c;
        c.State(Control::JitterAmount, 1, 3, false, 1000, false);
        c.State(Control::JitterAmount, 1, 3, true, 2000, false);
        c.State(Control::JitterAmount, 1, 3, false, 9000, false);
        CHECK(c.Of(Control::JitterAmount, 1).taken_back == 0 && c.RestUntil(Control::JitterAmount, 1) == 0);
        CHECK(c.Free(Control::JitterAmount, 1, 9001));
    }},
    {"a decider that does not ask yet is recorded and does not hold the floor", [] {
        Coordinator c;
        c.State(Control::WorldRoute, 0, 1, true, 1000); // the world route's look: not under the coordinator yet
        CHECK(c.Of(Control::WorldRoute, 0).unasked == 1);
        CHECK(c.Free(Control::StillMeshMove, 0, 1100)); // a search stuck outside must not silence the judges
        c.State(Control::StillMeshMove, 0, 0, false, 1100);
        c.State(Control::StillMeshMove, 0, 1, true, 1200);
        c.State(Control::DepthCopy, 0, 1, false, 1250);
        c.State(Control::DepthCopy, 0, 2, false, 1300); // an outside control changes inside the judge's experiment
        CHECK(c.Of(Control::StillMeshMove, 0).disturbed == 1);
        CHECK(c.Book().Overlaps() == 1);                // and the ledger still names the overlap
        char text[3072];
        c.Format(text, sizeof text);
        CHECK(std::strstr(text, "permit.world_route.dx11{asked=0 go=0 busy=0 holding=0 resting=0 unasked=1"));
        CHECK(std::strstr(text, "unasked=1 kept=0 taken_back=0 disturbed=0 last=never_asked}")); // not "resting": it never asked
        CHECK(std::strstr(text, "permit.still_mesh_move.dx11{asked=1 go=1"));
    }},
    {"when two asking judges are somehow both running, the floor passes to the one still running", [] {
        Coordinator c;
        c.Free(Control::Overlays, 0, 900);
        c.Free(Control::CoverageMove, 0, 900);
        c.State(Control::Overlays, 0, 0, true, 1000);
        c.State(Control::CoverageMove, 0, 4, true, 1100);
        c.State(Control::Overlays, 0, 0, false, 1200);
        CHECK(!c.Free(Control::StillMeshMove, 0, 1300));
        c.State(Control::CoverageMove, 0, 4, false, 1400);
        CHECK(c.Free(Control::StillMeshMove, 0, 1500));
    }},
    {"the dropout watch told \"not now\" keeps its evidence and begins when allowed", [] {
        DropoutWatch w;
        DropoutPair gone; gone.cells = kCells; gone.gone = 3;
        DropoutPair back; back.cells = kCells; back.back = 3;
        const DropoutWatch::Sample a{0.25f, 0.25f}, b{0.75f, 0.75f};
        w.Allow(false);
        for (unsigned i = 0; i < 8; ++i) w.Observe(i % 2 ? back : gone, a, b, true);
        CHECK(w.Current() == DropoutWatch::Phase::Watch && w.HeldBack() && !w.MoveStillMeshes());
        w.Allow(true);
        w.Observe(gone, a, b, true);
        CHECK(w.Current() == DropoutWatch::Phase::Trial && !w.HeldBack() && w.MoveStillMeshes());
    }},
    {"the overlay watch told \"not now\" leaves the overlays as they are", [] {
        OverlayWatch w;
        DropoutPair gone; gone.cells = kCells; gone.gone = 3;
        DropoutPair back; back.cells = kCells; back.back = 3;
        w.Allow(false);
        for (unsigned i = 0; i < 8; ++i) w.Observe(i % 2 ? back : gone, true, true);
        CHECK(w.Current() == OverlayWatch::Phase::On && w.OverlaysOn() && w.HeldBack());
        w.Allow(true);
        w.Observe(gone, true, true);
        CHECK(w.Current() == OverlayWatch::Phase::TrialOff && !w.HeldBack());
    }},
    {"the coverage trial told \"not now\" moves no class and begins when allowed", [] {
        CoverageTrial t;
        CoverageWindow w;
        w.judged = true;
        w.share = CoverageTrial::kThreshold * 3;
        w.confirmed_wobble = true;
        w.left[unsigned(LeftClass::OwnViewport)] = 40;
        t.Allow(false);
        uint64_t now = 1000;
        for (unsigned i = 0; i < 6; ++i, now += 1000) CHECK(!t.Observe(w, now));
        CHECK(t.Current() == CoverageTrial::Phase::Watch && t.HeldBack() && t.MoveMask() == 0);
        t.Allow(true);
        CHECK(t.Observe(w, now));
        CHECK(t.Current() == CoverageTrial::Phase::Settle && !t.HeldBack());
    }},
    {"a coordinated overlay repair keeps a complete window after settling", [] {
        OverlayWatch watch;
        const TrialPermission permit{[](Control, unsigned) { return true; }, Control::Overlays, 0};
        for (unsigned i = 0; i < 6 && watch.Current() == OverlayWatch::Phase::On; ++i)
            watch.Observe({i % 2 ? 2u : 0u, i % 2 ? 0u : 2u, kCells}, true, true, permit);
        CHECK(watch.Current() == OverlayWatch::Phase::TrialOff);
        for (unsigned i = 0; i < OverlayWatch::kTrialLeast + OverlayWatch::kSettle - 1; ++i)
            watch.Observe({0, 0, kCells}, true, false, permit);
        CHECK(watch.Current() == OverlayWatch::Phase::TrialOff);
        CHECK(watch.Observe({0, 0, kCells}, true, false, permit) && watch.Current() == OverlayWatch::Phase::Off);
    }},
    {"rare dropouts need more clean pairs, and a comparison that ran out of time is asked again", [] {
        const DropoutPair gone{2, 0, kCells}, back{0, 2, kCells}, clean{0, 0, kCells};
        const auto Start = [&](OverlayWatch& w) { // one event in ten pairs
            for (unsigned i = 0; i < 90 && w.Current() == OverlayWatch::Phase::On; ++i)
                w.Observe(i % 10 ? clean : i % 20 ? back : gone, true, true);
            return w.Current() == OverlayWatch::Phase::TrialOff;
        };
        OverlayWatch w;
        CHECK(Start(w));
        unsigned n = 0;
        while (w.Current() == OverlayWatch::Phase::TrialOff && n < 100) { w.Observe(clean, true, false); ++n; }
        CHECK(w.Current() == OverlayWatch::Phase::Off && n > OverlayWatch::kTrialLeast + OverlayWatch::kSettle &&
              n <= OverlayWatch::kCleanMost + OverlayWatch::kSettle);
        OverlayWatch late;
        CHECK(Start(late));
        late.CancelTrial();
        CHECK(late.OverlaysOn() && !late.SameAnswers());
        late.Observe(clean, true, true);
        CHECK(late.Current() == OverlayWatch::Phase::On); // not on the evidence of before
        CHECK(Start(late));
    }},
    {"with the coordinator between them, the dropout watch and the coverage trial never run together", [] {
        Coordinator c;
        DropoutWatch d;
        CoverageTrial t;
        DropoutPair gone; gone.cells = kCells; gone.gone = 3;
        DropoutPair back; back.cells = kCells; back.back = 3;
        const DropoutWatch::Sample a{0.25f, 0.25f}, b{0.75f, 0.75f};
        CoverageWindow w;
        w.judged = true;
        w.share = CoverageTrial::kThreshold * 3;
        w.left[unsigned(LeftClass::OwnViewport)] = 40;
        uint64_t now = 1000;
        for (unsigned i = 0; i < 40; ++i, now += 500) {
            d.Allow(c.Free(Control::StillMeshMove, 0, now));
            d.Observe(i % 2 ? back : gone, a, b, true);
            c.State(Control::StillMeshMove, 0, d.MoveStillMeshes() ? 1 : 0, d.Current() == DropoutWatch::Phase::Trial, now, true, d.HeldBack());
            t.Allow(c.Free(Control::CoverageMove, 0, now));
            t.Observe(w, now);
            c.State(Control::CoverageMove, 0, t.MoveMask(), t.Current() != CoverageTrial::Phase::Watch, now, true, t.HeldBack());
        }
        CHECK(c.Book().Overlaps() == 0 && c.Book().MostAtOnce() == 1);
        CHECK(c.Of(Control::CoverageMove, 0).go > 0 && c.Of(Control::StillMeshMove, 0).go > 0);
        CHECK(c.Of(Control::StillMeshMove, 0).busy > 0); // it wanted to and waited
        CHECK(c.Of(Control::StillMeshMove, 0).unasked == 0 && c.Of(Control::CoverageMove, 0).unasked == 0);
    }},
    {"the camera's judge is told when our own experiment changes the picture, and when it ended", [] {
        // VARIANT camera/own-trials-not-evidence: core/referee_camera_trust.hpp sets those pairs aside.
        Coordinator c;
        uint64_t since = 0, ended = 0;
        c.State(Control::CoverageMove, 0, 0, false, 100);
        CHECK(!c.PictureTrial(since, ended) && ended == 0);
        c.State(Control::CoverageMove, 0, 7, true, 200); // a raster trial begins (asked or not)
        CHECK(c.PictureTrial(since, ended) && since == 200);
        c.State(Control::CoverageMove, 0, 0, false, 2400); // taken back
        CHECK(!c.PictureTrial(since, ended) && ended == 2400);
        // Generated frames are shown after the pictures the motion stage measures: not a picture experiment.
        c.State(Control::FrameGen, 2, 1, true, 3000);
        CHECK(!c.PictureTrial(since, ended) && ended == 2400);
        c.State(Control::FrameGen, 2, 0, false, 3100);
        CHECK(ended == 2400);
    }},
}); }
