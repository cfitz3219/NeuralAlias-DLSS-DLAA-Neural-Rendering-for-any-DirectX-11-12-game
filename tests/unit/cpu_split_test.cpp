// What our hooks cost and how often a game binds what is bound already: the arithmetic behind two log lines
// (dx12_cpu_split, native11_cpu_frame_split). A wrong count here would send the next repair to the wrong place.
#include "test_support.hpp"
#include "host_dx12/native11/bind_repeats.hpp"
#include "host_dx12/observe/cpu_split.hpp"

#include <thread>
#include <vector>

using namespace na::observe::cpu_split;
using na::native11::BindRepeats;

namespace {
void work(uint64_t ticks) { const uint64_t from = na::sampling::Ticks(); while (na::sampling::Ticks() - from < ticks) {} }
void reset()
{
    t_mine.HandOver();
    for (auto& t : g_totals) { t.calls = 0; t.ticks = 0; }
}
uint64_t calls(Kind k) { return g_totals[uint32_t(k)].calls.load(); }
uint64_t ticks(Kind k) { return g_totals[uint32_t(k)].ticks.load(); }
} // namespace

int main() {
    return test::run({
        {"a picture that is not measured leaves nothing, nor does our own work", [] {
            reset();
            g_measured = false;
            for (int i = 0; i < 1000; ++i) { CallTimer t(Kind::Draws, true); CHECK(!t.Timed()); }
            g_measured = true;
            for (int i = 0; i < 1000; ++i) { CallTimer t(Kind::Maps, false); CHECK(!t.Timed()); }
            t_mine.HandOver();
            CHECK(calls(Kind::Draws) == 0 && calls(Kind::Maps) == 0);
        }},
        {"every call is counted, and a few stand for the time of all", [] {
            reset();
            g_measured = true;
            constexpr int n = 40000;
            int timed = 0;
            for (int i = 0; i < n; ++i) { CallTimer t(Kind::Draws, true); timed += t.Timed(); if (t.Timed()) work(2000); }
            t_mine.HandOver();
            CHECK(calls(Kind::Draws) == n);
            CHECK(timed > n / 16 * 9 / 10 && timed < n / 16 * 11 / 10);
            CHECK(ticks(Kind::Draws) >= uint64_t(timed) * 2000 * 16);
        }},
        {"the driver's part is not ours", [] {
            reset();
            g_measured = true;
            const uint64_t from = na::sampling::Ticks();
            { CallTimer t(Kind::Submits, true); CHECK(t.Timed()); work(20000); { DriverPart d(t); work(4000000); } }
            const uint64_t all = na::sampling::Ticks() - from; // whatever the machine did in between
            CHECK(calls(Kind::Submits) == 1); // handed over at once
            CHECK(ticks(Kind::Submits) >= 20000 && ticks(Kind::Submits) <= all - 4000000);
        }},
        {"threads add up", [] {
            reset();
            g_measured = true;
            std::vector<std::thread> all;
            for (int i = 0; i < 4; ++i) all.emplace_back([] { for (int k = 0; k < 5000; ++k) { CallTimer t(Kind::Barriers, true); } t_mine.HandOver(); });
            for (auto& t : all) t.join();
            CHECK(calls(Kind::Barriers) == 20000);
        }},
        {"a texture bound again in its place is a repeat, elsewhere or in the next picture it is not", [] {
            static BindRepeats r;
            static int a, b; // as long-lived as what remembers their addresses
            int* first[] = {&a, &b, nullptr};
            auto c = r.Views(1, 0, 4, 3, first);
            CHECK(c.asked == 2 && c.same == 0);
            c = r.Views(1, 0, 4, 3, first);
            CHECK(c.asked == 2 && c.same == 2);
            c = r.Views(1, 1, 4, 3, first); // another stage
            CHECK(c.asked == 2 && c.same == 0);
            int* swapped[] = {&b, &b};
            c = r.Views(1, 0, 4, 2, swapped);
            CHECK(c.asked == 2 && c.same == 1);
            c = r.Views(2, 0, 4, 2, swapped); // the next picture
            CHECK(c.asked == 2 && c.same == 0);
            c = r.Views(2, 0, 127, 5, swapped); // past the last place: cut off there
            CHECK(c.asked == 1);
            c = r.Views(2, 0, 4, 2, static_cast<int* const*>(nullptr));
            CHECK(c.asked == 0);
        }},
        {"targets and depth states", [] {
            static BindRepeats r;
            static int a, b, d;
            int* one[] = {&a};
            int* two[] = {&a, &b};
            CHECK(!r.Targets(1, 1, one, &d));
            CHECK(r.Targets(1, 1, one, &d));
            CHECK(!r.Targets(1, 2, two, &d));
            CHECK(!r.Targets(1, 2, two, nullptr));
            CHECK(!r.Targets(2, 2, two, nullptr));
            CHECK(!r.DepthState(2, nullptr)); // the default state is a state
            CHECK(r.DepthState(2, nullptr));
            CHECK(!r.DepthState(2, &d));
        }},
    });
}
