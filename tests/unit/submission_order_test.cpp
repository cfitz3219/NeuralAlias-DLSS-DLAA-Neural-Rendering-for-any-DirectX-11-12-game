// The order of a queue's submissions against the runtime's own lock (core/submission_order.hpp).
#include "test_support.hpp"
#include "core/submission_order.hpp"
#include <atomic>
#include <future>
#include <thread>

using na::SubmissionOrder;
using namespace std::chrono_literals;

namespace {
// Two threads, as in the freeze. The game's thread takes our order and then needs the runtime's lock; the runtime's own thread
// has that lock and calls back. True when both came through within a second.
bool BothComeThrough(bool nested_known, SubmissionOrder::Entry& inner)
{
    auto order = std::make_shared<SubmissionOrder>();
    auto runtime = std::make_shared<std::timed_mutex>();
    auto have_order = std::make_shared<std::promise<void>>();
    auto have_runtime = std::make_shared<std::promise<void>>();
    std::packaged_task<bool()> game([=] {
        const bool held = order->Enter(false) == SubmissionOrder::Entry::Held;
        have_order->set_value();
        have_runtime->get_future().wait();
        const bool went_on = runtime->try_lock_for(1s);
        if (went_on) runtime->unlock();
        if (held) order->Leave();
        return went_on;
    });
    std::packaged_task<SubmissionOrder::Entry()> callback([=] {
        runtime->lock();
        have_runtime->set_value();
        have_order->get_future().wait();
        const auto entry = order->Enter(nested_known);
        if (entry == SubmissionOrder::Entry::Held) order->Leave();
        runtime->unlock();
        return entry;
    });
    auto went_on = game.get_future();
    auto entry = callback.get_future();
    std::thread a(std::move(game)), b(std::move(callback));
    a.join();
    b.join();
    inner = entry.get();
    return went_on.get();
}
} // namespace

int main()
{
    return test::run({
        {"a callback from inside a submission never waits for the order", [] {
            SubmissionOrder::Entry inner{};
            const auto from = std::chrono::steady_clock::now();
            CHECK(BothComeThrough(true, inner));
            CHECK(inner == SubmissionOrder::Entry::Nested);
            CHECK(std::chrono::steady_clock::now() - from < 200ms);
        }},
        {"one nobody knew of waits a moment and goes on", [] {
            SubmissionOrder::Entry inner{};
            CHECK(BothComeThrough(false, inner));
            CHECK(inner == SubmissionOrder::Entry::Late);
        }},
        {"two threads on one queue go one after the other", [] {
            SubmissionOrder order;
            std::atomic<int> inside{0}, together{0}, late{0};
            const auto work = [&] {
                for (int i = 0; i < 2000; ++i) {
                    const bool held = order.Enter(false, 10s) == SubmissionOrder::Entry::Held;
                    late += !held;
                    if (++inside > 1) ++together;
                    --inside;
                    if (held) order.Leave();
                }
            };
            std::thread a(work), b(work);
            a.join();
            b.join();
            CHECK(together == 0 && late == 0);
        }},
        {"a second queue inside the first takes nothing", [] {
            SubmissionOrder one, two;
            CHECK(one.Enter(false) == SubmissionOrder::Entry::Held);
            CHECK(two.Enter(false) == SubmissionOrder::Entry::Nested);
            CHECK(two.WhileQuiet([] {}));
            one.Leave();
            CHECK(two.Enter(false) == SubmissionOrder::Entry::Held);
            bool quiet = true;
            std::thread([&] { quiet = two.WhileQuiet([] {}); }).join();
            CHECK(!quiet);
            two.Leave();
        }},
    });
}
