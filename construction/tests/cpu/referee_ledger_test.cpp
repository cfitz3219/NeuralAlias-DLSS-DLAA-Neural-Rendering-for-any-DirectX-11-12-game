// The Referee's ledger (core/referee_ledger.hpp): one clock, every automatic change to the picture counted,
// experiments that run at the same time named. Watching only.
#include "test_support.hpp"
#include "core/referee_ledger.hpp"

#include <cstring>

using namespace na::referee;

int main() { return test::run({
    {"a value that stays is no change; the first value seen is no change", [] {
        Ledger l;
        for (uint64_t t = 0; t < 5; ++t) l.State(Control::JitterAmount, 1, 3, false, 1000 + t * 16);
        CHECK(l.Of(Control::JitterAmount, 1).changes == 0);
        CHECK(l.Overlaps() == 0 && l.MostAtOnce() == 0);
        CHECK(!l.SummaryDue(5000));
    }},
    {"changes are counted, and a second one inside the calm time counts as rapid", [] {
        Ledger l;
        l.State(Control::DepthCopy, 0, 0, false, 1000);
        l.State(Control::DepthCopy, 0, 1, false, 2000);  // first change
        l.State(Control::DepthCopy, 0, 0, false, 2050);  // 50 ms later: rapid
        l.State(Control::DepthCopy, 0, 1, false, 2050 + Ledger::kCalmMs); // exactly the calm time later: not rapid
        CHECK(l.Of(Control::DepthCopy, 0).changes == 3);
        CHECK(l.Of(Control::DepthCopy, 0).rapid == 1);
        CHECK(l.Of(Control::DepthCopy, 1).changes == 0); // the other API's lane is its own
    }},
    {"two experiments at once are one overlap, named by pair, whichever began first", [] {
        Ledger l;
        l.State(Control::JitterAmount, 0, 3, true, 1000);
        l.State(Control::JitterAmount, 0, 3, true, 1100); // still the same experiment
        l.State(Control::WorldRoute, 0, 1, true, 1200);
        CHECK(l.Overlaps() == 1 && l.MostAtOnce() == 2);
        CHECK(l.Overlap(Control::WorldRoute, 0, Control::JitterAmount, 0) == 1);
        CHECK(l.Overlap(Control::JitterAmount, 0, Control::WorldRoute, 0) == 1);
        l.State(Control::JitterAmount, 0, 3, false, 3000);
        l.State(Control::WorldRoute, 0, 1, false, 3200);
        CHECK(l.Of(Control::JitterAmount, 0).trials == 1 && l.Of(Control::JitterAmount, 0).trial_ms == 2000);
        CHECK(l.Of(Control::WorldRoute, 0).trial_ms == 2000);
        l.State(Control::HudSplit, 0, 7, true, 4000); // one after the other is no overlap
        CHECK(l.Overlaps() == 1);
    }},
    {"a third experiment joining two counts against both", [] {
        Ledger l;
        l.State(Control::JitterAmount, 1, 0, true, 10);
        l.State(Control::CoverageMove, 1, 0, true, 20);
        l.State(Control::HudSplit, 1, 0, true, 30);
        CHECK(l.Overlaps() == 3 && l.MostAtOnce() == 3);
    }},
    {"a control that changes while another decider is experimenting is marked", [] {
        Ledger l;
        l.State(Control::ObjectReplay, 1, 0, false, 100);
        l.State(Control::JitterAmount, 1, 3, true, 200);
        l.State(Control::ObjectReplay, 1, 1, false, 300); // changes under the jitter trial
        CHECK(l.Of(Control::ObjectReplay, 1).during_other == 1);
        l.State(Control::JitterAmount, 1, 2, true, 400);  // the experimenter's own change is its own
        CHECK(l.Of(Control::JitterAmount, 1).changes == 1 && l.Of(Control::JitterAmount, 1).during_other == 0);
        l.State(Control::JitterAmount, 1, 2, false, 500);
        l.State(Control::ObjectReplay, 1, 0, false, 600);
        CHECK(l.Of(Control::ObjectReplay, 1).during_other == 1);
    }},
    {"refusals are counted without a change", [] {
        Ledger l;
        l.Refused(Control::DepthCopy, 0);
        l.Refused(Control::DepthCopy, 0);
        CHECK(l.Of(Control::DepthCopy, 0).refused == 2 && l.Of(Control::DepthCopy, 0).changes == 0);
    }},
    {"the summary comes only after something happened, at most once per interval, and names what happened", [] {
        Ledger l;
        l.Tick(1000);
        l.State(Control::WorldRoute, 0, 0, false, 1000);
        CHECK(!l.SummaryDue(1000));
        l.State(Control::WorldRoute, 0, 2, true, 1500);
        l.State(Control::DepthCopy, 0, 1, true, 1600);
        CHECK(l.SummaryDue(1700));
        CHECK(!l.SummaryDue(1800));
        l.State(Control::WorldRoute, 0, 0, true, 1900);
        CHECK(!l.SummaryDue(2000));                       // too soon
        CHECK(l.SummaryDue(1700 + Ledger::kSummaryMs));
        CHECK(!l.SummaryDue(1700 + 3 * Ledger::kSummaryMs)); // nothing new
        char text[1024];
        l.Tick(2000);
        const size_t n = l.Format(text, sizeof text);
        CHECK(n == std::strlen(text));
        CHECK(std::strstr(text, "frames=2 experiments_at_once_most=2 overlaps=1"));
        CHECK(std::strstr(text, "overlap{world_route.dx11+depth_copy.dx11=1}"));
        CHECK(std::strstr(text, "world_route.dx11{changes=2 rapid=1 during_other=1 trials=1"));
        char tiny[16];
        CHECK(l.Format(tiny, sizeof tiny) < sizeof tiny && std::strlen(tiny) < sizeof tiny); // never past the end
    }},
    {"code both APIs share has its own lane and name", [] {
        Ledger l;
        l.State(Control::FrameGen, kLaneShared, 1, false, 10);
        l.State(Control::FrameGen, kLaneShared, 0, false, 20);
        l.State(Control::StageRecovery, kLaneShared, 2, true, 30);
        l.State(Control::StartRetry, 1, 1, true, 40);
        CHECK(l.Of(Control::FrameGen, kLaneShared).changes == 1 && l.Of(Control::FrameGen, 0).changes == 0);
        char text[1024];
        l.Format(text, sizeof text);
        CHECK(std::strstr(text, "frame_gen.shared{changes=1"));
        CHECK(std::strstr(text, "overlap{stage_recovery.shared+start_retry.dx12=1}"));
    }},
    {"out-of-range controls and lanes are ignored", [] {
        Ledger l;
        l.State(Control::Count, 0, 1, true, 10);
        l.State(Control::JitterAmount, kLanes, 1, true, 10);
        l.Refused(Control::Count, 0);
        CHECK(l.Overlaps() == 0 && l.MostAtOnce() == 0);
    }},
}); }
