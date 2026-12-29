// Our own sample beside a game's TAA pattern (core/temporal_aa.hpp OwnSampleOf, ShiftForecast): how evenly the samples
// DLSS is given cover a pixel or a shading block, and what happens when the game's pattern does not go on as foretold.
#include "test_support.hpp"
#include "core/fold_shading.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_jitter.hpp"
#include <cmath>
#include <functional>
#include <vector>
using namespace na::taa;
namespace {

double Radical(uint32_t i, uint32_t base)
{
    double f = 1, r = 0;
    for (; i; i /= base) { f /= base; r += f * (i % base); }
    return r;
}
struct P { double x, y; };
P GameShift(uint64_t frame, uint32_t cycle) // the usual pattern: Halton 2, 3, inside one pixel
{
    const uint32_t i = uint32_t(frame % cycle) + 1;
    return {Radical(i, 2) - 0.5, Radical(i, 3) - 0.5};
}
SampleAsk Ask(Way way, uint32_t bx, uint32_t by, uint32_t cycle)
{
    SampleAsk a;
    a.way = way;
    a.game_shifts = true;
    a.cycle = cycle;
    a.block[0] = bx;
    a.block[1] = by;
    return a;
}
// The largest distance from anywhere in the block (it repeats on all sides) to the nearest sample, in pixels.
double Gap(const std::vector<P>& s, double bx, double by)
{
    const int n = 96;
    double worst = 0;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const double x = (i + 0.5) / n * bx, y = (j + 0.5) / n * by;
            double best = 1e9;
            for (const P& p : s) {
                double dx = std::fabs(std::remainder(x - p.x, bx)), dy = std::fabs(std::remainder(y - p.y, by));
                best = (std::min)(best, dx * dx + dy * dy);
            }
            worst = (std::max)(worst, best);
        }
    return std::sqrt(worst);
}
// One round of DLSS's pattern as it is drawn beside a game of `cycle` samples, which stands at `phase` when it starts.
std::vector<P> Round(uint32_t bx, uint32_t by, uint32_t positions, uint32_t cycle, uint32_t phase, bool foretold)
{
    std::vector<P> out;
    for (uint32_t n = 0; n < positions; ++n) {
        const auto js = neural_alias::scene_jitter(n, positions, true, false, 0);
        const double q[2] = {js.x_pixels, js.y_pixels};
        const P g = GameShift(n + phase, cycle);
        const double next[2] = {g.x, g.y};
        const auto own = OwnSampleOf(Ask(Way::StandIn, bx, by, cycle), q, foretold ? next : nullptr);
        out.push_back({g.x + own.px[0], g.y + own.px[1]});
    }
    return out;
}

} // namespace

