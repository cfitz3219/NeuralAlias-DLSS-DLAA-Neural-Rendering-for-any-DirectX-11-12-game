// The low-latency pacer and the screen it paces for, run against a made-up game, graphics card and screen.
// Each case recreates a fault that came with an earlier improvement; the commit that repaired it is named.
#include "test_support.hpp"
#include "host_dx12/latency/frame_pacer.hpp"
#include <algorithm>
#include <cstring>
#include <vector>
using namespace na::latency;

namespace {
struct Outcome { double delay_ms = 0, frame_ms = 0, slow_delay_ms = 0; }; // slow: one frame in a hundred waits longer

// A game that keeps up to three finished frames in front of the card. `paced`: the rule decides when each frame
// starts. The delay is from a frame's start (the game reads input) to the card finishing it.
// Every `every`th frame the game takes `hitch` ms longer; the program asks the rule whether such a frame ends what it learned.
Outcome Play(bool paced, double hitch, int every = 45)
{
    PacerRule rule;
    std::vector<double> finish, delays;
    double start = 0, card_free = 0, previous = 0;
    double delay = 0, frames = 0, counted = 0;
    constexpr int kFrames = 4000, kFrom = 1000;
    for (int i = 0; i < kFrames; ++i) {
        // The card needs 10 to 14 ms, the game about 7.
        const double card = 12.0 + ((i * 7) % 5 - 2);
        const double work = 7.0 + ((i * 11) % 7 - 3) * .3 + (i % every == 0 ? hitch : 0.0);
        const double ready = start + work;
        const double door = i >= 3 ? finish[size_t(i) - 3] : 0;
        const double handed = (std::max)(ready, door);
        const double queue = (std::max)(0.0, card_free - handed);
        const double done = (std::max)(handed, card_free) + card;
        if (i >= kFrom) { delays.push_back(done - start); delay += done - start; frames += handed - previous; ++counted; }
        PacerInput f;
        f.work_ms = float(work); f.stuck_ms = float(handed - ready); f.queue_ms = float(queue);
        f.interval_ms = float(handed - previous); f.card_ms = queue > 0 ? float(card) : 0.f;
        if (PacerRule::Forgets(f.interval_ms)) rule.Reset();
        const float wait = rule.Next(f);
        finish.push_back(done); card_free = done; previous = handed;
        start = handed + (paced ? wait : 0.f);
    }
    std::sort(delays.begin(), delays.end());
    return {delay / counted, frames / counted, delays[delays.size() * 99 / 100]};
}

// Windows' counters for one swap chain, as they add up over time.
struct Screen {
    ScreenWatch watch;
    double refreshes = 1000, presents = 1000;
    uint64_t now = 1000000;
    float hz = 0, top = 0;
    void Run(double seconds, double refresh_rate, double shown_rate)
    {
        for (int i = 0; i < int(seconds * 20 + .5); ++i) {
            now += 50000; refreshes += refresh_rate * .05; presents += shown_rate * .05;
            watch.Sample(now, true, uint32_t(refreshes), uint32_t(presents), now, hz, top);
            watch.Holds(now, false);
        }
    }
};
} // namespace

