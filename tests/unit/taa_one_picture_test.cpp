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
        const bool last = dlaa && run.way >= Way::Cover; // before the pass, the game's TAA has the last word
        run.changes += f > 1 && last != shown;
        run.dlaa += dlaa;
        shown = last;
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
        {"a pass that writes its history and, in another format, the picture it shows: the shown one gets DLAA's", [] {
            for (const bool history_first : {true, false}) {
                TemporalPasses passes;
                FrameRecord rec;
                const auto s = [](uint64_t id, uint32_t format, uint32_t w = 1920, uint32_t h = 1080) { Surface x; x.id = id; x.w = w; x.h = h; x.format = format; return x; };
                for (uint64_t f = 1; f <= 12; ++f) {
                    const Surface now = s(20 + f % 2, 10), old = s(20 + (f + 1) % 2, 10), shown = s(30, 26);
                    rec.Begin(OpKind::Draw, 7, false);
                    rec.Vertices(3);
                    rec.Read(s(1, 26)); rec.Read(old);
                    rec.Write(history_first ? now : shown); rec.Write(history_first ? shown : now);
                    rec.Begin(OpKind::Draw, 8, false);
                    rec.Vertices(3);
                    rec.Read(shown); rec.Write(s(99, 28));
                    FrameFacts facts;
                    facts.frame = f; facts.scene_color = 1; facts.scene_depth = 2; facts.presented = 99; facts.scene_w = 1920; facts.scene_h = 1080;
                    passes.Frame(facts, rec);
                    rec.Clear();
                }
                PictureBook book;
                ShiftTracker::Report shift;
                shift.state = ShiftTracker::State::Proven;
                RouteOne r = RouteOneOf(passes, shift, book);
                CHECK(r.shader == 7 && r.check);
                book.Set(r.picture_key, {PictureAnswer::Kind::Same, 3, ""}, 12);
                r = RouteOneOf(passes, shift, book);
                CHECK(r.slots == 3 && r.shown == (history_first ? 1u : 0u));
                CHECK(r.SlotAt(0) == r.shown && r.SlotAt(1) == 1 - r.shown && r.SlotAt(2) == 2 && r.SlotAt(31) == 31);
            }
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
        {"one odd reading does not end the proof of a pattern of two samples, a change of pattern does", [] {
            std::vector<ShiftSample> s;
            for (uint64_t f = 1; f <= 80; ++f) s.push_back({f, f & 1 ? 0.25 : -0.25, f & 1 ? 0.25 : -0.25});
            bool learning = false;
            CHECK(!pattern::Judge(s, &learning));
            s.push_back({81, 0.1, -0.1});
            CHECK(pattern::Judge(s, &learning) && !pattern::Judge(s, &learning, true));
            for (uint64_t f = 82; f <= 120; ++f) {
                s.push_back({f, f & 1 ? 0.25 : -0.25, f & 1 ? 0.25 : -0.25});
                CHECK(!pattern::Judge(s, &learning, true));
            }
            // Readings that follow no pattern any more.
            for (uint64_t f = 121; f <= 180; ++f) s.push_back({f, 0.25 * double(f * f % 7) / 7, 0.1});
            CHECK(pattern::Judge(s, &learning, true));
        }},
        {"a shift lost again and again caps DLAA before the pass, where it is told the shift", [] {
            RouteLedger ledger;
            EngageAsk a;
            a.dlaa_on = a.shift_live = a.trace_running = a.dlaa_ready = true;
            RouteOne r;
            r.allowed = r.game_shifts = true; r.most = Way::Cover; r.shader = 7; r.outputs[0] = 9; r.output_count = 1;
            RouteOne lost = r;
            lost.allowed = false;
            uint64_t f = 1;
            for (int k = 0; k < 3; ++k) {
                for (int i = 0; i < 40; ++i) CHECK(ledger.Decide(a, r, f++).way == Way::Cover);
                CHECK(ledger.Decide(a, lost, f++).way == Way::None);
            }
            CHECK(ledger.Decide(a, r, f++).way == Way::Under);
            for (int i = 0; i < 118; ++i) CHECK(ledger.Decide(a, r, f++).way == Way::Under);
            f += 2;
            CHECK(ledger.Decide(a, r, f).way == Way::Cover);
        }},
        {"a refusal that cannot change is met once, not again and again", [] {
            RouteLedger ledger;
            EngageAsk a;
            a.dlaa_on = a.shift_live = a.trace_running = a.dlaa_ready = true;
            RouteOne r;
            r.allowed = r.game_shifts = true; r.most = Way::Cover; r.shader = 7; r.outputs[0] = 9; r.output_count = 1;
            Way was = Way::None;
            uint32_t without = 0;
            for (uint64_t f = 1; f < 40000; ++f) {
                const auto p = ledger.Decide(a, r, f);
                ledger.Settle(p, was, r);
                was = p.way;
                RouteFrame e;
                e.way = was; e.delivered = was == Way::Under; e.held = true;
                if (was == Way::Cover) { ++without; ledger.Refused(f, RouteLedger::kPartOfResource); }
                ledger.EndFrame(f, e);
            }
            CHECK(without == 1);
            r.outputs[0] = 10; // other pictures: a fresh look
            CHECK(ledger.Decide(a, r, 40001).way == Way::Cover);
        }},
        {"a camera with another picture's shift is told apart and counted", [] {
            RouteLedger ledger;
            const double now[2] = {0.25, -0.375}, before[2] = {-0.25, 0.125}, rounded[2] = {0.2502, -0.3751};
            CHECK(!ledger.MotionCamera(now, now) && !ledger.MotionCamera(now, rounded));
            CHECK(ledger.MotionCamera(now, before));
        }},
        {"the game's pass is drawn but its shift can't be read: its TAA is not taken for switched off", [] {
            RouteLedger ledger;
            RouteOne route;
            route.allowed = true; route.most = Way::Cover; route.shader = 7; route.output_count = 1; route.outputs[0] = 1;
            EngageAsk ask;
            ask.dlaa_on = ask.shift_live = ask.dlaa_ready = ask.trace_running = true;
            Way was = Way::None;
            uint64_t look = 0;
            int under = 0, back = 0;
            for (uint64_t f = 1; f <= 900; ++f) {
                const bool unread = f > 300 && f <= 600;
                ask.shift_quiet = f > 308 && f <= 600;
                ask.shift_live = !(f > 396 && f <= 600); // given up as unread
                const auto plan = ledger.Decide(ask, route, f);
                ledger.Settle(plan, was, route);
                was = plan.way;
                CHECK(was != Way::None); // none: DLAA would add a shift of its own to the game's
                RouteFrame r;
                r.way = was; r.held = true;
                if (unread && was >= Way::Cover) ledger.Refused(f, RouteLedger::kShiftUnread);
                else r.written = r.delivered = true;
                ledger.EndFrame(f, r);
                if (ledger.AskRecheck()) look = f + 5;
                if (f == look || f % 60 == 0) ledger.NewWindow(); // looks at the frame go on meanwhile
                under += unread && was == Way::Under;
                if (f > 600 && was == Way::Cover && !back) back = int(f) - 600;
            }
            CHECK(under > 200);
            CHECK(back >= 1 && back <= 2);
            // The same, and then the player does switch it off: read again and standing still, or its pass gone.
            for (const bool stands : {true, false}) {
                RouteLedger m;
                Way way = Way::None;
                EngageAsk e = ask;
                e.shift_live = true; e.shift_quiet = false;
                for (uint64_t f = 1; f <= 500; ++f) {
                    e.shift_quiet = f > 308; e.shift_live = f <= 396;
                    e.shift_stands = stands && f > 450;
                    RouteOne now = route;
                    if (!stands && f > 450) { now.shader = 0; now.most = Way::Under; }
                    const auto plan = m.Decide(e, now, f);
                    m.Settle(plan, way, now);
                    way = plan.way;
                    CHECK((way == Way::None) == (f > 450));
                    RouteFrame r;
                    r.way = way; r.held = true;
                    if (f > 300 && way >= Way::Cover) m.Refused(f, RouteLedger::kShiftUnread);
                    else r.written = r.delivered = true;
                    m.EndFrame(f, r);
                }
            }
        }},
    });
}
