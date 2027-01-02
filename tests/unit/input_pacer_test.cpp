// Where the low-latency pacer waits: finding the thread that reads the input, and the wait before that read, run
// against made-up games with one, two or three threads in a row, a graphics card and a screen.
#include "test_support.hpp"
#include "host_dx12/latency/input_pacer.hpp"
#include <algorithm>
#include <cmath>
#include <vector>
using namespace na::latency;

namespace {
struct Game {
    double think = 4, draw = 5, submit = 0, card = 16;
    int ahead = 1, queued = 2;
    double refresh = 0;
    int hitch_every = 0;
    Game With(std::initializer_list<std::pair<double Game::*, double>> times, int more_ahead = 0) const
    {
        Game g = *this;
        for (const auto& t : times) g.*t.first = t.second;
        g.ahead += more_ahead; g.queued += more_ahead;
        return g;
    }
};
struct Outcome { double delay_ms = 0, fps = 0; };
enum class Place { Nowhere, AfterPresent, BeforeInput };

double Uneven(int i, int step) { return 1. + (((i * step) % 11) - 5) * .03; } // within 15 %, never in step between parts

// think: the reading thread's work; draw: the drawing thread's; submit: a third thread's (0: the second presents).
Outcome Play(const Game& g, Place place)
{
    constexpr int kFrames = 12000, kFrom = 6000;
    PacerRule after; InputPacer before;
    std::vector<double> began(kFrames + 1), read(kFrames + 1), drawn(kFrames + 1), handed(kFrames + 1), back(kFrames + 1), stuck(kFrames + 1), done(kFrames + 1), shown(kFrames + 1);
    double thinker = 0, drawer = 0, submitter = 0, woke = 0;
    const auto line = [&](PacerInput& f, int newest, double now) {
        f.stuck_ms = float(stuck[newest]); f.screen_ms = float(g.refresh);
        for (int i = newest; i > 1 && i > newest - 12; --i) if (done[i] <= now) {
            f.queue_ms = float((std::max)(0., done[i - 1] - handed[i]));
            f.idle_ms = float((std::max)(0., handed[i] - done[i - 1]));
            if (f.queue_ms > 0) f.card_ms = float(done[i] - done[i - 1]);
            return;
        }
    };
    double delay = 0;
    for (int i = 1; i <= kFrames; ++i) {
        began[i] = thinker;
        double wait = 0;
        if (place == Place::BeforeInput && i > 3) {
            PacerInput f;
            f.interval_ms = float(began[i] - began[i - 1]);
            int newest = i - 1;
            while (newest > 1 && back[newest] > thinker) --newest;
            line(f, newest, thinker);
            float gap = 0;
            for (int n = newest; n > 1 && back[n] > began[i - 1]; --n) gap = (std::max)(gap, float(back[n] - back[n - 1]));
            wait = before.Next(f, gap);
            before.applied = float(wait);
        }
        read[i] = thinker + wait;
        double ready = read[i] + g.think * Uneven(i, 3) + (g.hitch_every && i % g.hitch_every == 0 ? 60. : 0.);
        if (i > g.ahead) ready = (std::max)(ready, drawn[i - g.ahead]); // not further ahead of the drawing than that
        thinker = ready;
        const double finished = (std::max)(drawer, ready) + g.draw * Uneven(i, 7);
        handed[i] = g.submit > 0 ? (std::max)(submitter, finished) + g.submit * Uneven(i, 5) : finished;
        back[i] = handed[i];
        if (i > g.queued) back[i] = (std::max)(back[i], g.refresh > 0 ? shown[i - g.queued] : done[i - g.queued]);
        stuck[i] = back[i] - handed[i];
        done[i] = (std::max)(handed[i], done[i - 1]) + g.card * Uneven(i, 9);
        shown[i] = g.refresh > 0 ? (std::max)(std::ceil(done[i] / g.refresh) * g.refresh, shown[i - 1] + g.refresh) : done[i];
        double next = back[i];
        if (place == Place::AfterPresent) {
            PacerInput f;
            f.interval_ms = float(back[i] - back[i - 1]); f.work_ms = float(handed[i] - woke);
            line(f, i, back[i]);
            next += after.Next(f);
            woke = next;
        }
        if (g.submit > 0) { submitter = next; drawer = (std::max)(finished, i > 1 ? back[i - 1] : 0.); drawn[i] = finished; }
        else { drawer = next; drawn[i] = next; }
        if (i > kFrom) delay += shown[i] - read[i];
    }
    return {delay / (kFrames - kFrom), 1000. * (kFrames - kFrom) / (shown[kFrames] - shown[kFrom])};
}

// One thread does it all: input, work, maybe a wait for the card to finish the last picture, work, Present.
Outcome PlayAlone(double work, double card, bool waits_inside, double refresh, bool paced, float* kept = nullptr)
{
    constexpr int kFrames = 12000, kFrom = 6000;
    PacerRule rule; WaitTrial trial;
    std::vector<double> read(kFrames + 1), handed(kFrames + 1), back(kFrames + 1), done(kFrames + 1), shown(kFrames + 1);
    double now = 0, woke = 0, delay = 0; float applied = 0;
    for (int i = 1; i <= kFrames; ++i) {
        read[i] = now;
        now += work / 2 * Uneven(i, 3);
        if (waits_inside) now = (std::max)(now, done[i - 1]);
        handed[i] = now += work / 2 * Uneven(i, 7);
        done[i] = (std::max)(handed[i], done[i - 1]) + card * Uneven(i, 9);
        shown[i] = refresh > 0 ? (std::max)(std::ceil(done[i] / refresh) * refresh, shown[i - 1] + refresh) : done[i];
        if (i > 2) now = (std::max)(now, refresh > 0 ? shown[i - 2] : done[i - 2]);
        back[i] = now;
        if (paced && i > 3) {
            PacerInput f;
            f.interval_ms = float(back[i] - back[i - 1]); f.work_ms = float(handed[i] - woke);
            f.stuck_ms = float(back[i] - handed[i]); f.screen_ms = float(refresh);
            for (int n = i; n > 1 && n > i - 12; --n) if (done[n] <= now) {
                f.queue_ms = float((std::max)(0., done[n - 1] - handed[n]));
                f.idle_ms = float((std::max)(0., handed[n] - done[n - 1]));
                if (f.queue_ms > 0) f.card_ms = float(done[n] - done[n - 1]);
                break;
            }
            applied = NextAfterPresent(rule, trial, f, applied, false);
            now += applied;
        }
        woke = now;
        if (i > kFrom) delay += shown[i] - read[i];
    }
    if (kept) *kept = trial.extra;
    return {delay / (kFrames - kFrom), 1000. * (kFrames - kFrom) / (shown[kFrames] - shown[kFrom])};
}

// One stretch of a game: each picture, `calls` says which threads ask for input and how often.
struct Asks { uint32_t thread; InputCall call; int turns, per; }; // turns every `per` pictures
bool Stretch(InputFinder& f, uint32_t presenting, std::vector<Asks> asks, int pictures = 60, bool playing = true)
{
    bool changed = false;
    for (int i = 0; i < pictures; ++i) {
        for (const auto& a : asks) if (i % a.per == 0) for (int n = 0; n < a.turns; ++n) f.Turn(a.thread, a.call);
        changed |= f.Picture(presenting, playing);
    }
    return changed;
}
constexpr auto M = InputCall::Messages; constexpr auto S = InputCall::State;
}

