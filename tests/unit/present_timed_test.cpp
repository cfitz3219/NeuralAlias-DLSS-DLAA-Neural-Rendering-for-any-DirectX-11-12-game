// NVIDIA Reflex for every game (host_dx12/latency/present_timed.hpp): who times it, which swap chain
// is the game's, the frame-ID order the driver needs, and the measured delay kept per switch position.
#include "test_support.hpp"
#include "host_dx12/latency/present_timed.hpp"

#include <string>

using namespace na::latency;

namespace {
TimingFacts Ready()
{
    TimingFacts f;
    f.driver = true; f.effects = true; f.allowed = true;
    return f;
}
}

int main()
{
    return test::run({
        {"no NVIDIA driver: the game is still timed at its Present, on any graphics card", [] {
            TimingFacts f = Ready(); f.driver = false;
            const char* why = nullptr;
            CHECK(ChooseTiming(f, &why) == Timing::Present);
            CHECK(std::string(why).find("any graphics card") != std::string::npos);
        }},
        {"the game's own Reflex always wins over timing at Present", [] {
            TimingFacts f = Ready(); f.game_calls = true; f.engine = true;
            CHECK(ChooseTiming(f, nullptr) == Timing::Game);
        }},
        {"an engine adapter wins over timing at Present", [] {
            TimingFacts f = Ready(); f.engine = true;
            CHECK(ChooseTiming(f, nullptr) == Timing::Engine);
        }},
        {"every other game is timed at its Present", [] {
            CHECK(ChooseTiming(Ready(), nullptr) == Timing::Present);
            CHECK(std::string(TimingName(Timing::Present)) == "neuralalias_present");
        }},
        {"the hidden switch and an unready renderer hold it off", [] {
            TimingFacts f = Ready(); f.allowed = false;
            CHECK(ChooseTiming(f, nullptr) == Timing::None);
            f = Ready(); f.effects = false;
            CHECK(ChooseTiming(f, nullptr) == Timing::None);
        }},
        {"a second window's chain is ignored while the game's chain presents", [] {
            ChainBinding b; bool rebound = false;
            CHECK(b.Accept(0x1000, 0, &rebound) && rebound);
            CHECK(b.Accept(0x1000, 16000, &rebound) && !rebound);
            CHECK(!b.Accept(0x2000, 20000, &rebound));
            CHECK(b.chain == 0x1000);
            CHECK(!b.Accept(0, 30000, &rebound));
        }},
        {"a new chain takes over once the old one stopped presenting", [] {
            ChainBinding b;
            CHECK(b.Accept(0x1000, 0, nullptr));
            bool rebound = false;
            CHECK(!b.Accept(0x2000, ChainBinding::kIdleUs - 1, &rebound));
            CHECK(b.Accept(0x2000, ChainBinding::kIdleUs + 1, &rebound) && rebound);
            CHECK(b.chain == 0x2000 && b.switches == 2);
        }},
        {"frame IDs: the first Present closes nothing, then each Present closes the frame started after the last", [] {
            PresentFrames f;
            CHECK(f.Present() == 0);
            const uint64_t one = f.Start();
            CHECK(one == 1);
            CHECK(f.Present() == 1);
            CHECK(f.Present() == 0); // a second Present without a new start closes nothing
            CHECK(f.Start() == 2);
            CHECK(f.Present() == 2);
        }},
        {"CPU time to Present measures the same open frame and switch position", [] {
            PresentFrames f;
            float ms = 0;
            CHECK(!f.CpuTimeToPresent(1000, 1, ms));
            f.Start(1000, 1);
            CHECK(!f.CpuTimeToPresent(900, 1, ms));
            CHECK(!f.CpuTimeToPresent(8000, 0, ms));
            CHECK(f.CpuTimeToPresent(8500, 1, ms));
            NEAR(ms, 7.5, 1e-5);
            f.Present();
            CHECK(!f.CpuTimeToPresent(9500, 1, ms));
            f.Start(11000, 0);
            f.Reset();
            CHECK(!f.CpuTimeToPresent(12000, 0, ms));
        }},
        {"frame IDs keep rising across a change of chain or device", [] {
            PresentFrames f;
            f.Start(); f.Present(); f.Start();
            f.Reset();
            CHECK(f.Present() == 0);
            CHECK(f.Start() == 3);
        }},
        {"a late GPU report keeps its real frame's mode and rejects unrelated IDs", [] {
            CompletedModes completed;
            completed.Record(35, 0);
            completed.Record(36, 2);
            CHECK(completed.Find(35) == 0 && completed.Find(36) == 2);
            CHECK(completed.Find(37) == -1 && completed.Find(0) == -1);
            completed.Record(291, 1);
            CHECK(completed.Find(35) == -1 && completed.Find(291) == 1);
        }},
        {"delay is kept per switch position so Off and On compare in one run", [] {
            ModeLatency m;
            for (int i = 0; i < 100; ++i) m.Add(0, 30.f);
            for (int i = 0; i < 50; ++i) m.Add(1, 12.f);
            m.Add(1, 18.f);
            m.Add(3, 5.f);     // not a position
            m.Add(2, -1.f);    // not a duration
            m.Add(2, 5000.f);  // not a frame
            CHECK(m.Frames(0) == 100 && m.Frames(1) == 51 && m.Frames(2) == 0);
            NEAR(m.Mean(0), 30.0, 1e-4);
            NEAR(m.Mean(1), (50 * 12.0 + 18.0) / 51.0, 1e-4);
            CHECK(m.Mean(2) == 0.f && m.Mean(-1) == 0.f);
        }},
    });
}
