// The one account of the history starting over (core/history_line.hpp).
#include "test_support.hpp"
#include "core/history_line.hpp"

using na::history::Line;
using na::history::Reader;
using Why = na::referee::RestartWhy;

int main() { return test::run({
    {"every reader hears of a restart exactly once", [] {
        Line line;
        Reader a, b;
        CHECK(!line.Due(a, 1, 5));
        line.Say(1, 6, Why::SceneCut);
        Why why{};
        CHECK(line.Due(a, 1, 6, &why) && why == Why::SceneCut);
        CHECK(!line.Due(a, 1, 6) && !line.Due(a, 1, 7));
        CHECK(line.Due(b, 1, 9));
        CHECK(!line.Due(b, 1, 10));
    }},
    {"a picture that was never used does not take its restart with it", [] {
        Line line;
        Reader r;
        line.Say(1, 10, Why::Gap); // picture 10's inputs were replaced by picture 11's, which did not start over
        CHECK(line.Due(r, 1, 11));
        CHECK(!line.Due(r, 1, 12));
    }},
    {"the picture before a restart does not start over", [] {
        Line line;
        Reader r;
        line.Say(1, 21, Why::SceneCut); // the game drew picture 21 before it showed 20
        CHECK(!line.Due(r, 1, 20));
        CHECK(line.Due(r, 1, 21));
        CHECK(!line.Due(r, 1, 22));
    }},
    {"a count that began again, or another API's, is heard", [] {
        Line line;
        Reader r;
        line.Say(1, 5000, Why::Size);
        CHECK(line.Due(r, 1, 3));
        line.Say(2, 4, Why::Size);
        CHECK(line.Due(r, 1, 3));
        CHECK(!line.Due(r, 1, 4));
    }},
    {"a reader that was away for long starts over once", [] {
        Line line;
        Reader r;
        for (uint64_t p = 1; p <= 100; ++p) line.Say(1, p, Why::Gap);
        CHECK(line.Due(r, 1, 100));
        CHECK(r.read == line.Last());
        CHECK(!line.Due(r, 1, 101));
        // Away again, and the newest restart is the next picture's: the forgotten ones count now, that one with its picture.
        for (uint64_t p = 101; p <= 140; ++p) line.Say(1, p, Why::Gap);
        CHECK(line.Due(r, 1, 139));
        CHECK(line.Due(r, 1, 140));
        CHECK(!line.Due(r, 1, 141));
    }},
}); }
