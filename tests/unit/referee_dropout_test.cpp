// The Referee's sample-locked dropout watch (core/referee_dropout.hpp), on the jitter sequence and
// the black frames of the Three Kingdoms capture of 2026-11-21 (p32176, frames 1910..1920).
#include "test_support.hpp"
#include "core/referee_dropout.hpp"
#include <functional>
#include <vector>
using namespace na::referee;
namespace {
using S = DropoutWatch::Sample;
// The raster samples the game ran, in order (index.csv of the capture, then the sequence wraps).
const S kSamples[] = {{-.470734f, .419042f}, {.284144f, -.011118f}, {.039021f, -.441278f}, {-.206101f, .128563f},
                      {-.451223f, -.301597f}, {.303654f, .268243f}, {.058532f, -.161917f}, {-.186590f, .407924f},
                      {-.431713f, -.022236f}, {.323165f, -.452396f}, {.078043f, .117445f}, {-.167079f, -.312715f},
                      {-.412202f, .257125f}, {.342675f, -.173035f}, {.097553f, .396806f}, {-.147569f, -.033354f}};
constexpr unsigned kCells = 172 * 72;
// The capture: the ground dropped out when the picture was moved up by 0.30 px or more.
bool Black(S s) { return s.y <= -.30f; }
DropoutPair Pair(S before, S now, bool faulty)
{
    DropoutPair p;
    p.cells = kCells;
    if (!faulty) return p;
    if (!Black(before) && Black(now)) p.gone = 4;
    if (Black(before) && !Black(now)) p.back = 4;
    return p;
}
// Runs consecutive pairs until the phase changes or `most` pairs passed; returns pairs used.
unsigned Run(DropoutWatch& w, unsigned& at, unsigned most, const std::function<bool()>& faulty)
{
    for (unsigned n = 1; n <= most; ++n, ++at) {
        const S before = kSamples[at % 16], now = kSamples[(at + 1) % 16];
        if (w.Observe(Pair(before, now, faulty()), before, now, true)) { ++at; return n; }
    }
    return 0;
}
}

