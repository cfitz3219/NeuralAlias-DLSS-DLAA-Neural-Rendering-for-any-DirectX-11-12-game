#include "core/stall_watch.hpp"
#include "test_support.hpp"

#include <atomic>
#include <cstring>
#include <thread>

using namespace na::stall;

int main() { return test::run({
    {"a quick Present reports nothing; a slow one names its slowest step", [] {
        Report r;
        Enter("present", 1000);
        { Step a("first", 1000); a.End(1010); }
        CHECK(!Leave(r, 1100));
        Enter("present", 2000);
        { Step a("short step", 2000); a.End(2040); }
        { Step b("long step", 2040); b.End(2400); }
        { Step c("another short step", 2400); c.End(2410); }
        CHECK(Leave(r, 2420));
        CHECK(r.total_ms == 420 && r.slowest_ms == 360 && std::strcmp(r.slowest, "long step") == 0);
    }},
    {"a hitch of our own is reported from 100 ms, a game's slow picture only from 250", [] {
        Report r;
        Enter("present", 3000);
        { Step a("ours", 3000); a.End(3000 + kSlowStepMs); }
        CHECK(Leave(r, 3000 + kSlowStepMs) && std::strcmp(r.slowest, "ours") == 0);
        Enter("present", 4000);
        { Step a("ours", 4000); a.End(4000 + kSlowStepMs - 1); }
        CHECK(!Leave(r, 4000 + kSlowMs - 1));
    }},
    {"of a step inside another the one that took the time is named", [] {
        Report r;
        Enter("present", 6000);
        {
            Step around("hand-over", 6000);
            { Step a("making pictures", 6010); a.End(6300); }
            { Step b("waiting for a lock", 6300); b.End(6310); }
            around.End(6330);
        }
        { Step c("menu", 6330); c.End(6370); }
        CHECK(Leave(r, 6370));
        CHECK(std::strcmp(r.slowest, "making pictures") == 0 && r.slowest_ms == 290);
        Enter("present", 7000);
        {
            Step around("hand-over", 7000);
            { Step a("making pictures", 7010); a.End(7050); }
            around.End(7200);
        }
        CHECK(Leave(r, 7200)); // under 250 in all, but one step of ours of 200
        CHECK(std::strcmp(r.slowest, "hand-over") == 0 && r.slowest_ms == 160);
    }},
    {"a slow Present with no named step says so", [] {
        Report r;
        Enter("present", 5000);
        CHECK(Leave(r, 5000 + kSlowMs));
        CHECK(r.slowest_ms == 0 && std::strstr(r.slowest, "no named step") != nullptr);
    }},
    {"a Present still inside is seen from another thread, once, with the step in progress", [] {
        Report r;
        CHECK(!Peek(r, 9000)); // nothing in progress
        Enter("present", 10000);
        Step waiting("waiting for a free picture", 10100);
        Report seen;
        bool first = false, again = true, early = true;
        std::thread watcher([&] {
            early = Peek(seen, 10000 + kFrozenMs - 1);
            first = Peek(seen, 10000 + kFrozenMs + 500);
            Report other;
            again = Peek(other, 10000 + kFrozenMs + 900);
        });
        watcher.join();
        CHECK(!early && first && !again);
        CHECK(std::strcmp(seen.where, "present") == 0);
        CHECK(seen.total_ms == kFrozenMs + 500 && seen.slowest_ms == kFrozenMs + 400 &&
              std::strcmp(seen.slowest, "waiting for a free picture") == 0);
        waiting.End(13000);
        CHECK(Leave(r, 13000) && r.total_ms == 3000 && std::strcmp(r.slowest, "waiting for a free picture") == 0);
        CHECK(!Peek(r, 20000)); // returned: nothing to see
        // The next frozen Present is reported again.
        Enter("present", 30000);
        CHECK(Peek(r, 30000 + kFrozenMs));
        CHECK(Leave(r, 30000 + kFrozenMs));
    }},
    {"steps named on another thread, or outside a Present, are ignored", [] {
        Report r;
        { Step outside("outside", 100); outside.End(9000); }
        Enter("present", 40000);
        std::thread worker([] { Step w("worker step", 40000); w.End(49000); });
        worker.join();
        CHECK(Leave(r, 40300) && r.slowest_ms == 0);
    }},
    {"a Present re-entered from inside ours is one Present; nested steps restore the outer one", [] {
        Report r;
        Enter("present", 50000);
        Step outer("outer", 50000);
        Enter("present", 50010);
        { Step inner("inner", 50010); inner.End(50020); }
        CHECK(!Leave(r, 50030));
        // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage): Enter gave this thread its slot
        CHECK(std::strcmp(Mine().slot->step.load(), "outer") == 0);
        outer.End(50400);
        CHECK(Leave(r, 50400) && std::strcmp(r.slowest, "outer") == 0 && r.slowest_ms == 390); // its own time, without the inner 10
    }},
    {"a stay is held from the given time on, until it returns", [] {
        Enter("present", 70000);
        CHECK(!Held(1000, 70999) && Held(1000, 71000));
        Report r;
        Leave(r, 71000);
        CHECK(!Held(1000, 72000));
    }},
    {"two threads held at once are each reported, by their own entry point", [] {
        std::atomic<int> stage{0};
        std::thread submitter([&] {
            Enter("submit", 60000);
            Step s("waiting for NVIDIA", 60000);
            stage = 1;
            while (stage.load() != 2) std::this_thread::yield();
            s.End(64000);
            Report r;
            CHECK(Leave(r, 64000) && std::strcmp(r.where, "submit") == 0);
        });
        while (stage.load() != 1) std::this_thread::yield();
        Enter("present", 60500);
        std::thread watcher([] {
            Report a, b, c;
            CHECK(Peek(a, 63000) && Peek(b, 63000) && !Peek(c, 63000));
            CHECK(std::strcmp(a.where, b.where) != 0);
            const Report& submit = std::strcmp(a.where, "submit") == 0 ? a : b;
            CHECK(std::strcmp(submit.slowest, "waiting for NVIDIA") == 0 && submit.total_ms == 3000);
        });
        watcher.join();
        stage = 2;
        submitter.join();
        Report r;
        CHECK(Leave(r, 63500) && std::strcmp(r.where, "present") == 0);
    }},
}); }
