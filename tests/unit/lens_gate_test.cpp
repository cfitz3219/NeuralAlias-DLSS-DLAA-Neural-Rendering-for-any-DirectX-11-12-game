// Loupe and Split screen (host_dx12/overlay/lens_gate.hpp): which frames may be the Before and the After picture. The Loupe
// used to refuse in every game with the smaller window available, also at DLAA with a full-size picture.
#include "host_dx12/native_present/size_controller.hpp"
#include "host_dx12/native_present/small_window.hpp"
#include "host_dx12/observe/queue_occurrences.hpp"
#include "host_dx12/overlay/lens_gate.hpp"
#include "test_support.hpp"
#include <string>

namespace gate = na::looking_glass::gate;
namespace sw = na::native_present::small_window;
namespace ctl = na::native_present::ctl;

int main()
{
    return test::run({
        {"a route that is only available is no reason to refuse", [] {
            gate::SmallerPicture f;
            CHECK(!gate::FullSizeOutOfReach(f));
            f.slider = f.native = f.window_test = true; // all at full size
            CHECK(!gate::FullSizeOutOfReach(f));
            f.slider_fraction = 0.0; // not known yet
            CHECK(!gate::FullSizeOutOfReach(f));
        }},
        {"a render size the game cannot be brought back from is refused", [] {
            gate::SmallerPicture f;
            f.small_level = true; // no room on the card
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.older_small = true;
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.slider = true; f.slider_fraction = 0.667;
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.native = true; f.native_fraction = 0.5;
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.window_test = true; f.window_fraction = 0.5;
            CHECK(gate::FullSizeOutOfReach(f));
        }},
        {"at a level the game gets its full size for Before, and the level comes back for After", [] {
            const ctl::Extent full{3440, 1440}, small{1720, 720};
            uint64_t now = 1000;
            sw::Reset();
            sw::Buffers(now, small.w, small.h, full.w, full.h);
            ctl::Reset(full, full, 1.f);
            ctl::Choose(small, 0.5f, now);
            ctl::Asked(1, now);
            ctl::Allocated(small, now);
            CHECK(sw::Frame(now += 16, 2, true, true, false, 5, 0, true, false).reduce);
            CHECK(!gate::FullSize(true, ctl::Get().ours)); // the level is on screen: not the game's own picture

            const sw::Plan before = sw::Frame(now += 16, 2, true, true, false, 5, 0, false, true); // switched off for Before
            CHECK(!before.reduce && !before.fold);
            CHECK(!gate::FullSize(false, ctl::Get().ours)); // asked back, but the game's buffers are still small
            ctl::Choose(full, 1.f, now);
            ctl::Asked(2, now);
            ctl::Allocated(full, now);
            sw::Buffers(now, full.w, full.h, full.w, full.h);
            CHECK(gate::FullSize(false, ctl::Get().ours)); // at once, without the scene seen: NeuralAlias is off

            const sw::Plan after = sw::Frame(now += 16, 2, true, true, false, 5, 0, true, false);
            CHECK(after.reduce);
            CHECK(ctl::Choose(small, 0.5f, now).kind == ctl::ActionKind::Ask); // although full size was never confirmed
        }},
        {"a frame that cannot be the Before picture says why", [] {
            gate::Before b;
            CHECK(!gate::Missing(b));
            const auto names = [](bool gate::Before::*what, bool bad) { gate::Before f; f.*what = bad; return gate::Missing(f) != nullptr; };
            for (auto what : {&gate::Before::submitted, &gate::Before::jittered, &gate::Before::older_recording, &gate::Before::busy, &gate::Before::small_draws,
                              &gate::Before::coarse, &gate::Before::samplers_changing, &gate::Before::samplers_kept})
                CHECK(names(what, true));
            for (auto what : {&gate::Before::this_chain, &gate::Before::new_frame, &gate::Before::scene, &gate::Before::full_size})
                CHECK(names(what, false));
        }},
        {"a signal from inside the game's own submission does not spoil Before, any other overlap does", [] {
            using Queue = na::observe::QueueOccurrences;
            const auto other_work = [](Queue& q, const Queue::Token& lists, const gate::SignalsInside& seen) {
                return q.End({lists.ticket, seen.generation, lists.overlapped});
            };
            const auto signal = [](Queue& q, gate::SignalsInside& seen) {
                const auto s = q.Begin();
                seen.Signal(&q, s.generation);
                (void)q.End(s);
            };
            {   // the queue's plain count calls it an overlap: that kept Loupe shut at Quality and Performance
                Queue q; const auto lists = q.Begin(); (void)q.End(q.Begin());
                CHECK(q.End(lists));
            }
            {
                Queue q; const auto lists = q.Begin(); gate::SignalsInside seen{&q, lists.generation};
                signal(q, seen); signal(q, seen);
                CHECK(!other_work(q, lists, seen));
            }
            {   // another thread's work before, between or after our signals
                for (int at : {0, 1, 2}) {
                    Queue q; const auto lists = q.Begin(); gate::SignalsInside seen{&q, lists.generation};
                    for (int i = 0; i < 3; ++i) { if (i == at) (void)q.End(q.Begin()); else signal(q, seen); }
                    CHECK(other_work(q, lists, seen));
                }
            }
            {   // it was already busy, or the signal went to another queue
                Queue q, second; const auto busy = q.Begin(); const auto lists = q.Begin(); gate::SignalsInside seen{&q, lists.generation};
                CHECK(other_work(q, lists, seen)); (void)q.End(busy);
                const uint64_t before = seen.generation;
                seen.Signal(&second, before + 1);
                CHECK(seen.generation == before);
            }
            for (uint32_t why = 1; why <= gate::kOtherWork; why <<= 1) CHECK(std::string(gate::SpoiledBy(why)) != "nothing");
        }},
        {"After waits for the level the player chose", [] {
            gate::After a;
            a.small_level = true; a.asked = 2; a.submitted = true;
            CHECK(!gate::LevelOnScreen(a)); // DLAA at full size while the game still changes size
            a.scaled = true;
            CHECK(!gate::LevelOnScreen(a)); // stretched, DLSS not running yet
            a.upscaled = true;
            CHECK(gate::LevelOnScreen(a));

            gate::After fold;
            fold.submitted = true; fold.asked = 1;
            CHECK(!gate::LevelOnScreen(fold));
            fold.shown = 1;
            CHECK(gate::LevelOnScreen(fold));
            fold.shown = 0; fold.waited_ms = gate::kPatienceMs; // what the player really gets
            CHECK(gate::LevelOnScreen(fold));
            fold.scaled = true;
            CHECK(!gate::LevelOnScreen(fold));

            gate::After dlaa;
            CHECK(!gate::LevelOnScreen(dlaa));
            dlaa.submitted = true;
            CHECK(gate::LevelOnScreen(dlaa));
        }},
        {"a settled picture has seen every sample position twice, and a rebuilt one has had time", [] {
            for (uint32_t level : {0u, 1u, 2u}) CHECK(gate::AfterFrames(level, 0) >= 2 * na::fold::JitterCycle(level));
            CHECK(gate::AfterFrames(2, gate::kPatienceMs) == gate::kAfterFramesLeast);
            CHECK(gate::Settled(4, 4, false, 0));
            CHECK(!gate::Settled(3, 4, false, 9999));
            CHECK(!gate::Settled(400, 4, true, gate::kResizedMs - 1));
            CHECK(gate::Settled(400, 4, true, gate::kResizedMs));
        }},
    });
}
