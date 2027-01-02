// How long frames may wait for the upscaler's next feature (src/core/load_wait.hpp).
#include "core/load_wait.hpp"
#include <cstdio>

using na::load_wait::Load;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

// A load of `takes` ms met by frames of `frame` ms: how long the game stood still in all, and the longest single wait.
struct Outcome { double held = 0, longest = 0; unsigned passed = 0; };
static Outcome run(double takes, double frame, bool picture)
{
    Load load;
    Outcome o;
    for (double t = 0; t < takes;) {
        load.Met(static_cast<uint64_t>(t) + 1);
        const double may = load.MayHold(picture), left = takes - t, wait = may < left ? may : left;
        if (wait > 0) { load.Held(wait); o.held += wait; if (wait > o.longest) o.longest = wait; }
        if (may >= left && may > 0) break; // made while this frame waited
        load.Passed();
        t += wait + frame;
    }
    o.passed = load.passed;
    return o;
}

int main()
{
    // The levels' warm-up at the start: the first frames wait half a second in all, then the game goes on.
    {
        Load load;
        CHECK(load.MayHoldAtStart() == na::load_wait::kStartHoldMs);
        unsigned held = 0, frames = 0;
        while (const uint32_t may = load.MayHoldAtStart()) { const uint32_t w = may < 120 ? may : 120; load.Held(w); held += w; ++frames; }
        CHECK(held <= na::load_wait::kStartHoldMs && frames <= 6);
        load.Take();
        CHECK(load.MayHoldAtStart() == na::load_wait::kStartHoldMs);
    }
    // The start of a session: nothing upscaled was on screen, so nothing is held however long it takes.
    CHECK(run(13267, 16.7, false).held == 0);
    CHECK(run(40, 16.7, false).held == 0);
    // An ordinary creation with the picture on screen: waited for, no frame goes without.
    CHECK(run(62, 16.7, true).passed == 0);
    CHECK(run(62, 16.7, true).longest <= 62);
    // A model loaded for the first time (2.1 s): the game is held once, for a moment, and goes on.
    const Outcome model = run(2100, 16.7, true);
    CHECK(model.held <= na::load_wait::kHoldMs);
    CHECK(model.passed > 100);
    // Many short waits (another part of the runtime is busy for a millisecond in every frame) end too.
    Load many;
    unsigned waits = 0;
    while (many.MayHold(true)) { many.Held(0.2); ++waits; CHECK(waits < 1000); if (waits >= 1000) break; }
    CHECK(waits <= na::load_wait::kHoldMs);
    // One load's account ends with it.
    Load load;
    load.Met(0);
    CHECK(load.Any());
    load.Held(150); load.Passed(); load.Passed();
    CHECK(!load.MayHold(true));
    const Load was = load.Take();
    CHECK(was.passed == 2 && was.held_ms >= 150);
    CHECK(!load.Any() && load.MayHold(true) == na::load_wait::kHoldMs && !load.passed);
    // Said once when it takes very long.
    load.Met(1000);
    CHECK(!load.SaySlow(5000));
    CHECK(load.SaySlow(11001));
    CHECK(!load.SaySlow(20000));
    if (!failures) std::printf("load_wait: all passed\n");
    return failures ? 1 : 0;
}
