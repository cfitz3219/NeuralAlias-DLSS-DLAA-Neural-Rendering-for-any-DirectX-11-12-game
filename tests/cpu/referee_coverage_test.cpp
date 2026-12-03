// The Referee's coverage trial (core/referee_coverage.hpp, VARIANT referee/coverage-trial): classes of scene draws
// left off the jitter are tried on the sample one at a time when the unjittered-edge share stays high; a class is
// kept only when the share drops with no new black, put back otherwise, and full-screen passes are tried last.
// Shares from Cort's 0f63301 Hearts of Iron IV run: quiet stretches 0.01-0.3 %, noisy ones 1-2.8 %.
#include "test_support.hpp"
#include "core/referee_coverage.hpp"
using namespace na::referee;
namespace {
CoverageWindow W(float share, std::initializer_list<std::pair<LeftClass, uint64_t>> left, float black_events = 0, float black_cells = 0)
{
    CoverageWindow w;
    w.judged = true;
    w.share = share;
    w.black_events = black_events;
    w.black_cells = black_cells;
    for (const auto& [c, n] : left) w.left[unsigned(c)] = n;
    return w;
}
} // namespace

int main()
{
    return test::run({
        {"quiet stretches start nothing", [] {
            CoverageTrial t;
            for (int i = 0; i < 20; ++i) CHECK(!t.Observe(W(.003f, {{LeftClass::OwnViewport, 400}}), 1000 * i));
            CHECK(t.MoveMask() == 0 && t.Current() == CoverageTrial::Phase::Watch);
        }},
        {"a high share tries the first class with draws, and keeps it when the share drops with no black", [] {
            CoverageTrial t;
            const auto high = W(.025f, {{LeftClass::OwnViewport, 400}, {LeftClass::FullScreen, 100}});
            CHECK(!t.Observe(high, 0));
            CHECK(t.Observe(high, 5000));
            CHECK(t.TrialClass() == int(LeftClass::OwnViewport) && (t.MoveMask() & (1u << unsigned(LeftClass::OwnViewport))));
            CHECK(t.Observe(W(.004f, {{LeftClass::FullScreen, 100}}), 10000)); // settling window
            CHECK(!t.Observe(W(.002f, {{LeftClass::FullScreen, 100}}), 15000));
            CHECK(t.Observe(W(.002f, {{LeftClass::FullScreen, 100}}), 20000));
            CHECK(t.VerdictOf(unsigned(LeftClass::OwnViewport)) == CoverageTrial::Verdict::Move);
            CHECK(t.LastKept() && t.LastClass() == int(LeftClass::OwnViewport) && t.Decisions() == 1);
            CHECK(t.MoveMask() == (1u << unsigned(LeftClass::OwnViewport)));
            std::printf("    %s\n", t.Why());
        }},
        {"a class that brings black is put back at once, and the next class is tried", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::StationarySource, 50}, {LeftClass::OwnViewport, 400}});
            t.Observe(high, 0);
            t.Observe(high, 5000);
            CHECK(t.TrialClass() == int(LeftClass::OwnViewport)); // own viewport comes before stationary-source readers
            t.Observe(high, 10000);                             // settle
            CHECK(t.Observe(W(.019f, {}, 0, 6.f), 15000));      // lasting black appears: back at once
            CHECK(t.VerdictOf(unsigned(LeftClass::OwnViewport)) == CoverageTrial::Verdict::Still && !t.LastKept());
            CHECK(t.MoveMask() == 0);
            std::printf("    %s\n", t.Why());
            t.Observe(high, 20000);
            t.Observe(high, 25000);
            CHECK(t.TrialClass() == int(LeftClass::StationarySource));
        }},
        {"Astra's true black case: a stationary-source reader that goes black when moved stays on the game's grid", [] {
            CoverageTrial t;
            const auto high = W(.015f, {{LeftClass::StationarySource, 60}});
            t.Observe(high, 0);
            t.Observe(high, 5000);
            CHECK(t.TrialClass() == int(LeftClass::StationarySource));
            CHECK(t.Observe(W(.015f, {}, 1.f, 0), 10000)); // onsets and returns of black while settling
            CHECK(t.VerdictOf(unsigned(LeftClass::StationarySource)) == CoverageTrial::Verdict::Still);
            CHECK(t.MoveMask() == 0);
        }},
        {"a class that changes nothing is put back; full-screen passes only after every other class", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::RuleOff, 30}, {LeftClass::FullScreen, 100}});
            t.Observe(high, 0);
            t.Observe(high, 5000);
            CHECK(t.TrialClass() == int(LeftClass::RuleOff));
            t.Observe(high, 10000);
            t.Observe(high, 15000);
            CHECK(t.Observe(high, 20000));
            CHECK(t.VerdictOf(unsigned(LeftClass::RuleOff)) == CoverageTrial::Verdict::Still);
            t.Observe(high, 25000);
            t.Observe(high, 30000);
            CHECK(t.TrialClass() == int(LeftClass::FullScreen));
        }},
        {"a put-back class is tried again after five minutes", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::OtherTarget, 30}});
            t.Observe(high, 0); t.Observe(high, 5000); t.Observe(high, 10000); t.Observe(high, 15000); t.Observe(high, 20000);
            CHECK(t.VerdictOf(unsigned(LeftClass::OtherTarget)) == CoverageTrial::Verdict::Still);
            t.Observe(high, 25000); t.Observe(high, 30000);
            CHECK(t.TrialClass() < 0);
            t.Observe(high, 20000 + CoverageTrial::kRetryMs + 1);
            t.Observe(high, 25000 + CoverageTrial::kRetryMs + 1);
            CHECK(t.TrialClass() == int(LeftClass::OtherTarget));
        }},
        {"the jitter trial's request starts a trial after one high window", [] {
            CoverageTrial t;
            t.Kick();
            CHECK(t.Observe(W(.01f, {{LeftClass::Deferred, 5}}), 0));
            CHECK(t.TrialClass() == int(LeftClass::Deferred));
        }},
        {"classes that did only harm in earlier launches go after the others", [] {
            CoverageTrial t;
            t.SetAvoided(1u << unsigned(LeftClass::OtherTarget));
            const auto high = W(.02f, {{LeftClass::OtherTarget, 30}, {LeftClass::Other, 30}});
            t.Observe(high, 0);
            t.Observe(high, 5000);
            CHECK(t.TrialClass() == int(LeftClass::Other));
        }},
        {"a new scene starts with the classes the scene before it had proved, on probation", [] {
            // The scene before: OwnViewport proved.
            CoverageTrial before;
            const auto high = W(.025f, {{LeftClass::OwnViewport, 400}});
            before.Observe(high, 0); before.Observe(high, 5000);
            before.Observe(W(.004f, {}), 10000); before.Observe(W(.004f, {}), 15000); before.Observe(W(.004f, {}), 20000);
            CHECK(before.KeptMask() == 1u << unsigned(LeftClass::OwnViewport));
            // The next scene (another level, DLAA off and on): moved from its first frame, no second trial.
            CoverageTrial next;
            next.Carry(before.KeptMask());
            CHECK(next.MoveMask() == before.KeptMask() && next.Carried() == before.KeptMask() && next.TrialClass() < 0);
            CHECK(!next.Observe(W(.003f, {}), 0));
            CHECK(!next.Observe(W(.003f, {}), 5000));
            CHECK(next.Carried() == 0 && next.KeptMask() == before.KeptMask()); // probation over, kept
            // Black long after probation is the dropout watch's matter, not a reason to drop the class here.
            CHECK(!next.Observe(W(.003f, {}, 2.f, 9.f), 10000));
            CHECK(next.KeptMask() == before.KeptMask());
        }},
        {"carried classes that bring black in the new scene are put back and proved afresh", [] {
            CoverageTrial t;
            const uint32_t mask = (1u << unsigned(LeftClass::OwnViewport)) | (1u << unsigned(LeftClass::Deferred));
            t.Carry(mask);
            CHECK(t.MoveMask() == mask);
            // A window that could not be judged does not use up probation.
            auto unjudged = W(.003f, {}); unjudged.judged = false;
            for (int i = 0; i < 5; ++i) CHECK(!t.Observe(unjudged, 1000 * i));
            CHECK(t.Carried() == mask);
            CHECK(t.Observe(W(.02f, {{LeftClass::OwnViewport, 400}}, 1.f, 0.f), 6000));
            CHECK(t.MoveMask() == 0 && t.Carried() == 0);
            CHECK(t.VerdictOf(unsigned(LeftClass::OwnViewport)) == CoverageTrial::Verdict::Unknown);
            // Not "put back for five minutes": the ordinary trial may take the class up at once.
            const auto high = W(.02f, {{LeftClass::OwnViewport, 400}});
            t.Observe(high, 7000); t.Observe(high, 12000);
            CHECK(t.TrialClass() == int(LeftClass::OwnViewport));
        }},
        {"nothing proved, nothing carried", [] {
            CoverageTrial t;
            t.Carry(0);
            CHECK(t.MoveMask() == 0 && t.Carried() == 0 && !t.Observe(W(.003f, {}, 2.f, 9.f), 0));
        }},
    });
}
