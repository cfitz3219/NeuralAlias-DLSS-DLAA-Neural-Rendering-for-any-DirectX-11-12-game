// A game that rebuilds its buffers on every picture is noticed; a player who drags the window, or changes a setting, is not.
#include "test_support.hpp"
#include "host_dx12/native_present/resize_loop.hpp"
using na::native_present::ResizeLoop;
int main()
{
    return test::run({
        {"the same size on every picture is a loop, answered once and again after two seconds", [] {
            ResizeLoop l;
            uint64_t t = 1000;
            int said = 0, first = 0;
            for (int i = 1; i <= 60; ++i, t += 62)
                if (l.Note(t, 1920, 1200) && ++said == 1) first = i;
            CHECK(first == int(ResizeLoop::kTimes));
            CHECK(said == 2);
        }},
        {"a window being dragged is not", [] {
            ResizeLoop l;
            uint64_t t = 1000;
            for (uint32_t i = 0; i < 200; ++i, t += 16) CHECK(!l.Note(t, 1280 + i, 720));
        }},
        {"nor are a few rebuilds for one new setting, or the same setting now and then", [] {
            ResizeLoop l;
            uint64_t t = 1000;
            for (int i = 0; i < 4; ++i, t += 40) CHECK(!l.Note(t, 1720, 720));
            for (int i = 0; i < 40; ++i, t += 1000) CHECK(!l.Note(t, 1720, 720));
        }},
    });
}
