// What a game is told about its window, its screen and its buffers. One rule: exactly what Windows would tell it, unless a
// smaller picture of ours is at work. Windows itself has two cases: a desktop window (its real size), and exclusive
// fullscreen, where window and screen have the size of the display mode the game chose. NeuralAlias keeps such a game in a
// window over the whole monitor, so that mode is remembered here and told in place of the window's size.
// The size of the game's own buffers is never told as the size of its window: a game that owns its resolution compares the
// two on every picture, and one we answered with yesterday's buffers rebuilt them for as long as it ran (15 pictures a second).
// Pure arithmetic, no Windows calls.
#pragma once
#include <cstdint>

namespace na::native_present::told {
struct Extent { uint32_t w = 0, h = 0; };
constexpr bool Valid(Extent e) { return e.w && e.h; }
constexpr bool Same(Extent a, Extent b) { return a.w == b.w && a.h == b.h; }

struct Facts {
    Extent window;           // the real picture area of the window (the last one while it is minimized)
    Extent mode;             // the display mode of a fullscreen that is only pretended ({} = a desktop window)
    Extent chain, buffers;   // committed: the real swap chain, and the pictures the game draws into
    bool asked = false;      // a size of ours was delivered to the game and is not settled yet:
    Extent ask, ask_full;    //   the size told, and the full size it was made from
};
struct Told {
    Extent client;  // the size of its window
    Extent screen;  // that size without a smaller picture of ours: what "full size" means for this game now
    bool level = false; // a smaller picture of ours is at work
};
inline Told Tell(const Facts& f)
{
    const Extent level = f.asked ? f.ask : f.buffers, full = f.asked ? f.ask_full : f.chain;
    Told t;
    t.level = Valid(level) && Valid(full) && !Same(level, full);
    t.screen = t.level ? full : Valid(f.mode) ? f.mode : f.window;
    t.client = t.level ? level : t.screen;
    return t;
}
// How much larger or smaller than the real screen the told one is. In a pretended fullscreen the screen has the size of the
// mode the game chose, whatever its window happens to be at that moment: measured against the window, a window that does not
// cover the monitor made the screen larger than any that exists. On the desktop our smaller picture scales both alike.
struct Ratio { double x = 1, y = 1; };
inline Ratio ScreenRatio(Extent client, Extent window, Extent monitor, bool pretended)
{
    const Extent real = pretended ? monitor : window;
    return Valid(client) && Valid(real) ? Ratio{double(client.w) / real.w, double(client.h) / real.h} : Ratio{};
}
// A length of a display mode. The list of modes belongs to the display: only a smaller picture of ours scales it. A
// pretended fullscreen leaves it alone, or the game would not find the mode it is in.
inline uint32_t Scale(uint32_t v, uint32_t to, uint32_t from)
{
    return from ? static_cast<uint32_t>((static_cast<uint64_t>(v) * to + from / 2) / from) : v;
}
inline Extent ListedMode(const Told& t, Extent m)
{
    return t.level ? Extent{Scale(m.w, t.client.w, t.screen.w), Scale(m.h, t.client.h, t.screen.h)} : m;
}
// The display mode meant by one the game picked from that list. The size its screen really has is itself: a game that never
// looked at the list asks for that one, and scaled like the others it became a mode half as large again.
inline Extent MeantMode(const Told& t, Extent m)
{
    if (!t.level) return m;
    return Same(m, t.client) || Same(m, t.screen) ? t.screen : Extent{Scale(m.w, t.screen.w, t.client.w), Scale(m.h, t.screen.h, t.client.h)};
}
// The size of the real chain for buffers the game asks for ({0,0}: the window's own, filled in by Windows).
// ours: that size was one we told it, and it has not settled at a size of its own since.
inline Extent ChainFor(const Told& t, Extent mode, Extent asked, bool ours)
{
    if (t.level || ours || !Valid(asked)) {
        if (Valid(mode)) return mode;
        if (t.level || ours || Same(asked, {})) return {};
    }
    return asked; // the game's own choice, at full size as without NeuralAlias
}
// A game in a pretended fullscreen that rebuilds its buffers in circles (ResizeLoop) wants a screen of the size it draws, and
// Windows would not have left it with another one for long. That size becomes its display mode; its picture fills the
// monitor as before. As soon as it asks for another size by itself, the mode it had chosen counts again.
class InsistedMode {
public:
    // It goes round asking for `asked`: the mode to tell it from now on ({}: this is not the cause, nothing changes).
    Extent Take(Extent mode, Extent asked, bool level)
    {
        if (level || !Valid(mode) || !Valid(asked) || Same(mode, asked)) return {};
        if (!Valid(before_)) before_ = mode;
        return taken_ = asked;
    }
    // Any resize of the game's: the mode to go back to ({}: nothing to do).
    Extent Release(Extent mode, Extent asked)
    {
        if (!Valid(before_) || !Valid(asked) || Same(asked, taken_)) return {};
        const Extent back = Same(mode, taken_) ? before_ : Extent{}; // it chose another mode meanwhile: that one stands
        before_ = taken_ = {};
        return back;
    }
private:
    Extent before_, taken_;
};
} // namespace na::native_present::told
