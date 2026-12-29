// The world's depth kept through a clear in the middle of the picture (core/world_depth.hpp): which clears count, and when copying at them is worth it.
#include "test_support.hpp"
#include "core/world_depth.hpp"
using namespace na::world_depth;

int main()
{
    return test::run({
        {"a held weapon over a world is put back; a full scene over a small far one is not", [] {
            CHECK(PutBack(150, 900, 1000, false));
            CHECK(!PutBack(900, 100, 1000, false)); // distant hills first, then the world
            CHECK(!PutBack(950, 1000, 1000, false)); // a second whole picture
            CHECK(!PutBack(0, 1000, 1000, false));   // nothing drawn after it yet
            CHECK(!PutBack(100, 0, 1000, false));    // nothing was there before
        }},
        {"raising the weapon to the eye does not switch it off", [] {
            CHECK(!PutBack(650, 1000, 1000, false));
            CHECK(PutBack(650, 1000, 1000, true));
            CHECK(!PutBack(850, 1000, 1000, true));
        }},
        {"a game that never does it stops paying for the copies, and is looked at again now and then", [] {
            Watch w;
            uint32_t copies = 0;
            for (uint32_t i = 0; i < 10000; ++i) if (w.Want()) { ++copies; w.Said(false); }
            CHECK(copies >= Watch::kLook && copies < 800);
        }},
        {"a game that does it is served on every picture, and dropped when it stops", [] {
            Watch w;
            for (uint32_t i = 0; i < 1000; ++i) { CHECK(w.Want()); w.Said(i >= 5); }
            CHECK(w.Used());
            for (uint32_t i = 0; i < Watch::kMisses; ++i) w.Said(false);
            CHECK(!w.Used() && !w.Want());
        }},
    });
}
