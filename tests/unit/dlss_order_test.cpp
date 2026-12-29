// The start-up warm-up and the level's own DLSS, in every order two threads and the game can come in (core/dlss_order.hpp).
// Found 2026-12-29: at Quality right after the start, in a third of the first starts, coloured bands over the whole picture.
#include "test_support.hpp"
#include "core/dlss_order.hpp"
using namespace na::dlss_order;
namespace {
using Rule = Answer (*)(const Facts&);
Answer AsBefore(const Facts& f) { return f.wanted ? Answer::Make : Answer::GiveUp; } // nobody asked for the other
enum Step { Asks, Counted, Makes, Done };
struct World {
    Step warm = Asks, level = Asks;
    int warm_left = 2, in_use = 0;
    bool nvidia_taken_by_warm = false, frame_made = false, stopped = false, spoiled = false;
};
struct Seen { int ends = 0, spoiled = 0, stuck = 0, both_made = 0; };

// Every step that is possible now, one after the other. frame: a frame that waited too long makes its own feature.
void Walk(const World& w, Rule real, Rule warm_up, bool frame, bool stop, Seen& seen)
{
    bool moved = false;
    const auto go = [&](World next) { moved = true; Walk(next, real, warm_up, frame, stop, seen); };
    const Facts f{!w.stopped, w.warm != Done, w.level == Counted ? 1 : 0, w.in_use};
    if (w.warm == Asks) {
        const Answer a = warm_up(f);
        World n = w;
        if (a == Answer::GiveUp) { n.warm = Done; go(n); }
        else if (a == Answer::Make) { n.warm = Makes; n.nvidia_taken_by_warm = true; go(n); }
    } else if (w.warm == Makes) {
        World n = w;
        if (n.warm_left) { --n.warm_left; n.spoiled = n.spoiled || n.in_use; }
        else { n.warm = Done; n.nvidia_taken_by_warm = false; }
        go(n);
    }
    if (w.level == Asks) {
        const Answer a = real(f);
        World n = w;
        if (a == Answer::GiveUp) { n.level = Done; go(n); }
        else if (a == Answer::Make) { n.level = Counted; go(n); }
    } else if (w.level == Counted && !w.nvidia_taken_by_warm) {
        World n = w; n.level = Done; ++n.in_use; go(n);
    }
    if (frame && !w.frame_made && !w.stopped && !w.nvidia_taken_by_warm) { World n = w; n.frame_made = true; ++n.in_use; go(n); }
    if (stop && !w.stopped) { World n = w; n.stopped = true; go(n); }
    if (moved) return;
    ++seen.ends;
    seen.spoiled += w.spoiled;
    seen.stuck += w.warm != Done || w.level != Done;
    seen.both_made += !w.warm_left && w.in_use;
}
Seen All(Rule real, Rule warm_up, bool frame, bool stop) { Seen s; Walk({}, real, warm_up, frame, stop, s); return s; }
}
int main() { return test::run({
    {"no order of the two makers spoils the level's feature, and none is left waiting", [] {
        const Seen s = All(Real, WarmUp, false, false);
        CHECK(s.ends > 0); CHECK(s.spoiled == 0); CHECK(s.stuck == 0);
        CHECK(s.both_made == s.ends); // the level only waits: nothing is lost
    }},
    {"nor with a frame that makes its own, nor when DLSS is let go in the middle", [] {
        for (const bool stop : {false, true}) {
            const Seen s = All(Real, WarmUp, true, stop);
            CHECK(s.ends > 0); CHECK(s.spoiled == 0); CHECK(s.stuck == 0);
        }
    }},
    {"this test catches the rule as it was, and either half of the repair alone", [] {
        CHECK(All(AsBefore, AsBefore, false, false).spoiled > 0);
        CHECK(All(Real, AsBefore, true, false).spoiled > 0);
        const Seen half = All(AsBefore, WarmUp, false, false);
        CHECK(half.spoiled == 0); CHECK(half.both_made < half.ends); // sound, but the warm-up is lost for nothing
    }},
    {"the answers one by one", [] {
        CHECK(Real({true, true, 0, 0}) == Answer::Wait);
        CHECK(Real({true, false, 1, 1}) == Answer::Make);
        CHECK(Real({false, true, 0, 0}) == Answer::GiveUp); // outdated: it does not wait for the warm-up either
        CHECK(WarmUp({true, false, 0, 0}) == Answer::Make);
        CHECK(WarmUp({true, true, 1, 0}) == Answer::GiveUp);
        CHECK(WarmUp({true, true, 0, 1}) == Answer::GiveUp);
        CHECK(WarmUp({false, true, 0, 0}) == Answer::GiveUp);
    }},
}); }