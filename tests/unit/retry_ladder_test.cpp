#include "core/retry_ladder.hpp"
#include "test_support.hpp"

using na::retry::Ladder;

int main() { return test::run({
    {"a failure is tried again after 5 s, then 15 s, then 60 s, then it stays down", [] {
        Ladder l;
        bool retried = true;
        CHECK(l.MayRun(0, &retried) && !retried);
        l.Fail(1000);
        CHECK(!l.MayRun(1000) && !l.MayRun(5999) && l.WaitLeftMs(2000) == 4000 && !l.GaveUp());
        CHECK(l.MayRun(6000, &retried) && retried && l.retries == 1);
        l.Fail(6000);
        CHECK(!l.MayRun(20999) && l.MayRun(21000));
        l.Fail(21000);
        CHECK(!l.MayRun(80999) && l.MayRun(81000));
        l.Fail(81000);
        CHECK(l.GaveUp() && !l.MayRun(81000 + 3600000) && l.WaitLeftMs(90000) == 0);
    }},
    {"a good stretch forgives earlier failures; fewer good frames do not", [] {
        Ladder l;
        l.Fail(0);
        CHECK(l.MayRun(5000));
        for (uint32_t i = 0; i < Ladder::kGoodFrames - 1; ++i) l.Good();
        CHECK(l.failures == 1);
        l.Good();
        CHECK(l.failures == 0);
        l.Fail(100000);
        CHECK(!l.MayRun(104999) && l.MayRun(105000)); // the first wait again
    }},
    {"the player's own action clears it at once", [] {
        Ladder l;
        for (int i = 0; i < 4; ++i) { l.Fail(0); }
        CHECK(l.GaveUp());
        l.Reset();
        CHECK(l.MayRun(1) && !l.GaveUp() && l.failures == 0);
    }},
}); }
