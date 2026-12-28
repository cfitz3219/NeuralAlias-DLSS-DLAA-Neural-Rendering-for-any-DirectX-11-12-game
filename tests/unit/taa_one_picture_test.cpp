// DLAA and the game's own TAA must not take turns on the screen: the two have another sharpness, and changing over again
// and again looks like a camera hunting for its focus (core/temporal_aa.hpp RouteLedger, ShiftTracker).
#include "test_support.hpp"
#include "core/temporal_aa.hpp"
#include "core/temporal_aa_pictures.hpp"
#include <functional>
using namespace na::taa;
namespace {

struct Run {
    uint32_t changes = 0; // of what is on the screen: DLAA's picture or the game's TAA
    uint32_t dlaa = 0;
    Way way = Way::None;
};
// `found`: the game's shift is known on this frame. `ready`: DLAA had a picture ready (else the game's pass fills in).
Run Play(uint64_t frames, const std::function<bool(uint64_t)>& found, const std::function<bool(uint64_t)>& ready)
{
    RouteLedger ledger;
    RouteOne route;
    route.most = Way::StandIn;
    route.shader = 7;
    route.outputs[0] = 1;
    route.output_count = 1;
    Run run;
    bool shown = false;
    for (uint64_t f = 1; f <= frames; ++f) {
        RouteFrame done;
        done.way = run.way;
        // Before the pass there is another chance: the game's TAA smooths over a missing picture itself.
        const bool dlaa = run.way != Way::None && (run.way == Way::Under || ready(f));
        done.held = run.way >= Way::Cover;
        done.written = done.delivered = dlaa;
        if (done.held && !dlaa) ledger.EvalRefused(f);
        ledger.EndFrame(f, done);
        run.changes += f > 1 && dlaa != shown;
        run.dlaa += dlaa;
        shown = dlaa;
        route.allowed = found(f);
        const Way was = run.way;
        const RoutePlan plan = ledger.Decide(EngageAsk{}, route, f);
        ledger.Settle(plan, was, route);
        run.way = plan.way;
    }
    return run;
}
bool Always(uint64_t) { return true; }
} // namespace

int main()
{
    return test::run({
        {"a shift that comes and goes every half second does not switch DLAA on and off", [] {
            // Battlefront II, Dec 27: nine frames without it out of every 32, for six minutes.
            const Run r = Play(20000, [](uint64_t f) { return f % 32 >= 9; }, Always);
            CHECK(r.changes <= 6);
        }},
        {"and DLAA is back once the shift stays", [] {
            const Run r = Play(20000, [](uint64_t f) { return f > 6000 || f % 32 >= 9; }, Always);
            CHECK(r.way == Way::StandIn && r.changes <= 7 && r.dlaa > 11900);
        }},
        {"one loss (a cutscene, a loading screen) costs nothing but itself", [] {
            const Run r = Play(5000, [](uint64_t f) { return f < 1000 || f >= 1100; }, Always);
            CHECK(r.changes == 3 && r.dlaa >= 4895);
        }},
        {"losses far apart are never held against it", [] {
            const Run r = Play(49999, [](uint64_t f) { return f % 2000 >= 30; }, Always);
            CHECK(r.dlaa > 49000 && r.way == Way::StandIn);
        }},
        {"an overloaded card: single missing pictures end in one steady way", [] {
            const Run r = Play(1500, Always, [](uint64_t f) { return f % 5 != 0; });
            CHECK(r.changes <= 24 && r.way == Way::Under);
        }},
        {"a rare missing picture changes nothing", [] {
            const Run r = Play(20000, Always, [](uint64_t f) { return f % 100 != 0; });
            CHECK(r.way == Way::StandIn && r.dlaa >= 19790);
        }},
    });
}
