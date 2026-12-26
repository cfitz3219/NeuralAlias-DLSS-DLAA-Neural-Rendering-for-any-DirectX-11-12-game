// How often DLSS's history restarts and why (core/referee_restarts.hpp), on stand-ins for kinds of game not run yet.
#include "test_support.hpp"
#include "core/referee_restarts.hpp"
#include "core/referee_belief.hpp"

#include <cstring>

using namespace na::referee;

namespace {
// `per_window` restarts of one cause spread over each of `windows` ten-second windows.
uint64_t Run(RestartLedger& l, uint64_t now, unsigned windows, unsigned per_window, RestartWhy why)
{
    for (unsigned w = 0; w < windows; ++w) {
        for (unsigned i = 0; i < per_window; ++i) l.Note(why, now + (RestartLedger::kWindowMs * i) / (per_window ? per_window : 1));
        now += RestartLedger::kWindowMs;
        l.Tick(now);
    }
    return now;
}
} // namespace

int main() { return test::run({
    {"an ordinary game: a cut now and then is no storm", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        now = Run(l, now, 12, 1, RestartWhy::SceneCut); // six a minute
        CHECK(!l.Storm());
        CHECK(l.Last().total == 1 && l.Last().lead == RestartWhy::SceneCut);
        CHECK(l.Last().per_minute > 5.f && l.Last().per_minute < 7.f);
        CHECK(l.Total() == 12);
    }},
    {"dynamic resolution: the render size changes every second, the storm is raised and names the cause", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        now = Run(l, now, 1, 10, RestartWhy::Extent);
        CHECK(!l.Storm()); // one busy window is not yet a storm
        now = Run(l, now, 1, 10, RestartWhy::Extent);
        CHECK(l.Storm() && l.StormChanged());
        CHECK(l.StormLead() == RestartWhy::Extent);
        char line[512];
        l.Format(line, sizeof line);
        CHECK(std::strstr(line, "storm=1") && std::strstr(line, "lead=extent") && std::strstr(line, "dynamic resolution"));
        now = Run(l, now, 1, 10, RestartWhy::Extent);
        CHECK(l.Storm() && !l.StormChanged()); // said once, not every window
    }},
    {"two views taking turns: the leading cause is the one with most restarts", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        for (unsigned w = 0; w < 3; ++w) {
            for (unsigned i = 0; i < 40; ++i) l.Note(RestartWhy::SceneCut, now + i * 200);
            for (unsigned i = 0; i < 3; ++i) l.Note(RestartWhy::NoPair, now + i * 2000);
            now += RestartLedger::kWindowMs;
            l.Tick(now);
        }
        CHECK(l.Storm() && l.StormLead() == RestartWhy::SceneCut);
        CHECK(l.Last().by[unsigned(RestartWhy::SceneCut)] == 40 && l.Last().by[unsigned(RestartWhy::NoPair)] == 3);
    }},
    {"a storm ends only after three calm windows, and a middling window moves nothing", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        now = Run(l, now, 2, 8, RestartWhy::Gap);
        CHECK(l.Storm());
        now = Run(l, now, 2, 0, RestartWhy::Gap);
        CHECK(l.Storm()); // two calm windows: still said
        now = Run(l, now, 1, 3, RestartWhy::Gap); // 18 a minute: in between
        CHECK(l.Storm());
        now = Run(l, now, 2, 1, RestartWhy::Gap);
        CHECK(l.Storm()); // the calm run started again after the middling window
        now = Run(l, now, 1, 1, RestartWhy::Gap);
        CHECK(!l.Storm() && l.StormChanged());
        CHECK(l.StormLead() == RestartWhy::Unsaid);
    }},
    {"menus opened and closed: a burst in one window raises nothing", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        now = Run(l, now, 3, 0, RestartWhy::Resume);
        now = Run(l, now, 1, 9, RestartWhy::Resume); // the player flips a menu nine times in ten seconds
        now = Run(l, now, 3, 0, RestartWhy::Resume);
        CHECK(!l.Storm());
        now = Run(l, now, 1, 9, RestartWhy::Resume);
        now = Run(l, now, 1, 0, RestartWhy::Resume);
        now = Run(l, now, 1, 9, RestartWhy::Resume);
        CHECK(!l.Storm()); // busy windows that are not in a row
    }},
    {"a long pause is not a calm window: the verdict stays, the count starts again", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        now = Run(l, now, 2, 10, RestartWhy::Extent);
        CHECK(l.Storm());
        const uint32_t windows = l.Windows();
        for (unsigned i = 0; i < 4; ++i) { // the Referee hears nothing for five minutes, four times
            now += 300000;
            CHECK(!l.Tick(now));
        }
        CHECK(l.Storm() && l.Windows() == windows);
        now = Run(l, now, 2, 0, RestartWhy::Extent);
        l.Note(RestartWhy::Resume, now + 1000);
        now += 300000;
        CHECK(!l.Tick(now) && l.Storm()); // neither the partial window nor the pause counts as calm
        now = Run(l, now, 3, 0, RestartWhy::Extent); // then the game really is calm
        CHECK(!l.Storm());
    }},
    {"a cause the route did not say is counted as unsaid, never lost", [] {
        RestartLedger l;
        uint64_t now = 1000;
        l.Tick(now);
        l.Note(RestartWhy(200), now + 10);
        l.Note(RestartWhy::Unsaid, now + 20);
        l.Tick(now + RestartLedger::kWindowMs);
        CHECK(l.Last().total == 2 && l.Last().by[0] == 2);
        CHECK(std::strcmp(RestartName(RestartWhy(200)), "unsaid") == 0);
    }},
    {"the notice board: other parts read the storm, and the Referee switched off clears it", [] {
        belief::Clear();
        CHECK(belief::RestartsPerMinute() < 0.f && belief::RestartStorm() == RestartWhy::Unsaid && !belief::InRestartStorm());
        belief::PublishRestarts(42.f, true, RestartWhy::Extent);
        CHECK(belief::RestartsPerMinute() == 42.f && belief::InRestartStorm() && belief::RestartStorm() == RestartWhy::Extent);
        belief::PublishRestarts(3.f, false, RestartWhy::SceneCut);
        CHECK(!belief::InRestartStorm() && belief::RestartStorm() == RestartWhy::Unsaid);
        belief::PublishRestarts(42.f, true, RestartWhy::Gap);
        belief::Clear();
        CHECK(belief::RestartsPerMinute() < 0.f && !belief::InRestartStorm());
    }},
}); }