int main() { return test::run({
{"finds the thread that reads the input once per picture", [] {
    { InputFinder f; Stretch(f, 1, {{1, M, 1, 1}}, 600); CHECK(f.choice.thread == 0); } // one thread does it all: after Present
    { InputFinder f; Stretch(f, 2, {{1, M, 1, 1}}, 60); CHECK(f.choice.thread == 0); // one window of pictures is no proof
      Stretch(f, 2, {{1, M, 1, 1}}, 60); CHECK(f.choice.thread == 1 && f.choice.call == M); }
    { InputFinder f; Stretch(f, 2, {{1, S, 1, 1}, {3, M, 3, 1}}, 600); CHECK(f.choice.thread == 1 && f.choice.call == S); } // window thread on its own clock
    { InputFinder f; Stretch(f, 2, {{3, S, 1, 4}, {4, M, 7, 1}}, 600); CHECK(f.choice.thread == 0); } // nobody keeps step
    { InputFinder f; Stretch(f, 2, {{1, M, 1, 1}, {3, S, 1, 1}}, 600); CHECK(f.choice.thread == 0); } // two do: no guess
    { InputFinder f; Stretch(f, 2, {{1, M, 1, 1}, {1, S, 1, 1}}, 600); CHECK(f.choice.thread == 1); } // one thread, both ways
    { InputFinder f; Stretch(f, 2, {{1, M, 1, 1}}, 600); // a menu, a loading screen: the answer stays
      CHECK(!Stretch(f, 2, {}, 600, false)); CHECK(f.choice.thread == 1);
      CHECK(Stretch(f, 2, {}, 60)); CHECK(f.choice.thread == 0); // gone while playing: lost at once
      Stretch(f, 2, {{1, M, 1, 1}}, 120); CHECK(f.choice.thread == 0); // and taken up again only after longer proof
      Stretch(f, 2, {{1, M, 1, 1}}, 240); CHECK(f.choice.thread == 1); }
    { InputFinder f; // keys first, then work, then the message loop: the wait belongs before the keys
      for (int i = 0; i < 600; ++i) { f.Turn(1, S, 9.f); f.Turn(1, M, 5.f); f.Picture(2, true); }
      CHECK(f.choice.thread == 1 && f.choice.call == S); }
    { InputFinder f; // our wait made its pauses short: some turns are missed until the pause asked for is short too
      Stretch(f, 2, {{1, M, 1, 1}}, 120); CHECK(f.choice.thread == 1);
      for (int i = 0; i < 600; ++i) { if (f.pause_part < .1f || i % 10 < 7) f.Turn(1, M); f.Picture(2, true); }
      CHECK(f.choice.thread == 1 && f.losses == 0 && f.pause_part < .1f);
      for (int i = 0; i < 600; ++i) { f.Turn(1, M); if (f.pause_part < .2f) f.Turn(1, M); f.Picture(2, true); } // and back
      CHECK(f.choice.thread == 1 && f.pause_part >= .2f);
      for (int i = 0; i < 600; ++i) { if (i % 2) f.Turn(1, M); f.Picture(2, true); } // really only every second picture
      CHECK(f.choice.thread == 0); }
    CHECK(InputFinder::PauseUs(16.f, 12.f) < InputFinder::PauseUs(16.f, 0.f)); // our wait took the idle time away
}},
{"a game that waits for the card inside its own frame is found by trying; no other game pays for it", [] {
    const Outcome off = PlayAlone(7, 14, true, 0, false), on = PlayAlone(7, 14, true, 0, true);
    CHECK(on.delay_ms < off.delay_ms - 5 && on.fps > off.fps * .985);
    { WaitTrial t; float w = 0; const auto turn = [](float idle, float interval) { PacerInput f; f.idle_ms = idle; f.interval_ms = interval; return f; };
      // a first try that fell into the game's start counts for itself only
      for (int i = 0; i < 20; ++i) w = t.Next(turn(1, 10), 16);
      for (int i = 0; i < 60; ++i) w = t.Next(turn(4, 16), 16);
      CHECK(t.tries == 1 && t.extra == 0);
      for (int i = 0; i < 400 && t.tries < 2; ++i) w = t.Next(turn(4, 16), 16);
      CHECK(t.extra > 0 && w > 0); }
    float kept = 1;
    const Outcome busy = PlayAlone(16, 6, false, 0, false), tried = PlayAlone(16, 6, false, 0, true, &kept); // its own work is the limit
    CHECK(tried.fps > busy.fps * .995 && std::fabs(tried.delay_ms - busy.delay_ms) < .2 && kept < .5f);
    PlayAlone(7, 5, false, 1000. / 60, true, &kept); // the screen is the limit: its own rule, no tries
    CHECK(kept == 0);
    { PacerRule r; WaitTrial t; float w = 0; // a ceiling already keeps the pace
      for (int i = 0; i < 2000; ++i) { PacerInput f; f.interval_ms = 6.4f; f.work_ms = 1.2f; w = (std::max)(w, NextAfterPresent(r, t, f, 0, true)); }
      CHECK(w == 0 && t.tries == 0); }
}},
{"waiting before the read beats waiting after Present in games with threads in a row", [] {
    const Game card;
    const auto better = [](const Game& g, double at_least_ms, double rate = .99) {
        const Outcome off = Play(g, Place::Nowhere), a = Play(g, Place::AfterPresent), b = Play(g, Place::BeforeInput);
        CHECK(b.delay_ms < a.delay_ms - at_least_ms);
        CHECK(b.fps > a.fps * rate && b.fps > off.fps * .97);
    };
    better(card, 8);                                            // the card is the limit
    better(card.With({}, 1), 20);                      // and the game keeps more frames ready
    better(card.With({{&Game::submit, 3}}), 20);                                  // a third thread presents
    better(card.With({{&Game::think, 3}, {&Game::draw, 10}, {&Game::card, 6}}), 2);             // the drawing thread is the limit: only tries can tell
    better(card.With({{&Game::think, 3}, {&Game::draw, 4}, {&Game::card, 6}, {&Game::refresh, 1000. / 60}}), 8); // the screen is the limit
    Game hitches; hitches.hitch_every = 400;
    better(hitches, 5);
    { // the reading thread is the limit: nothing to win, nothing lost
      const Game g = card.With({{&Game::think, 11}, {&Game::card, 6}});
      const Outcome off = Play(g, Place::Nowhere), b = Play(g, Place::BeforeInput);
      CHECK(b.fps > off.fps * .995 && b.delay_ms < off.delay_ms + .3); }
    { // a thread that keeps step but does not lead: the line stays whatever it waits, and it is let go
      InputPacer p; int i = 0;
      for (; i < 2000 && !p.useless; ++i) { PacerInput f; f.interval_ms = 16; f.queue_ms = 20; f.card_ms = 16; p.applied = p.Next(f, 0); }
      CHECK(p.useless && i > 180);
      InputFinder f; Stretch(f, 2, {{1, M, 1, 1}}, 600); f.LeaveOut(); CHECK(f.choice.thread == 0);
      Stretch(f, 2, {{1, M, 1, 1}, {3, S, 1, 1}}, 6000); CHECK(f.choice.thread == 3); }
    { // the screen was the limit and no longer is: its long wait goes at once, not step by step
      InputPacer p; float wait = 0;
      const auto turn = [&](float interval, float stuck) { PacerInput f; f.interval_ms = interval; f.stuck_ms = stuck; f.screen_ms = 16.67f; p.applied = wait = p.Next(f, interval); };
      for (int i = 0; i < 600; ++i) turn(16.67f, (std::max)(0.f, 12.f - wait) + 1.f);
      CHECK(wait > 6);
      for (int i = 0; i < 20; ++i) turn(22.f, 0);
      CHECK(wait < 2.1f); }
    { // after a hitch the wait goes on where it was
      InputPacer p; float wait = 0;
      const auto turn = [&](float interval) { PacerInput f; f.interval_ms = interval; f.queue_ms = 3; f.card_ms = 20; p.applied = wait = p.Next(f, interval); };
      for (int i = 0; i < 300; ++i) turn((std::max)(20.f, wait + 6.f));
      const float usual = wait;
      CHECK(usual > 5);
      turn(150.f); CHECK(wait == 0);
      turn(20.f); CHECK(wait > .7f * usual); }
    { // no word from the card at all: never a wait
      InputPacer p; float most = 0;
      for (int i = 0; i < 40; ++i) { PacerInput f; f.interval_ms = 0; most = (std::max)(most, p.Next(f, 0)); }
      CHECK(most == 0); }
}},
}); }