int main() { return test::run({
    {"with the game's next shift known, the samples cover the whole block evenly whatever the game's pattern", [] {
        struct { uint32_t bx, by, positions; double most; } level[] = {
            {1, 1, na::fold::kCycleDlaa, 0.21}, {2, 1, na::fold::kCycleQuality, 0.32}, {2, 2, na::fold::kCyclePerformance, 0.30}};
        for (const auto& l : level)
            for (const uint32_t cycle : {2u, 3u, 4u, 8u, 16u}) {
                if (l.bx * l.by == 1 && cycle > 4) continue; // DLAA beside a pattern that covers the pixel: ours stays out
                double before = 0;
                for (uint32_t phase = 0; phase < cycle; ++phase) {
                    CHECK(Gap(Round(l.bx, l.by, l.positions, cycle, phase, true), l.bx, l.by) <= l.most);
                    before = (std::max)(before, Gap(Round(l.bx, l.by, l.positions, cycle, phase, false), l.bx, l.by));
                }
                CHECK(before > l.most * 1.5); // what merely adding the two gave at its worst line-up
            }
    }},
    {"what DLSS is told stays inside its half pixel, and our own sample inside the widened viewport", [] {
        using namespace na::fold;
        for (const Mode m : {Mode::Off, Mode::Quality, Mode::Performance}) {
            const Spacing sp = JitterSpacing(m, Mode::Off);
            const SampleAsk ask = Ask(Way::Cover, sp.block.x, sp.block.y, 4);
            const double border = RasterBorder(sp) + FillBorder(ask);
            for (uint32_t n = 0; n < 96; ++n) {
                const auto js = neural_alias::scene_jitter(n, 32, true, false, 0);
                const double q[2] = {js.x_pixels, js.y_pixels};
                const P g = GameShift(n, 4);
                const double next[2] = {g.x, g.y};
                const auto own = OwnSampleOf(ask, q, next);
                CHECK(own.fills);
                const uint32_t block[2] = {sp.block.x, sp.block.y}, pick[2] = {sp.pick.x, sp.pick.y};
                for (int k = 0; k < 2; ++k) {
                    const float drawn = float(own.px[k]) + KeptPixelCentring(block[k], pick[k]);
                    CHECK(std::fabs(drawn) < border);
                    CHECK(std::fabs(drawn) < 2.0f); // a packed sample holds no more
                    const float told = DeclaredJitter(block[k], pick[k], drawn + float(next[k]));
                    CHECK(std::fabs(told) <= 0.5f + 1e-4f);
                    CHECK(std::fabs(told - q[k]) < 1e-4);
                }
            }
        }
    }},
    {"the scene keeps its width while a short pattern of the game is lost for a moment", [] {
        ShortCycleHold hold;
        const auto border = [&](uint64_t f, uint32_t cycle) {
            SampleAsk a = Ask(Way::StandIn, 1, 1, cycle);
            a.border_cycle = hold.Frame(f, cycle);
            return SceneBorder(a, .5);
        };
        CHECK(border(1, 0) == 0 && border(2, 8) == 0);
        for (uint64_t f = 3; f < 50; ++f) CHECK(border(f, 4) == .5 + kFillReach);
        for (uint64_t f = 50; f < 160; ++f) CHECK(border(f, f % 3 ? 0 : 8) == .5 + kFillReach); // lost, or taken for a longer one
        CHECK(border(300, 8) == 0);
    }},
    {"ours stays as it was where the game's next shift is not known, and out of the way where the game's pattern does", [] {
        const double q[2] = {0.4, -0.3}, next[2] = {0.1, 0.2};
        auto own = OwnSampleOf(Ask(Way::StandIn, 1, 1, 8), q, next); // DLAA, a pattern that covers the pixel
        CHECK(!own.fills && own.px[0] == 0 && own.px[1] == 0);
        CHECK(SceneBorder(Ask(Way::StandIn, 1, 1, 8), .5) == 0); // and the scene is not drawn larger for it
        CHECK(SceneBorder(Ask(Way::StandIn, 1, 1, 4), .5) == .5 + kFillReach && SceneBorder(Ask(Way::StandIn, 2, 1, 8), 1.5) == 1.5 + kFillReach);
        CHECK(SceneBorder(Ask(Way::None, 1, 1, 8), .5) == .5);
        own = OwnSampleOf(Ask(Way::StandIn, 2, 1, 8), q, nullptr); // Quality, not known: the block's rest
        CHECK(!own.fills && std::fabs(own.px[0] - 0.4) < 1e-12 && own.px[1] == 0);
        own = OwnSampleOf(Ask(Way::None, 2, 2, 8), q, next); // no TAA of the game in use: all of ours
        CHECK(!own.fills && std::fabs(own.px[0] - 0.8) < 1e-12 && std::fabs(own.px[1] + 0.6) < 1e-12);
        SampleAsk a = Ask(Way::StandIn, 2, 2, 8);
        a.game_shifts = false;
        own = OwnSampleOf(a, q, next);
        CHECK(!own.fills && std::fabs(own.px[0] - 0.8) < 1e-12);
        CHECK(FillBorder(a) == 0);
        a = Ask(Way::Under, 1, 1, 8); // the smaller window: DLSS at Present, after the game's own pass took its shift out
        a.small_window = true;
        CHECK(!OwnSampleOf(a, q, next).fills);
        a.way = Way::StandIn; // in the pass's place the shift is still in the picture, and DLSS makes a larger one of it
        CHECK(OwnSampleOf(a, q, next).fills);
        a.small_world = true;
        CHECK(!OwnSampleOf(a, q, next).fills);
    }},
    {"the forecast is right on every frame once the pattern came round, also past a frame that was not read", [] {
        for (const uint32_t cycle : {2u, 4u, 8u, 16u, 32u}) {
            ShiftForecast f;
            uint64_t known_from = 0;
            for (uint64_t frame = 100; frame < 700; ++frame) {
                double next[2];
                const P g = GameShift(frame, cycle);
                if (f.Next(frame, next)) {
                    if (!known_from) known_from = frame;
                    CHECK(std::fabs(next[0] - g.x) < 1e-6 && std::fabs(next[1] - g.y) < 1e-6);
                } else CHECK(!f.cycle());
                if (frame % 90 != 7) f.Seen(frame, g.x, g.y);
            }
            CHECK(known_from && known_from <= 100 + (std::max)(2u * cycle, 8u) + 12);
            CHECK(f.cycle() == cycle && f.misses() == 0);
        }
    }},
    {"a pattern that starts over costs three frames, then it is known again; a game that never keeps to it is left alone", [] {
        ShiftForecast f;
        uint64_t frame = 1, start = 0, wrong = 0;
        const auto play = [&](uint64_t frames, const std::function<P(uint64_t)>& shift) {
            uint64_t told = 0;
            for (uint64_t i = 0; i < frames; ++i, ++frame) {
                double next[2];
                const P g = shift(frame);
                if (f.Next(frame, next)) { ++told; wrong += std::fabs(next[0] - g.x) > 0.02 || std::fabs(next[1] - g.y) > 0.02; }
                f.Seen(frame, g.x, g.y);
            }
            return told;
        };
        const auto pattern = [&](uint64_t n) { return GameShift(n - start, 8); };
        CHECK(play(200, pattern) >= 180);
        CHECK(wrong == 0);
        start = frame + 3; // a camera cut
        start -= 8;
        play(1000, pattern);
        CHECK(wrong <= 3 && f.misses() == 1);
        double next[2];
        CHECK(f.Next(frame, next));
        // Every 40 frames the pattern jumps: the rests grow until next to nothing is foretold.
        wrong = 0;
        const auto jumps = [&](uint64_t n) { return GameShift(n + n / 40 * 3, 8); };
        play(20000, jumps);
        const uint64_t early = wrong;
        play(20000, jumps);
        CHECK(early <= 36 && wrong - early <= 18);
    }},
    {"a game that holds its shift still while nothing moves keeps its pattern's length, and is not foretold meanwhile", [] {
        ShiftForecast f;
        uint64_t frame = 1;
        double next[2];
        for (int turn = 0; turn < 6; ++turn) {
            for (int i = 0; i < 300; ++i, ++frame) { const P g = GameShift(frame, 4); f.Seen(frame, g.x, g.y); }
            CHECK(f.cycle() == 4);
            for (int i = 0; i < 100; ++i, ++frame) { // it rests: neither a pattern of two frames nor none
                f.Seen(frame, 0.0, 0.0);
                CHECK(f.cycle() == 4 && (i < (turn ? 2 : 20) || !f.Next(frame + 1, next)));
            }
        }
        for (int i = 0; i < 9000; ++i, ++frame) f.Seen(frame, 0.0, 0.0);
        CHECK(f.cycle() == 0); // gone for good
    }},
    {"where DLAA is given what the game's own pass wrote, ours makes up for nothing", [] {
        SampleAsk a;
        a.way = Way::Under; a.game_shifts = true; a.cycle = 8; a.block[0] = 2;
        const double q[2] = {0.25, 0.25}, next[2] = {0.25, -0.25};
        CHECK(OwnSampleOf(a, q, next).fills && FillBorder(a) > 0);
        a.finished = true;
        const auto own = OwnSampleOf(a, q, next);
        CHECK(!own.fills && FillBorder(a) == 0 && own.px[0] == OwnSampleOf(a, q, nullptr).px[0]);
    }},
    {"a picture that lands beside the place meant ends the forecast, once per frame", [] {
        ShiftForecast f;
        for (uint64_t frame = 1; frame <= 40; ++frame) { const P g = GameShift(frame, 8); f.Seen(frame, g.x, g.y); f.Landed(frame, 0.0); }
        double next[2];
        CHECK(f.Next(41, next) && f.landed() == 40);
        const P g = GameShift(41, 8);
        f.Seen(41, g.x, g.y);
        f.Landed(41, 0.4); // its frames are recorded ahead: the sample drawn was another frame's
        f.Landed(41, 0.4);
        CHECK(f.misses() == 1 && !f.Next(42, next));
    }},
}); }
