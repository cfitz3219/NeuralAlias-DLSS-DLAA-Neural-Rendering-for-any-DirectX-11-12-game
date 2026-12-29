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
        {"another resolution is noticed on its second picture, views taking turns are none", [] {
            SceneSize size;
            CHECK(!size.Changed(0, 0) && !size.Changed(1600, 900) && !size.Changed(1600, 900));
            for (int i = 0; i < 20; ++i) CHECK(!size.Changed(320, 180) && !size.Changed(1600, 900));
            CHECK(!size.Changed(1920, 1080) && size.Changed(1920, 1080) && !size.Changed(1920, 1080));
        }},
        {"another resolution: the frame is looked at again at once, however long the last look holds", [] {
            Schedule schedule;
            TemporalPasses passes;
            RouteOne route;
            route.shader = 7;
            uint64_t frame = 1;
            for (int windows = 0; windows < 4; ++frame) // three alike: 1800 frames apart from now on
                if (schedule.Trace(frame); schedule.WindowEnded(frame)) { schedule.Verdict(5); ++windows; }
            for (int i = 0; i < 100; ++i) CHECK(!schedule.Trace(++frame));
            LookAnew(passes, schedule, route, frame, 3);
            CHECK(!schedule.Trace(frame + 2) && schedule.Trace(frame + 3) && schedule.Trace(frame + 6) && !schedule.Trace(frame + 7));
        }},
        {"a way that never met its pass has the frame looked at again", [] {
            RouteLedger ledger;
            RouteOne route;
            route.allowed = true;
            route.most = Way::StandIn;
            route.shader = 7;
            CHECK(ledger.Settle(ledger.Decide({}, route, 1), Way::None, route));
            uint32_t asked = 0;
            for (uint64_t f = 1; f <= 8; ++f) {
                RouteFrame missed;
                missed.way = Way::StandIn;
                missed.held = true;
                ledger.EndFrame(f, missed);
                asked += ledger.AskRecheck();
            }
            CHECK(asked == 1);
        }},
        {"a pass met on every second picture only has the frame looked at again", [] { // new pictures, one where an old one was
            RouteLedger ledger;
            RouteOne route;
            route.allowed = true;
            route.most = Way::StandIn;
            route.shader = 7;
            CHECK(ledger.Settle(ledger.Decide({}, route, 1), Way::None, route));
            uint32_t asked = 0;
            for (uint64_t f = 1; f <= 40 && !asked; ++f) {
                RouteFrame done;
                done.way = Way::StandIn;
                done.held = true;
                done.written = done.delivered = f % 2;
                ledger.EndFrame(f, done);
                asked += ledger.AskRecheck();
                if (asked) CHECK(f <= 16 && ledger.Decide({}, route, f).way == Way::Under);
            }
            CHECK(asked == 1);
        }},
        {"a camera with another picture's shift is told apart and counted", [] {
            RouteLedger ledger;
            const double now[2] = {0.25, -0.375}, before[2] = {-0.25, 0.125}, rounded[2] = {0.2502, -0.3751};
            CHECK(!ledger.MotionCamera(now, now) && !ledger.MotionCamera(now, rounded));
            CHECK(ledger.MotionCamera(now, before));
        }},
    });
}
