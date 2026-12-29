// Loupe and Split screen (host_dx12/overlay/lens_gate.hpp): which frames may be the Before and the After picture. The Loupe
// used to refuse in every game with the smaller window available, also at DLAA with a full-size picture.
#include "host_dx12/native_present/small_window.hpp"
#include "host_dx12/overlay/lens_gate.hpp"
#include "test_support.hpp"

namespace gate = na::looking_glass::gate;
namespace sw = na::native_present::small_window;

int main()
{
    return test::run({
        {"a route that is only available is no reason to refuse", [] {
            gate::SmallerPicture f;
            sw::Reset();
            f.small_level = sw::Frame(1000, 0, true, true, false, 5, 0).reduce; // DLAA, the smaller window ready
            CHECK(!gate::FullSizeOutOfReach(f));
            f.slider = f.native = f.window_test = true; // all at full size
            CHECK(!gate::FullSizeOutOfReach(f));
            f.slider_fraction = 0.0; // not known yet
            CHECK(!gate::FullSizeOutOfReach(f));
        }},
        {"a picture that is drawn smaller now is refused", [] {
            gate::SmallerPicture f;
            sw::Reset();
            f.small_level = sw::Frame(1000, 2, true, true, false, 5, 0).reduce; // Performance
            CHECK(gate::FullSizeOutOfReach(f));
            sw::Unavailable(1016); // the Fold carries it: full size
            f.small_level = sw::Current().reduce;
            CHECK(!gate::FullSizeOutOfReach(f));
            f = {}; f.older_small = true;
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.slider = true; f.slider_fraction = 0.667;
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.native = true; f.native_fraction = 0.5;
            CHECK(gate::FullSizeOutOfReach(f));
            f = {}; f.window_test = true; f.window_fraction = 0.5;
            CHECK(gate::FullSizeOutOfReach(f));
        }},
        {"Before waits until the game is back at its full size", [] {
            CHECK(gate::FullSize(false, false));
            CHECK(!gate::FullSize(true, true));
            CHECK(!gate::FullSize(true, false));
            CHECK(!gate::FullSize(false, true));
        }},
        {"After waits for the level the player chose", [] {
            gate::After a;
            CHECK(!gate::LevelOnScreen(a));
            a.submitted = true;
            CHECK(gate::LevelOnScreen(a)); // DLAA
            a.asked = 1;
            CHECK(!gate::LevelOnScreen(a)); // still DLAA
            a.shown = 1;
            CHECK(gate::LevelOnScreen(a));
            a.shown = 0; a.waited_ms = gate::kPatienceMs; // what the player really gets
            CHECK(gate::LevelOnScreen(a));
            a.scaled = true;
            CHECK(!gate::LevelOnScreen(a));
        }},
        {"a settled picture has seen every sample position twice", [] {
            for (uint32_t level : {0u, 1u, 2u}) CHECK(gate::AfterFrames(level, 0) >= 2 * na::fold::JitterCycle(level));
            CHECK(gate::AfterFrames(2, gate::kPatienceMs) == gate::kAfterFramesLeast);
        }},
    });
}
