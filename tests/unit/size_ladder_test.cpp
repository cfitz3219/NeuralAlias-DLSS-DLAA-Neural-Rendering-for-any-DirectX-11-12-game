// The ways of telling a smaller size take turns, once each, inside one budget of rebuilds.
#include "test_support.hpp"
#include "host_dx12/native_present/size_ladder.hpp"
using namespace na::native_present::ladder;
namespace {
constexpr Place kFull{1, 10, true}, kWindow{1, 10, false};
}
int main()
{
    return test::run({
        {"a game that follows the display change keeps that way", [] {
            Ladder l;
            CHECK(l.Begin(kFull) == Way::Display);
            CHECK(l.Refused() == Next::Go);
            CHECK(l.Refused() == Next::Go);
            l.Followed();
            CHECK(l.Refused() == Next::Go); // its own business now
            CHECK(l.Begin(kFull) == Way::Display);
        }},
        {"the fourth refusal brings the staged answers, the eighth ends it, and nothing is tried again there", [] {
            Ladder l;
            l.Begin(kFull);
            for (int i = 0; i < 3; ++i) CHECK(l.Refused() == Next::Go);
            CHECK(l.Refused() == Next::Staged);
            CHECK(l.Now() == Way::Staged);
            for (int i = 0; i < 3; ++i) CHECK(l.Refused() == Next::Go);
            CHECK(l.Refused() == Next::End);
            CHECK(!l.Running());
            CHECK(l.Begin(kFull) == Way::None);
            CHECK(l.Refused() == Next::Go);
            CHECK(l.Begin(kWindow) == Way::Display); // another fullscreen state is another place
        }},
        {"a game that says nothing goes through both ways, and the way that worked comes first next time", [] {
            Ladder l;
            l.Begin(kFull);
            CHECK(l.Failed() == Next::Staged);
            l.Followed();
            CHECK(l.Begin(kFull) == Way::Staged);
            CHECK(l.Failed() == Next::End);
            CHECK(l.Begin(kFull) == Way::None);
        }},
        {"the budget counts both ways together", [] {
            Ladder l;
            l.Begin(kFull);
            for (int i = 0; i < 3; ++i) l.Refused();
            CHECK(l.Failed() == Next::Staged); // silent after three
            uint32_t more = 0;
            while (l.Refused() != Next::End) ++more;
            CHECK(more + 1 + 3 == kBudget);
        }},
        {"stopped by something else it has no verdict", [] {
            Ladder l;
            l.Begin(kFull);
            l.Refused();
            l.Stop();
            CHECK(l.Failed() == Next::Go);
            CHECK(l.Begin(kFull) == Way::Display);
            CHECK(l.Asks() == 0);
        }},
    });
}