int main()
{
    return test::run({
        {"a cell counts when part of it is exactly black on one side of the pair only", [] {
            // 12 values per cell; black share before at 10, now at 11.
            std::vector<float> field(4 * 12, 0.f);
            field[0 * 12 + 11] = .30f;                           // lit -> black
            field[1 * 12 + 10] = .60f;                           // black -> lit
            field[2 * 12 + 10] = .40f; field[2 * 12 + 11] = .40f; // black on both: a dark object, not a dropout
            field[3 * 12 + 11] = .02f;                           // one black place: below the share
            const auto p = CountDropouts(field.data(), 4, 12, 10, 11);
            CHECK(p.gone == 1 && p.back == 1 && p.cells == 4);
        }},
        {"the capture's dropouts start a trial, and the same samples coming back clean keep the move", [] {
            DropoutWatch w;
            unsigned at = 0;
            const unsigned seen = Run(w, at, 200, [] { return true; });
            CHECK(seen > 0 && seen <= DropoutWatch::kWindow);
            CHECK(w.Current() == DropoutWatch::Phase::Trial && w.MoveStillMeshes());
            CHECK(w.Onsets() >= 3 && w.Returns() >= 2);
            // Every remembered black sample is one the capture went black on.
            CHECK(w.BlackSamples() >= 2);
            for (unsigned i = 0; i < w.BlackSamples(); ++i) CHECK(Black(w.BlackSample(i)));
            const unsigned kept = Run(w, at, 700, [] { return false; });
            CHECK(kept >= DropoutWatch::kTrialLeast && kept < 100); // decided by the challenge samples, not by waiting
            CHECK(w.Current() == DropoutWatch::Phase::Kept && w.MoveStillMeshes());
            CHECK(w.Challenges() >= DropoutWatch::kChallenges && w.TrialEvents() == 0);
            // The original fault returning revokes the change.
            CHECK(Run(w, at, 64, [] { return true; }) > 0);
            CHECK(w.Current() == DropoutWatch::Phase::RuledOut && !w.MoveStillMeshes());
        }},
        {"a trial expires if it never revisits the formerly bad samples", [] {
            for (bool same_picture : {false, true}) {
                DropoutWatch w;
                unsigned at = 0;
                CHECK(Run(w, at, 200, [] { return true; }) > 0);
                CHECK(w.Current() == DropoutWatch::Phase::Trial);
                const DropoutPair clean{0, 0, kCells};
                const S other{0.75f, 0.75f};
                for (unsigned i = 0; i < DropoutWatch::kTrialMost; ++i)
                    w.Observe(clean, other, other, same_picture);
                CHECK(w.Current() == DropoutWatch::Phase::RuledOut && !w.MoveStillMeshes());
                CHECK(w.Challenges() == 0);
            }
        }},
        {"dropouts that continue with the meshes moved put the game's viewports back", [] {
            DropoutWatch w;
            unsigned at = 0;
            CHECK(Run(w, at, 200, [] { return true; }) > 0);
            CHECK(w.Current() == DropoutWatch::Phase::Trial);
            const unsigned out = Run(w, at, 700, [] { return true; });
            CHECK(out > DropoutWatch::kSettle && out < 64);
            CHECK(w.Current() == DropoutWatch::Phase::RuledOut && !w.MoveStillMeshes());
            // It is not tried again at once, and is looked at again later.
            CHECK(Run(w, at, 1000, [] { return true; }) == 0);
            CHECK(Run(w, at, DropoutWatch::kRetryAfter, [] { return true; }) > 0);
            CHECK(w.Current() == DropoutWatch::Phase::Watch);
        }},
        {"a cut to black, a fade and a change of view are not dropouts", [] {
            DropoutWatch w;
            DropoutPair cut; cut.cells = kCells; cut.gone = kCells - 10;
            DropoutPair back; back.cells = kCells; back.back = kCells - 10;
            for (unsigned i = 0; i < 40; ++i) {
                CHECK(!w.Observe(i % 2 ? back : cut, kSamples[i % 16], kSamples[(i + 1) % 16], true));
            }
            DropoutPair local; local.cells = kCells; local.gone = 3;
            DropoutPair local_back; local_back.cells = kCells; local_back.back = 3;
            for (unsigned i = 0; i < 40; ++i) // the view changed on every one of these pairs
                CHECK(!w.Observe(i % 2 ? local_back : local, kSamples[i % 16], kSamples[(i + 1) % 16], false));
            CHECK(w.Current() == DropoutWatch::Phase::Watch && w.Onsets() == 0);
        }},
        {"overlay watch: dropouts after the overlay move try the earlier rule, kept when they stop", [] {
            OverlayWatch w;
            CHECK(w.OverlaysOn());
            DropoutPair gone; gone.cells = kCells; gone.gone = 3;
            DropoutPair back; back.cells = kCells; back.back = 3;
            const DropoutPair none{0, 0, kCells};
            for (unsigned i = 0; i < 6 && w.Current() == OverlayWatch::Phase::On; ++i) w.Observe(i % 2 ? back : gone, true, true);
            CHECK(w.Current() == OverlayWatch::Phase::TrialOff && !w.OverlaysOn() && w.Busy());
            for (unsigned i = 0; i < OverlayWatch::kTrialLeast + OverlayWatch::kSettle + 1; ++i) w.Observe(none, true, false);
            CHECK(w.Current() == OverlayWatch::Phase::Off && !w.OverlaysOn());
            for (unsigned i = 0; i < OverlayWatch::kRetryAfter; ++i) w.Observe(none, true, false);
            CHECK(w.Current() == OverlayWatch::Phase::On && w.OverlaysOn()); // looked at again
        }},
        {"overlay watch: dropouts that continue without the move put the overlays back", [] {
            OverlayWatch w;
            DropoutPair gone; gone.cells = kCells; gone.gone = 3;
            DropoutPair back; back.cells = kCells; back.back = 3;
            for (unsigned i = 0; i < 6 && w.Current() == OverlayWatch::Phase::On; ++i) w.Observe(i % 2 ? back : gone, true, true);
            CHECK(w.Current() == OverlayWatch::Phase::TrialOff);
            for (unsigned i = 0; i < 20 && w.Current() == OverlayWatch::Phase::TrialOff; ++i) w.Observe(i % 2 ? back : gone, true, false);
            CHECK(w.Current() == OverlayWatch::Phase::RuledOut && w.OverlaysOn() && !w.Busy());
        }},
        {"overlay watch: one or two dropouts in a long trial are an answer too, it does not wait for a third", [] {
            OverlayWatch w;
            const DropoutPair gone{6, 0, 12384}, back{0, 6, 12384}, clean{0, 0, 12384};
            for (int i = 0; i < 40 && !w.Busy(); ++i) w.Observe(i % 4 == 0 ? gone : i % 4 == 1 ? back : clean, true, true);
            CHECK(w.Busy());
            for (int i = 0; i < 8; ++i) w.Observe(clean, true, true);
            w.Observe(gone, true, true);
            for (int i = 0; i < 80 && w.Busy(); ++i) w.Observe(clean, true, true);
            CHECK(w.Current() == OverlayWatch::Phase::RuledOut);
        }},
        {"overlay watch: persistent black with the overlays moved is tried off, kept off when the black goes", [] {
            OverlayWatch w;
            DropoutPair black; black.cells = kCells; black.black = 8;   // black on both frames of every pair
            const DropoutPair clean{0, 0, kCells};
            for (unsigned i = 0; i < OverlayWatch::kTrialLeast; ++i) w.Observe(black, true, true);
            CHECK(w.Current() == OverlayWatch::Phase::TrialOff);
            for (unsigned i = 0; i < OverlayWatch::kTrialLeast + OverlayWatch::kSettle + 1; ++i) w.Observe(clean, true, false);
            CHECK(w.Current() == OverlayWatch::Phase::Off && !w.OverlaysOn());
        }},
        {"overlay watch: persistent black that stays without the move puts the overlays back, once a scene", [] {
            OverlayWatch w;
            DropoutPair black; black.cells = kCells; black.black = 8;
            for (unsigned i = 0; i < OverlayWatch::kTrialLeast; ++i) w.Observe(black, true, true);
            CHECK(w.Current() == OverlayWatch::Phase::TrialOff);
            for (unsigned i = 0; i < OverlayWatch::kTrialLeast + OverlayWatch::kSettle + 1; ++i) w.Observe(black, true, false);
            CHECK(w.Current() == OverlayWatch::Phase::RuledOut && w.OverlaysOn());
        }},
        {"dropout watch: a move that leaves surfaces black for good is taken back", [] {
            DropoutWatch w;
            DropoutPair gone; gone.cells = kCells; gone.gone = 3;
            DropoutPair back; back.cells = kCells; back.back = 3;
            for (unsigned i = 0; i < 6 && w.Current() == DropoutWatch::Phase::Watch; ++i)
                w.Observe(i % 2 ? back : gone, kSamples[i % 16], kSamples[(i + 1) % 16], true);
            CHECK(w.Current() == DropoutWatch::Phase::Trial);
            DropoutPair black; black.cells = kCells; black.black = 10;  // no onset, no return: black on every sample
            for (unsigned i = 0; i < 40 && w.Current() == DropoutWatch::Phase::Trial; ++i)
                w.Observe(black, kSamples[i % 16], kSamples[(i + 1) % 16], true);
            CHECK(w.Current() == DropoutWatch::Phase::RuledOut && !w.MoveStillMeshes());
        }},
        {"overlay watch: dropouts while no overlay moved are not its business", [] {
            OverlayWatch w;
            DropoutPair gone; gone.cells = kCells; gone.gone = 3;
            DropoutPair back; back.cells = kCells; back.back = 3;
            for (unsigned i = 0; i < 40; ++i) CHECK(!w.Observe(i % 2 ? back : gone, true, false));
            CHECK(w.Current() == OverlayWatch::Phase::On);
        }},
        {"a trial that keeps failing is looked at again 2, 4, 8, 16 times less often (on, off, on)", [] {
            DropoutWatch w;
            unsigned at = 0;
            unsigned trials = 0;
            uint64_t expected = DropoutWatch::kRetryAfter;
            for (unsigned round = 0; round < 6; ++round) {
                CHECK(Run(w, at, 200, [] { return true; }) > 0);                       // the symptom: a trial
                CHECK(w.Current() == DropoutWatch::Phase::Trial);
                ++trials;
                CHECK(Run(w, at, 700, [] { return true; }) > 0);                       // it continues: ruled out
                CHECK(w.Current() == DropoutWatch::Phase::RuledOut && w.RuleOuts() == trials);
                CHECK(w.RetryIn() == expected);
                unsigned waited = 0;
                while (w.Current() == DropoutWatch::Phase::RuledOut && waited < 70000) waited += Run(w, at, 70000, [] { return true; });
                CHECK(waited == expected);
                if (round < DropoutWatch::kRetryGrowth) expected *= 2;
            }
            CHECK(expected == uint64_t(DropoutWatch::kRetryAfter) << DropoutWatch::kRetryGrowth);
            // A move that then holds for a whole retry period was a real answer: the count starts again.
            CHECK(Run(w, at, 200, [] { return true; }) > 0);
            CHECK(Run(w, at, 700, [] { return false; }) > 0);
            CHECK(w.Current() == DropoutWatch::Phase::Kept && w.RuleOuts() == trials);
            const DropoutPair clean{0, 0, kCells};
            for (unsigned i = 0; i <= DropoutWatch::kRetryAfter; ++i) w.Observe(clean, kSamples[i % 16], kSamples[(i + 1) % 16], true);
            CHECK(w.Current() == DropoutWatch::Phase::Kept && w.RuleOuts() == 0);
        }},
        {"dark picture (night, space): things moving in front of black start no trial; the capture's flashes still do", [] {
            // Things moving: on every pair some cells uncover black while others cover it.
            DropoutPair moving; moving.cells = kCells; moving.gone = 5; moving.back = 4; moving.black = 3000;
            DropoutWatch plain, dark;
            dark.BlackIsNormal(true);
            bool plain_changed = false;
            for (unsigned i = 0; i < 400; ++i) {
                plain_changed |= plain.Observe(moving, kSamples[i % 16], kSamples[(i + 1) % 16], true);
                CHECK(!dark.Observe(moving, kSamples[i % 16], kSamples[(i + 1) % 16], true));
            }
            CHECK(plain_changed);                                   // without the trait: trial after trial
            CHECK(dark.Current() == DropoutWatch::Phase::Watch && dark.Onsets() == 0);
            // The sample-locked fault is one-sided (black on one frame, back on the next): found in the dark too.
            unsigned at = 0;
            CHECK(Run(dark, at, 200, [] { return true; }) > 0);
            CHECK(dark.Current() == DropoutWatch::Phase::Trial);
            // In its trial, lasting black (which is the picture here) does not rule the move out.
            DropoutPair black; black.cells = kCells; black.black = 3000;
            for (unsigned i = 0; i < 12; ++i) dark.Observe(black, kSamples[0], kSamples[1], true);
            CHECK(dark.Current() == DropoutWatch::Phase::Trial);
        }},
        {"flashes of black are counted; things moving, lasting black and flashes of light are not", [] {
            const auto P = [](unsigned gone, unsigned back) { DropoutPair p; p.cells = kCells; p.gone = gone; p.back = back; return p; };
            FlashCount f;
            CHECK(!f.Note(P(6, 0), true) && f.Note(P(0, 6), true));            // black for one frame
            CHECK(!f.Note(P(4, 0), true) && !f.Note(P(0, 0), true) && f.Note(P(0, 5), true)); // black for two frames
            CHECK(f.Flashes() == 2);
            for (unsigned i = 0; i < 50; ++i) CHECK(!f.Note(P(5, 4), true));    // things moving: both directions at once
            CHECK(!f.Note(P(0, 6), true) && !f.Note(P(6, 0), true));            // a flash of light: the other order
            for (unsigned i = 0; i < FlashCount::kGap + 1; ++i) f.Note(P(0, 0), true);
            CHECK(!f.Note(P(6, 0), true));
            for (unsigned i = 0; i < FlashCount::kGap; ++i) CHECK(!f.Note(P(0, 0), true));
            CHECK(!f.Note(P(0, 6), true));                                      // too late: something left, something else arrived
            CHECK(!f.Note(P(6, 0), true) && !f.Note(P(0, 60), true));           // not the same surfaces coming back
            CHECK(!f.Note(P(6, 0), true) && !f.Note(P(0, 6), false));           // the view changed in between
            CHECK(f.Flashes() == 2);
        }},
        {"overlay watch: the same answer again and again is looked at less often; another answer starts over", [] {
            OverlayWatch w;
            DropoutPair gone; gone.cells = kCells; gone.gone = 3;
            DropoutPair back; back.cells = kCells; back.back = 3;
            const DropoutPair none{0, 0, kCells};
            uint64_t expected = OverlayWatch::kRetryAfter;
            for (unsigned round = 0; round < 4; ++round) {
                // Overlays on the sample: dropouts. On the game's grid: none. The earlier rule is kept (Off).
                for (unsigned i = 0; i < 6 && w.Current() == OverlayWatch::Phase::On; ++i) w.Observe(i % 2 ? back : gone, true, true);
                CHECK(w.Current() == OverlayWatch::Phase::TrialOff);
                while (w.Current() == OverlayWatch::Phase::TrialOff) w.Observe(none, true, false);
                CHECK(w.Current() == OverlayWatch::Phase::Off && w.SameAnswers() == round + 1);
                uint64_t waited = 0;
                while (w.Current() == OverlayWatch::Phase::Off && waited < 70000) { w.Observe(none, true, false); ++waited; }
                CHECK(waited == expected);   // the dropouts are shown again only this often
                expected *= 2;
            }
            // This time the dropouts continue without the move: the other answer, looked at again as soon as usual.
            for (unsigned i = 0; i < 6 && w.Current() == OverlayWatch::Phase::On; ++i) w.Observe(i % 2 ? back : gone, true, true);
            for (unsigned i = 0; i < 20 && w.Current() == OverlayWatch::Phase::TrialOff; ++i) w.Observe(i % 2 ? back : gone, true, false);
            CHECK(w.Current() == OverlayWatch::Phase::RuledOut && w.SameAnswers() == 1);
        }},
        {"overlay watch, dark picture: lasting black starts no trial", [] {
            OverlayWatch plain, dark;
            dark.BlackIsNormal(true);
            DropoutPair black; black.cells = kCells; black.black = 3000;
            for (unsigned i = 0; i < OverlayWatch::kTrialLeast * 2; ++i) { plain.Observe(black, true, true); dark.Observe(black, true, true); }
            CHECK(plain.Current() == OverlayWatch::Phase::TrialOff);
            CHECK(dark.Current() == OverlayWatch::Phase::On && dark.OverlaysOn());
        }},
        {"two isolated events far apart are forgotten", [] {
            DropoutWatch w;
            DropoutPair gone; gone.cells = kCells; gone.gone = 2;
            DropoutPair back; back.cells = kCells; back.back = 2;
            const DropoutPair none{0, 0, kCells};
            for (unsigned round = 0; round < 6; ++round) {
                CHECK(!w.Observe(gone, kSamples[1], kSamples[2], true));
                CHECK(!w.Observe(back, kSamples[2], kSamples[3], true));
                for (unsigned i = 0; i < DropoutWatch::kWindow + 2; ++i) CHECK(!w.Observe(none, kSamples[3], kSamples[5], true));
            }
            CHECK(w.Current() == DropoutWatch::Phase::Watch);
        }},
    });
}
