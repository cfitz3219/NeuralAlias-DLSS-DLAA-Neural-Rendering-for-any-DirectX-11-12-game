#include "test_support.hpp"
#include "core/cursor_clip.hpp"

using namespace neural_alias;

int main()
{
    const ClipRect screen{0, 0, 3440, 1440};
    return test::run({
        {"the told size is made the real one, and parts of it in proportion", [&] {
            ToldSizes s;
            CHECK((s.Real({0, 0, 1720, 720}, screen, 1720, 720) == screen));
            CHECK((s.Real({860, 360, 861, 361}, screen, 1720, 720) == ClipRect{1720, 720, 1722, 722}));
            CHECK((s.Real(screen, screen, 3440, 1440) == screen));
        }},
        {"back at full size, a rectangle of the smaller size is still the whole window", [&] {
            ToldSizes s;
            s.Told(1720, 720);
            s.Told(3440, 1440);
            CHECK((s.Real({0, 0, 1720, 720}, screen, 3440, 1440) == screen));
            CHECK((s.Real({0, 0, 3440, 720}, screen, 3440, 1440) == screen)); // only one side is of the earlier size
            CHECK((s.Real({0, 0, 1719, 721}, screen, 3440, 1440) == screen));
            CHECK((s.Real({0, 0, 3440, 1440}, screen, 1720, 720) == screen)); // and the other way round
        }},
        {"a window that is not at the corner of the desktop", [] {
            ToldSizes s;
            s.Told(1280, 540);
            const ClipRect window{100, 50, 2660, 1130};
            CHECK((s.Real({100, 50, 1380, 590}, window, 2560, 1080) == window));
        }},
        {"rectangles a game chose for another reason stay as they are", [&] {
            ToldSizes s;
            s.Told(1720, 720);
            const ClipRect centre{1720, 720, 1721, 721}, half{0, 0, 1500, 1440}, moved{400, 300, 2120, 1020};
            CHECK((s.Real(centre, screen, 3440, 1440) == centre));
            CHECK((s.Real(half, screen, 3440, 1440) == half));
            CHECK((s.Real(moved, screen, 3440, 1440) == moved));
            ToldSizes none; // never told another size
            CHECK((none.Real({0, 0, 1720, 720}, screen, 3440, 1440) == ClipRect{0, 0, 1720, 720}));
        }},
        {"closing the menu holds what the game asked for last, not what was found at opening", [&] {
            MenuClip m;
            const ClipRect old{0, 0, 1720, 720};
            CHECK(!m.Ask(screen)); // closed: not ours to keep
            m.Open(old, screen);
            CHECK(m.Ask(old));
            CHECK(m.Ask(screen));
            CHECK((m.Close(screen, true) == screen));
            m.Open(old, screen);
            CHECK(m.Ask(std::nullopt)); // the game let the mouse go
            CHECK(!m.Close(screen, true));
        }},
        {"nothing asked: the rectangle found at opening, unless the window changed or the player is elsewhere", [&] {
            MenuClip m;
            m.Open(screen, screen);
            CHECK((m.Close(screen, true) == screen));
            m.Open(screen, screen);
            CHECK((m.Close({0, 0, 2560, 1080}, true) == ClipRect{0, 0, 2560, 1080})); // it was the whole window
            m.Open(ClipRect{0, 0, 1720, 720}, screen);
            CHECK(!m.Close({0, 0, 2560, 1080}, true));
            m.Open(screen, screen);
            CHECK(!m.Close(screen, false));
            CHECK(!m.Close(screen, true)); // closed already
        }},
        {"the log tells each pair once, also when a game lets go and holds again on every picture", [&] {
            ClipsTold t;
            int lines = 0;
            for (int i = 0; i < 1000; ++i) lines += t.New(std::nullopt, std::nullopt) + t.New(screen, screen);
            CHECK(lines == 2);
            const ClipRect small{0, 0, 1720, 720};
            CHECK(t.New(small, screen));
            CHECK(t.New(small, small)); // the same ask, held differently: the lock
            CHECK(!t.New(small, small));
        }},
    });
}
