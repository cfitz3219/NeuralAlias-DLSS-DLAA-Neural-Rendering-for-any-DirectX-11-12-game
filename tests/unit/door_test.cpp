#include "core/door.hpp"
#include "test_support.hpp"

using na::door::Door;

int main() { return test::run({
    {"a shut door opens after the ladder's wait and says so once", [] {
        Door d;
        bool again = true;
        CHECK(d.MayRun(0, 0, &again) && !again);
        d.Fail(1000);
        CHECK(d.Shut() && !d.MayRun(5999) && d.MayRun(6000, 0, &again) && again);
        CHECK(d.MayRun(6001, 0, &again) && !again && d.Tries() == 1);
    }},
    {"five failures in a row and it stays shut, until the player's switch", [] {
        Door d;
        uint64_t t = 0;
        for (int i = 0; i < 6; ++i) { d.Fail(t); t += 900000; if (i < 5) CHECK(d.MayRun(t)); }
        CHECK(d.GaveUp() && !d.MayRun(t + 3600000));
        na::door::OpenAll();
        CHECK(d.MayRun(t + 3600000) && !d.GaveUp() && d.Failures() == 0);
        d.Fail(t);
        CHECK(!d.MayRun(t + 1000) && d.MayRun(t + 5000)); // one switch opens it once, then the first wait again
    }},
    {"another size is not held back by this one's failure, but cannot try at every frame", [] {
        Door d;
        d.Fail(10000, 1);
        CHECK(!d.MayRun(11000, 1) && !d.MayRun(10999, 2) && d.MayRun(11000, 2));
        uint64_t t = 11000;
        unsigned tries = 1;
        for (uint64_t frame = 0; frame < 4000; ++frame, t += 16) // a size that changes and fails at every frame, for a minute
            if (d.MayRun(t, 100 + frame)) { ++tries; d.Fail(t, 100 + frame); }
        CHECK(tries <= Door::kOtherAsks + na::retry::Ladder::kTries);
    }},
    {"a set-up is tried once and shut until it says that it worked", [] {
        Door d;
        CHECK(d.Try(0) && !d.Try(16) && !d.Try(4999) && d.Try(5000) && !d.Try(5016));
        d.Open();
        CHECK(!d.Shut() && d.Failures() == 0);
    }},
    {"a switch in the first second after a failure is kept, not lost", [] {
        Door d;
        d.Fail(1000);
        na::door::OpenAll();
        CHECK(!d.MayRun(1500) && d.MayRun(2000));
    }},
    {"a switch made before the failure does not count for it", [] {
        Door d;
        na::door::OpenAll();
        d.Fail(1000);
        CHECK(!d.MayRun(2500));
    }},
}); }
