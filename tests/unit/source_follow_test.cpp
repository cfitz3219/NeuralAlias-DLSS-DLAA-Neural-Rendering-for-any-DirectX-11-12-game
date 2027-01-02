// When DLAA moves to another graphics device or queue of the game (core/source_follow.hpp).
#include "test_support.hpp"
#include "core/source_follow.hpp"

using na::source_follow::Follow;

int main() { return test::run({
    {"a source that takes over is followed after a few pictures", [] {
        Follow f;
        for (uint64_t p = 1; p < Follow::kPictures; ++p) CHECK(!f.Other(7, p, false));
        CHECK(f.Other(7, Follow::kPictures, false));
        CHECK(f.Due(7, false) && !f.Due(8, false));
        f.Moved();
        CHECK(!f.Due(7, false));
    }},
    {"many submissions in one picture count once", [] {
        Follow f;
        for (int i = 0; i < 100; ++i) CHECK(!f.Other(7, 1, false));
    }},
    {"two sources in turn move nothing", [] {
        Follow f;
        for (uint64_t p = 1; p < 200; ++p) {
            if (p & 1) f.Bound(); else CHECK(!f.Other(7, p, false));
        }
        Follow g;
        for (uint64_t p = 1; p < 200; ++p) CHECK(!g.Other(7 + (p & 1), p, false)); // two strangers in turn
    }},
    {"a lost device is left at once", [] {
        Follow f;
        CHECK(f.Other(7, 1, true));
        CHECK(!f.Other(0, 1, true));
    }},
}); }