int main() { return test::run({
    {"the line in front of the card stays short for the whole session, not only at first (431ce412)", [] {
        // The first version scaled its wait down whenever a frame came late, and frames are never all alike. The line
        // filled up again within seconds: here 38 of the 48 ms without pacing, where 21 can be had.
        for (double hitch : {0.0, 25.0}) {
            const auto off = Play(false, hitch), on = Play(true, hitch);
            std::printf("  unpaced %.1f ms delay, %.2f ms a frame; paced %.1f ms delay, %.2f ms a frame\n",
                        off.delay_ms, off.frame_ms, on.delay_ms, on.frame_ms);
            CHECK(off.delay_ms > 45.0);                // the made-up game does have a full line to take away
            CHECK(on.delay_ms < .55 * off.delay_ms);   // and most of it stays away
            CHECK(on.frame_ms < (hitch > 0 ? 1.05 : 1.01) * off.frame_ms); // for next to no frame rate
        }
    }},
    {"a hitch of a tenth of a second does not let the line fill up again", [] {
        // Such a frame used to end everything learned: the next sixteen frames ran with the full line again.
        const auto off = Play(false, 120.0, 400), on = Play(true, 120.0, 400);
        std::printf("  unpaced %.1f ms, one in a hundred %.1f ms; paced %.1f ms, one in a hundred %.1f ms, %.2f ms a frame (%.2f)\n",
                    off.delay_ms, off.slow_delay_ms, on.delay_ms, on.slow_delay_ms, on.frame_ms, off.frame_ms);
        CHECK(on.slow_delay_ms < .7 * off.slow_delay_ms);
        CHECK(on.frame_ms < 1.01 * off.frame_ms);
    }},
    {"with no generated pictures the game is held under a variable screen's limit too (431ce412)", [] {
        NEAR(double(RefreshHold::IntervalUs(1, 165.f, true)), 1e6 / 157.4375, 2);
        NEAR(double(RefreshHold::IntervalUs(3, 165.f, true)), 3e6 / 157.4375, 2); // three pictures for each real frame
        CHECK(RefreshHold::IntervalUs(0, 165.f, true) == 0 && RefreshHold::IntervalUs(1, 0.f, true) == 0);
    }},
    {"a slow scene does not turn a fixed screen into a variable one (a6a7a612)", [] {
        Screen s; s.hz = s.top = 165.f;
        s.Run(6, 165, 100);
        CHECK(s.watch.kind == ScreenWatch::Kind::Fixed);
        s.Run(3, 30, 30); // slower than any variable screen can go: Windows only counted the refreshes with a new picture
        s.Run(3, 24, 24);
        CHECK(s.watch.kind == ScreenWatch::Kind::Fixed);
        CHECK(!s.watch.Holds(s.now, false));
    }},
    {"two votes for a variable screen with an undecided spell between them are not two in a row (a6a7a612)", [] {
        Screen s; s.hz = s.top = 165.f;
        s.Run(1.1, 157.4, 157.4); // one window: the first vote
        CHECK(s.watch.kind == ScreenWatch::Kind::Unknown);
        s.Run(3, 165, 165);       // the full rate: both kinds of screen look like this
        s.Run(1, 157.4, 157.4);
        CHECK(s.watch.kind == ScreenWatch::Kind::Unknown);
        s.Run(3, 157.4, 157.4);   // and now it lasts
        CHECK(s.watch.kind == ScreenWatch::Kind::Variable && s.watch.Holds(s.now, false));
    }},
    {"repeating the same old refresh is no measurement, and the answer runs out (62ad2117)", [] {
        Screen s; s.hz = s.top = 165.f;
        s.Run(5, 157.4, 157.4);
        CHECK(s.watch.kind == ScreenWatch::Kind::Variable);
        const uint64_t stuck = s.now;
        for (int i = 0; i < 40; ++i) { // two seconds in which Windows keeps returning the last answer
            s.now += 50000;
            s.watch.Sample(s.now, true, uint32_t(s.refreshes), uint32_t(s.presents), stuck, s.hz, s.top);
        }
        CHECK(!s.watch.Holds(s.now, false));
        CHECK(s.watch.kind == ScreenWatch::Kind::Unknown);
    }},
    {"the menu's latency is always that of the pictures shown now, and a comparison never mixes two kinds", [] {
        DelayReading r;
        uint64_t now = 1000;
        char text[192];
        const auto play = [&](bool on, bool pictures, float ms, float wait) {
            for (int i = 0; i < 150; ++i) r.Add(on, pictures, ms, 14.f, wait, now += 14);
        };
        const auto says = [&](const char* part) { return std::strstr(text, part) != nullptr; };
        play(true, true, 25.8f, 2.f);   // Frame Generation runs
        play(true, false, 16.7f, 0.f);  // and rests
        r.Text(text, true, now);
        CHECK(says("16.7 ms") && !says("25.8") && !says("Frame Generation"));
        play(false, false, 16.4f, 0.f);
        r.Text(text, false, now);
        CHECK(says("16.4 ms") && !says("On "));
        play(false, true, 30.2f, 0.f);
        play(true, true, 25.8f, 2.f);   // the switch, with generated pictures on both sides
        r.Text(text, true, now);
        CHECK(says("Game and card delay with Frame Generation") && says("Off 30.2 ms") && says("On 25.8 ms"));
    }},
}); }
