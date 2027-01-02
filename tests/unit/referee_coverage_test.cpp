// The Referee's coverage trial (core/referee_coverage.hpp, VARIANT referee/coverage-trial): classes of scene draws
// left off the jitter are tried on the sample one at a time after a sustained high edge share (or one high window with a
// confirmed wobble); a class is kept when the share drops with no new black, put back otherwise, and full-screen
// passes are tried last. Harmed, nothing gained and not measured are three different answers.
// Shares from the tester's 0f63301 Hearts of Iron IV run: quiet stretches 0.01-0.3 %, noisy ones 1-2.8 %.
#include "test_support.hpp"
#include <string>
#include "core/referee_coverage.hpp"
#include "core/referee_coverage_motion.hpp"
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
        {"a repair that took away its own part is not taken off again for the rest", [] {
            // 5 % off the jitter, the class takes away most of it, 1.2 % are left that no class explains: above the threshold.
            CoverageTrial t;
            uint64_t now = 0;
            const auto see = [&](float share) { now += 5000; return t.Observe(W(share, {}), now); };
            CHECK(!t.Observe(W(.05f, {{LeftClass::Deferred, 10}}), now += 5000));
            CHECK(t.Observe(W(.05f, {{LeftClass::Deferred, 10}}), now += 5000));
            for (int i = 0; i < 3; ++i) see(.012f);
            CHECK(t.KeptMask() == 1u << unsigned(LeftClass::Deferred));
            for (int i = 0; i < 200; ++i) { // a quarter of an hour of it
                see(.012f);
                CHECK(t.TrialClass() < 0 && t.MoveMask() == t.KeptMask());
            }
            see(.04f); // the fault is back in its old size: now it is asked again
            CHECK(see(.04f) && t.TrialClass() == int(LeftClass::Deferred));
        }},
        {"one high window is not enough, two in a row are; a confirmed wobble makes one enough", [] {
            CoverageTrial t;
            const auto high = W(.0215f, {{LeftClass::Deferred, 10}});
            CHECK(!t.Observe(high, 0) && t.MoveMask() == 0);
            CHECK(t.Observe(high, 5300) && t.TrialClass() == int(LeftClass::Deferred));
            CoverageTrial seen;
            auto wobble = high;
            wobble.confirmed_wobble = true;
            CHECK(seen.Observe(wobble, 0) && seen.TrialClass() == int(LeftClass::Deferred));
            CHECK(std::fabs(seen.Baseline() - .0215f) < 1e-6f);
        }},
        {"a window that could not be judged, or failed another check, wipes nothing that was measured before it", [] {
            for (const bool failed : {false, true}) {
                CoverageTrial t;
                const auto high = W(.03f, {{LeftClass::Deferred, 10}});
                auto blind = high;
                blind.judged = failed;
                blind.failed_check = failed;
                CHECK(!t.Observe(high, 0) && !t.Observe(blind, 5000));
                CHECK(t.Observe(high, 10000) && t.TrialClass() == int(LeftClass::Deferred));
            }
        }},
        {"a long interruption, quiet window or stale observation discards the evidence", [] {
            for (int gap = 0; gap < 3; ++gap) {
                CoverageTrial t;
                auto high = W(.08f, {{LeftClass::FullScreen, 10}});
                CHECK(!t.Observe(high, 0));
                auto stop = high;
                if (gap == 0) stop.judged = false;
                if (gap == 1) stop.share = .001f;
                if (gap != 2) CHECK(!t.Observe(stop, 5000));
                CHECK(!t.Observe(high, 16000));
                CHECK(t.Observe(high, 21000));
            }
        }},
        {"failed direction, motion or presentation in two windows vetoes a trial even when jitter cannot be judged", [] {
            CoverageTrial t;
            auto high = W(.025f, {{LeftClass::Deferred, 40}});
            auto bad = high;
            bad.failed_check = true;
            CHECK(!t.Observe(high, 0) && t.Observe(high, 5000));
            bad.judged = false;
            CHECK(!t.Observe(bad, 10000) && t.MoveMask()); // two of 16 healthy windows fail one: once says nothing
            t.Observe(high, 15000);
            CHECK(t.Observe(bad, 20000) && !t.MoveMask() && !t.LastKept() && !t.LastHarm());
        }},
        {"motion damage restores only the proven classes even while settling", [] {
            CoverageTrial t;
            const auto high = W(.08f, {{LeftClass::FullScreen, 10}});
            const unsigned proven = 1u << unsigned(LeftClass::OwnViewport);
            t.Carry(proven);
            t.Observe(high, 0);
            t.Observe(high, 5000);
            CHECK(t.Observe(high, 10000));
            CHECK(t.RejectMotion(10010) && t.MoveMask() == proven && t.TrialClass() < 0);
            CHECK(t.StillUntil(unsigned(LeftClass::FullScreen)) > 10010 && !t.LastKept() && t.LastHarm());
            CHECK(!t.RejectMotion(10020) && t.Decisions() == 1);
        }},
        {"only a repeated correction following opposing jitter steps rejects the current trial", [] {
            CoverageSignal signal, other;
            CoverageFit fit;
            fit.trial = signal.Start();
            fit.camera[0] = fit.camera[5] = fit.camera[10] = fit.camera[15] = 1;
            fit.camera[12] = .4f; // real fast pan
            fit.dx = .75f; fit.dy = -.5f;
            float correction[16]{};
            CHECK(!fit.FollowsSample(correction, 1920, 1080));
            correction[12] = -fit.dx / 960.f;
            correction[13] = fit.dy / 540.f;
            CHECK(fit.FollowsSample(correction, 1920, 1080));
            CoverageFitHistory h;
            CHECK(!h.Observe(fit, 1, 2) && !h.Observe(fit, 1, 3));
            fit.dx *= -1; fit.dy *= -1;
            CHECK(!fit.FollowsSample(correction, 1920, 1080));
            CHECK(!h.Observe(fit, 1, 2) && !h.Observe(fit, 1, 12));
            fit.dx *= -1; fit.dy *= -1;
            CHECK(!h.Observe(fit, 2, 13));
            fit.dx *= -1; fit.dy *= -1;
            CHECK(h.Observe(fit, 2, 14));
            signal.Reject(fit.trial);
            CHECK(signal.Failed() && !other.Failed());
            signal.Stop();
            CHECK(!signal.Failed() && !signal.Current());
            auto next = signal.Start();
            signal.Reject(fit.trial);
            CHECK(!signal.Failed() && signal.Current() == next);
            fit.trial = next;
            fit.dx *= -1; fit.dy *= -1;
            CHECK(!h.Observe(fit, 2, 15));
        }},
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
        {"the true black case: a stationary-source reader that goes black when moved stays on the game's grid", [] {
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
            CHECK(t.VerdictOf(unsigned(LeftClass::RuleOff)) == CoverageTrial::Verdict::Still && !t.LastHarm());
            t.Observe(high, 25000);
            t.Observe(high, 30000);
            CHECK(t.TrialClass() == int(LeftClass::FullScreen));
        }},
        {"a depth-reading screen pass: real depth first, then on the sample, then full-screen passes; each kept or put back", [] {
            // the tester's WWII run of 8d6892a: no ordinary class left, the far colour painted by a pass that reads the scene depth
            // onto a side picture (core/screen_depth_reader.hpp).
            CoverageTrial t;
            const auto high = W(.10f, {{LeftClass::OtherTarget, 30}, {LeftClass::FullScreen, 2},
                                       {LeftClass::DepthReaderRealDepth, 1}, {LeftClass::DepthReaderOnSample, 1}});
            t.Observe(high, 0); t.Observe(high, 5000);
            CHECK(t.TrialClass() == int(LeftClass::OtherTarget));
            t.Observe(high, 10000); t.Observe(high, 15000); t.Observe(high, 20000);   // changes nothing: put back
            t.Observe(high, 25000); t.Observe(high, 30000);
            CHECK(t.TrialClass() == int(LeftClass::DepthReaderRealDepth));
            CHECK(std::string(LeftClassName(unsigned(LeftClass::DepthReaderRealDepth))) == "depth_reader_real_depth");
            t.Observe(high, 35000); t.Observe(high, 40000); t.Observe(high, 45000);   // changes nothing: put back
            CHECK(t.VerdictOf(unsigned(LeftClass::DepthReaderRealDepth)) == CoverageTrial::Verdict::Still);
            t.Observe(high, 50000); t.Observe(high, 55000);
            CHECK(t.TrialClass() == int(LeftClass::DepthReaderOnSample));
            t.Observe(W(.03f, {}), 60000);                                             // settle
            t.Observe(W(.02f, {}), 65000);
            CHECK(t.Observe(W(.02f, {}), 70000));                                       // share 10 % -> 2 %: kept
            CHECK(t.VerdictOf(unsigned(LeftClass::DepthReaderOnSample)) == CoverageTrial::Verdict::Move && t.LastKept());
            CHECK(t.MoveMask() == (1u << unsigned(LeftClass::DepthReaderOnSample)));
            std::printf("    %s\n", t.Why());
        }},
        {"a class that gained nothing is tried again after a minute", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::OtherTarget, 30}});
            t.Observe(high, 0); t.Observe(high, 5000); t.Observe(high, 10000); t.Observe(high, 15000); t.Observe(high, 20000);
            CHECK(t.VerdictOf(unsigned(LeftClass::OtherTarget)) == CoverageTrial::Verdict::Still);
            t.Observe(high, 25000); t.Observe(high, 30000);
            CHECK(t.TrialClass() < 0);
            t.Observe(high, 20000 + 60000 + 1);
            t.Observe(high, 25000 + 60000 + 1);
            CHECK(t.TrialClass() == int(LeftClass::OtherTarget));
        }},
        {"a class that is only a part of the fault is kept: a quarter less is a repair, a fifth is not", [] {
            for (const float left : {.0145f, .0162f}) {
                CoverageTrial t;
                const auto high = W(.02f, {{LeftClass::Deferred, 5}});
                t.Observe(high, 0); t.Observe(high, 5000); t.Observe(high, 10000);
                t.Observe(W(left, {}), 15000);
                CHECK(t.Observe(W(left, {}), 20000) && t.LastKept() == (left < .015f));
            }
        }},
        {"one measured window that is much worse ends the trial: the second could not mend it", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::Deferred, 5}});
            t.Observe(high, 0); t.Observe(high, 5000); t.Observe(high, 10000);
            CHECK(t.Observe(W(.031f, {}), 15000) && !t.MoveMask() && !t.LastHarm());
        }},
        {"a class is not kept while nothing looked for black", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::Deferred, 5}});
            t.Observe(high, 0); t.Observe(high, 5000); t.Observe(high, 10000);
            auto blind = W(.002f, {});
            blind.black_measured = false;
            for (int i = 0; i < 4; ++i) CHECK(!t.Observe(blind, 15000 + 5000 * i));
            CHECK(t.TrialClass() == int(LeftClass::Deferred) && !t.KeptMask());
            CHECK(!t.Observe(W(.002f, {}), 35000));
            CHECK(t.Observe(W(.002f, {}), 40000) && t.LastKept());
        }},
        {"a comparison that could not be measured is asked again after 30 s, 1, 2, then 5 minutes, and nothing is held against the draws", [] {
            CoverageTrial t;
            const auto high = W(.02f, {{LeftClass::Deferred, 5}});
            uint64_t at = 0;
            for (const uint64_t wait : {30000ull, 60000ull, 120000ull, 300000ull, 300000ull}) {
                t.Observe(high, at);
                CHECK(t.Observe(high, at + 5000) && t.TrialClass() == int(LeftClass::Deferred));
                CHECK(t.CancelTrial(at + 60000) && !t.LastKept() && !t.LastHarm() && !t.PutBacks(unsigned(LeftClass::Deferred)));
                CHECK(t.StillUntil(unsigned(LeftClass::Deferred)) == at + 60000 + wait);
                at += 60000 + wait + 1;
            }
        }},
        {"black is found on the pairs themselves: a surface that stays black takes the class back after two", [] {
            const auto Start = [](CoverageTrial& t, float events, float cells) {
                const auto high = W(.02f, {{LeftClass::StationarySource, 5}}, events, cells);
                t.Observe(high, 0); t.Observe(high, 5000);
                CHECK(t.TrialClass() == int(LeftClass::StationarySource));
            };
            CoverageTrial stays;
            Start(stays, 0, 2.f);
            CHECK(!stays.NotePair(false, 12.f, false, false, 5800));
            CHECK(stays.NotePair(false, 12.f, false, false, 6600));
            CHECK(!stays.MoveMask() && stays.LastHarm() && stays.PutBacks(unsigned(LeftClass::StationarySource)) == 2);
            CoverageTrial comes_and_goes;
            Start(comes_and_goes, 0, 0);
            CHECK(!comes_and_goes.NotePair(true, 0, false, false, 5800) && !comes_and_goes.NotePair(true, 0, false, false, 6600));
            CHECK(comes_and_goes.NotePair(true, 0, false, false, 7400) && comes_and_goes.LastHarm());
            // A busy picture has such pairs anyway: about as many as before take nothing back.
            CoverageTrial busy;
            Start(busy, .5f, 20.f);
            for (int i = 0; i < 24; ++i) CHECK(!busy.NotePair(i % 3 != 0, 18.f + float(i % 5) * 3.f, false, false, 5800 + 750 * i));
            // In a dark picture only flashes count, and one alone is no proof on so few pairs.
            CoverageTrial dark;
            Start(dark, .9f, 3000.f);
            CHECK(!dark.NotePair(true, 4000.f, false, true, 5800) && !dark.NotePair(true, 4000.f, true, true, 6600));
            CHECK(dark.NotePair(true, 4000.f, true, true, 7400) && dark.LastHarm());
            CHECK(!dark.NotePair(true, 4000.f, true, true, 8200)); // nothing on trial any more
        }},
        {"a kept class is checked only when the share is high again and no other class waits: off, then on", [] {
            const unsigned bit = 1u << unsigned(LeftClass::Deferred);
            const auto Kept = [&](CoverageTrial& t) {
                const auto high = W(.02f, {{LeftClass::Deferred, 5}});
                t.Observe(high, 0); t.Observe(high, 5000); t.Observe(W(.004f, {}), 10000);
                t.Observe(W(.004f, {}), 15000); t.Observe(W(.004f, {}), 20000);
                CHECK(t.KeptMask() == bit && !t.LastWasCheck());
                // Quiet minutes later: it is left alone.
                for (int i = 0; i < 30; ++i) CHECK(!t.Observe(W(.003f, {}), 25000 + 5000 * i));
            };
            const auto Off = [&](CoverageTrial& t, float share) {
                t.Observe(W(.02f, {}), 200000);
                CHECK(t.Observe(W(.02f, {}), 205000));
                CHECK(t.TrialClass() == int(LeftClass::Deferred) && !t.MoveMask() && t.KeptMask() == bit); // off for the look
                t.Observe(W(share, {}), 210000);
                CHECK(!t.NotePair(true, 40.f, true, false, 211000)); // black with the class off is not its doing
                CHECK(!t.Observe(W(share, {}), 215000));
                return t.Observe(W(share, {}), 220000);
            };
            CoverageTrial helps;
            Kept(helps);
            CHECK(Off(helps, .05f) && helps.MoveMask() == bit);                      // on again
            helps.Observe(W(.02f, {}), 225000); CHECK(!helps.Observe(W(.02f, {}), 230000));
            CHECK(helps.Observe(W(.02f, {}), 235000));
            CHECK(helps.MoveMask() == bit && helps.LastKept() && helps.LastWasCheck() && helps.TrialClass() < 0);
            helps.Observe(W(.02f, {}), 240000);                                      // still high: not asked again at once
            helps.Observe(W(.02f, {}), 245000);
            CHECK(helps.TrialClass() < 0 && helps.Unexplained() == 1);
            CoverageTrial useless;
            Kept(useless);
            CHECK(Off(useless, .02f) && useless.MoveMask() == bit);
            useless.Observe(W(.02f, {}), 225000); useless.Observe(W(.02f, {}), 230000);
            CHECK(useless.Observe(W(.02f, {}), 235000));
            CHECK(!useless.MoveMask() && !useless.LastKept() && !useless.LastHarm());
            CoverageTrial calm;                                                      // it went quiet: nothing to compare
            Kept(calm);
            CHECK(Off(calm, .002f) && calm.MoveMask() == bit && calm.LastKept() && calm.TrialClass() < 0);
            CoverageTrial late;                                                      // it ran out of time: the class stays
            Kept(late);
            late.Observe(W(.02f, {}), 200000); late.Observe(W(.02f, {}), 205000);
            CHECK(!late.MoveMask() && late.CancelTrial(265000) && late.MoveMask() == bit && late.LastKept());
            CoverageTrial other;                                                     // another class waits: it goes first
            Kept(other);
            const auto more = W(.02f, {{LeftClass::RuleOff, 9}});
            other.Observe(more, 200000); CHECK(other.Observe(more, 205000));
            CHECK(other.TrialClass() == int(LeftClass::RuleOff) && other.MoveMask() == (bit | (1u << unsigned(LeftClass::RuleOff))));
        }},
        {"the class that has failed least goes first", [] {
            CoverageTrial t;
            CoverageCarry from;
            from.put_backs[unsigned(LeftClass::OtherTarget)] = 2;
            from.put_backs[unsigned(LeftClass::OwnViewport)] = 1;
            t.Carry(from, 0);
            const auto high = W(.02f, {{LeftClass::OtherTarget, 5}, {LeftClass::OwnViewport, 5}, {LeftClass::Deferred, 5}});
            t.Observe(high, 0); t.Observe(high, 5000);
            CHECK(t.TrialClass() == int(LeftClass::Deferred));
        }},
        {"a previously verified class orders the trial and cannot survive current damage", [] {
            CoverageTrial t;
            const unsigned remembered = unsigned(LeftClass::StationarySource);
            const auto high = W(.02f, {{LeftClass::OwnViewport, 400}, {LeftClass::StationarySource, 50}});
            t.SetHints(1u << remembered, 0);
            CHECK(t.MoveMask() == 0);
            t.Observe(high, 0);
            CHECK(t.Observe(high, 5000));
            CHECK(t.TrialClass() == int(remembered) && t.KeptMask() == 0);
            CHECK(t.Observe(W(.02f, {}, 1.f, 5.f), 10000));
            CHECK(t.MoveMask() == 0 && !t.LastKept());
            t.Observe(high, 15000);
            CHECK(t.Observe(high, 20000));
            CHECK(t.TrialClass() == int(LeftClass::OwnViewport));
        }},
        {"classes that did only harm in earlier launches go after the others", [] {
            CoverageTrial t;
            t.SetHints(0, 1u << unsigned(LeftClass::OtherTarget));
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
        {"a new draw class cannot start on the first probation window", [] {
            CoverageTrial t;
            t.Carry(1u << unsigned(LeftClass::OwnViewport));
            const auto high = W(.02f, {{LeftClass::OtherTarget, 30}});
            CHECK(!t.Observe(high, 0) && t.TrialClass() < 0 && t.Carried());
            CHECK(!t.Observe(high, 5000) && !t.Carried());
            CHECK(t.Observe(high, 10000) && t.TrialClass() == int(LeftClass::OtherTarget));
        }},
        {"a class that gains nothing waits 1, 2, 4, then 10 minutes; one that brings black 10, then 40", [] {
            const uint64_t minute = 60000;
            // Runs one trial of OtherTarget from `at`; returns the time of its decision.
            const auto Fail = [&](CoverageTrial& t, uint64_t at, bool black) {
                const auto high = W(.02f, {{LeftClass::OtherTarget, 30}});
                t.Observe(high, at); t.Observe(high, at + 5000);
                CHECK(t.TrialClass() == int(LeftClass::OtherTarget));
                if (black) { CHECK(t.Observe(W(.02f, {}, 1.f, 0), at + 10000)); return at + 10000; }
                t.Observe(high, at + 10000); t.Observe(high, at + 15000);
                CHECK(t.Observe(high, at + 20000));
                return at + 20000;
            };
            CoverageTrial t;
            uint64_t at = 0;
            for (const uint64_t wait : {minute, 2 * minute, 4 * minute, 10 * minute, 10 * minute}) {
                const uint64_t decided = Fail(t, at, false);
                CHECK(t.StillUntil(unsigned(LeftClass::OtherTarget)) == decided + wait);
                at = decided + wait + 1;
            }
            // Black is seen by the player: the first such put-back already waits ten minutes, the second forty.
            CoverageTrial b;
            uint64_t decided = Fail(b, 0, true);
            CHECK(b.StillUntil(unsigned(LeftClass::OtherTarget)) == decided + 10 * minute);
            decided = Fail(b, decided + 10 * minute + 1, true);
            CHECK(b.StillUntil(unsigned(LeftClass::OtherTarget)) == decided + 40 * minute);
            // A class that is kept starts from nothing again.
            CoverageTrial k;
            decided = Fail(k, 0, false);
            const auto high = W(.02f, {{LeftClass::OtherTarget, 30}});
            at = decided + minute + 1;
            k.Observe(high, at); k.Observe(high, at + 5000);
            k.Observe(W(.004f, {}), at + 10000); k.Observe(W(.004f, {}), at + 15000); k.Observe(W(.004f, {}), at + 20000);
            CHECK(k.KeptMask() == 1u << unsigned(LeftClass::OtherTarget) && k.PutBacks(unsigned(LeftClass::OtherTarget)) == 0);
        }},
        {"dark picture (night, space): black that comes and goes with things moving does not take a class back", [] {
            // The stand-in: most pairs have cells turning black and back (things moving in front of a black
            // background), and thousands of cells are black on both frames, a number that moves with the view.
            const auto Dark = [](float share, std::initializer_list<std::pair<LeftClass, uint64_t>> left, float cells, float flashes) {
                auto w = W(share, left, .9f, cells);
                w.dark = true;
                w.black_flashes = flashes;
                return w;
            };
            // Without the trait the same numbers take the class back "for black": such a game could keep nothing.
            {
                CoverageTrial t;
                t.Observe(W(.02f, {{LeftClass::Deferred, 50}}, .9f, 3000.f), 0);
                t.Observe(W(.02f, {{LeftClass::Deferred, 50}}, .9f, 3100.f), 5000);
                CHECK(t.TrialClass() == int(LeftClass::Deferred));
                CHECK(t.Observe(W(.004f, {}, .9f, 3600.f), 10000));
                CHECK(t.VerdictOf(unsigned(LeftClass::Deferred)) == CoverageTrial::Verdict::Still);
            }
            // With it: the share decides, and the class is kept.
            {
                CoverageTrial t;
                t.Observe(Dark(.02f, {{LeftClass::Deferred, 50}}, 3000.f, .01f), 0);
                t.Observe(Dark(.02f, {{LeftClass::Deferred, 50}}, 3100.f, .01f), 5000);
                CHECK(t.TrialClass() == int(LeftClass::Deferred));
                t.Observe(Dark(.004f, {}, 3600.f, .01f), 10000);
                t.Observe(Dark(.004f, {}, 2500.f, .02f), 15000);
                CHECK(t.Observe(Dark(.004f, {}, 4100.f, .0f), 20000));
                CHECK(t.KeptMask() == 1u << unsigned(LeftClass::Deferred));
            }
            // A dark picture still shows a real fault: surfaces flashing black with the class moved.
            {
                CoverageTrial t;
                t.Observe(Dark(.02f, {{LeftClass::Deferred, 50}}, 3000.f, .01f), 0);
                t.Observe(Dark(.02f, {{LeftClass::Deferred, 50}}, 3100.f, .01f), 5000);
                t.Observe(Dark(.004f, {}, 3000.f, .01f), 10000);
                CHECK(t.Observe(Dark(.004f, {}, 3000.f, .25f), 15000)); // the capture's rate: 4 black samples of 16
                CHECK(t.VerdictOf(unsigned(LeftClass::Deferred)) == CoverageTrial::Verdict::Still && t.MoveMask() == 0);
            }
        }},
        {"DLAA off and on: a class put back keeps waiting in the next scene, and its waits keep growing", [] {
            const uint64_t minute = 60000;
            CoverageTrial before;
            const auto high = W(.02f, {{LeftClass::RuleOff, 30}, {LeftClass::Other, 30}});
            before.Observe(high, 0); before.Observe(high, 5000);
            CHECK(before.TrialClass() == int(LeftClass::RuleOff));
            CHECK(before.Observe(W(.02f, {}, 1.f, 0), 10000)); // black while settling
            const CoverageCarry carry = before.CarryOut();
            CHECK(carry.Any() && carry.kept == 0 && carry.put_backs[unsigned(LeftClass::RuleOff)] == 2);
            // The next scene, one minute later: RuleOff is not tried, the next class is.
            CoverageTrial next;
            next.Carry(carry, minute);
            CHECK(next.VerdictOf(unsigned(LeftClass::RuleOff)) == CoverageTrial::Verdict::Still);
            next.Observe(high, minute); next.Observe(high, minute + 5000);
            CHECK(next.TrialClass() == int(LeftClass::Other));
            // A scene that starts after the wait is over tries it again, and a second black waits forty minutes.
            CoverageTrial later;
            later.Carry(carry, 10000 + 10 * minute + 1);
            CHECK(later.VerdictOf(unsigned(LeftClass::RuleOff)) == CoverageTrial::Verdict::Unknown);
            const uint64_t at = 11 * minute;
            const auto alone = W(.02f, {{LeftClass::RuleOff, 30}});
            later.Observe(alone, at); later.Observe(alone, at + 5000);
            CHECK(later.TrialClass() == int(LeftClass::RuleOff));
            CHECK(later.Observe(W(.02f, {}, 1.f, 0), at + 10000));
            CHECK(later.StillUntil(unsigned(LeftClass::RuleOff)) == at + 10000 + 40 * minute);
        }},
        {"probation compares black with what the scene before had, and in a dark picture counts flashes only", [] {
            const uint32_t mask = 1u << unsigned(LeftClass::OwnViewport);
            CoverageCarry from;
            from.kept = mask;
            from.black_cells = 6.f; // the scene before had six lasting black cells with the class moved
            CoverageTrial same;
            same.Carry(from, 0);
            CHECK(!same.Observe(W(.003f, {}, 0.f, 7.f), 0) && same.MoveMask() == mask);  // about the same: stays
            CoverageTrial more;
            more.Carry(from, 0);
            CHECK(more.Observe(W(.003f, {}, 0.f, 12.f), 0) && more.MoveMask() == 0);      // clearly more: afresh
            // Dark: thousands of black cells are the picture; only a flash takes the carried class back.
            CoverageTrial dark;
            dark.Carry(from, 0);
            auto w = W(.003f, {}, .9f, 4000.f);
            w.dark = true;
            CHECK(!dark.Observe(w, 0) && dark.MoveMask() == mask);
            CoverageTrial flash;
            flash.Carry(from, 0);
            w.black_flashes = .2f;
            CHECK(flash.Observe(w, 0) && flash.MoveMask() == 0);
        }},
    });
}
