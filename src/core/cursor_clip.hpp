#pragma once
// The rectangle a game holds the mouse in, while the size the game is told changes and while our menu is open.
//
//  - A game that is told a smaller window asks for a rectangle of that size, and the real one has to be larger by the same
//    part. For a moment after a change of size it may still ask for one of the size it was told before. Taken at its word,
//    the mouse is locked into the top left part of the screen for good: nothing makes the game ask again.
//  - While the menu is open the mouse is free. What the game asks for then is kept, and holds when the menu closes. The
//    rectangle found when the menu opened may be of another size, or of a time before the player left the game.
// Plain logic only, with no Windows in it.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace neural_alias {

struct ClipRect {
    long left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const ClipRect& o) const { return left == o.left && top == o.top && right == o.right && bottom == o.bottom; }
};

// VARIANT: input/clip-of-an-earlier-size
class ToldSizes {
public:
    static constexpr size_t kKept = 8;
    static constexpr long kNear = 2; // pixels: sizes are rounded differently
    void Told(long w, long h)
    {
        if (w <= 0 || h <= 0) return;
        for (const auto& s : sizes_) if (s.w == w && s.h == h) return;
        sizes_[next_++ % kKept] = {w, h};
    }
    // The real rectangle for `asked`. `window`: the real client area on the screen; w, h: the size the game is told now.
    // Judged side by side: a game may have taken up only one of them yet.
    ClipRect Real(const ClipRect& asked, const ClipRect& window, long w, long h) const
    {
        const long rw = window.right - window.left, rh = window.bottom - window.top;
        if (w <= 0 || h <= 0 || rw <= 0 || rh <= 0) return asked;
        ClipRect r;
        Side(asked.left, asked.right, window.left, rw, w, Known(asked.right - asked.left, w, &Size::w), r.left, r.right);
        Side(asked.top, asked.bottom, window.top, rh, h, Known(asked.bottom - asked.top, h, &Size::h), r.top, r.bottom);
        return r;
    }

private:
    struct Size { long w = 0, h = 0; };
    static bool Near(long a, long b) { return (a > b ? a - b : b - a) <= kNear; }
    bool Known(long length, long now, long Size::* side) const
    {
        if (Near(length, now)) return false; // it goes by the size it is told
        for (const auto& s : sizes_) if (s.*side && Near(length, s.*side)) return true;
        return false;
    }
    static void Side(long from, long to, long origin, long real, long told, bool whole_of_earlier, long& out_from, long& out_to)
    {
        if (whole_of_earlier && Near(from, origin)) { out_from = origin; out_to = origin + real; return; }
        out_from = Scaled(from - origin, real, told) + origin;
        out_to = Scaled(to - origin, real, told) + origin;
    }
    static long Scaled(long v, long real, long told)
    {
        const double x = double(v) * real / told;
        return x > 2e9 ? 2000000000 : x < -2e9 ? -2000000000 : long(x < 0 ? x - .5 : x + .5);
    }
    std::array<Size, kKept> sizes_{};
    size_t next_ = 0;
};

// VARIANT: input/clip-while-the-menu-is-open
class MenuClip {
public:
    void Open(std::optional<ClipRect> now, const ClipRect& window) { open_ = true; found_ = now; window_ = window; asked_ = false; wanted_.reset(); }
    // The game asks while the menu is open (nothing: it lets the mouse go).
    bool Ask(std::optional<ClipRect> real)
    {
        if (!open_) return false;
        asked_ = true;
        wanted_ = real;
        return true;
    }
    // The rectangle to hold from now on; nothing: the mouse stays free. A game that wants it held asks again by itself
    // when its window comes to the front or changes its size.
    std::optional<ClipRect> Close(const ClipRect& window, bool in_front)
    {
        if (!open_) return std::nullopt;
        open_ = false;
        if (!in_front) return std::nullopt;
        if (asked_) return wanted_;
        if (window == window_) return found_;
        return found_ && *found_ == window_ ? std::optional<ClipRect>(window) : std::nullopt; // the whole window, whatever its size
    }
    bool IsOpen() const { return open_; }
    bool Asked() const { return asked_; }

private:
    bool open_ = false, asked_ = false;
    std::optional<ClipRect> found_, wanted_;
    ClipRect window_{};
};

// For the log: each pair of asked and real rectangle is told once. A game that lets the mouse go and holds it again on every
// picture would otherwise fill the log's share in a second, and the rectangle that locks the mouse later would be missing.
class ClipsTold {
public:
    static constexpr size_t kPairs = 64;
    bool New(const std::optional<ClipRect>& asked, const std::optional<ClipRect>& real)
    {
        for (size_t i = 0; i < count_; ++i) if (pairs_[i].asked == asked && pairs_[i].real == real) return false;
        if (count_ == kPairs) return false;
        pairs_[count_++] = {asked, real};
        return true;
    }

private:
    struct Pair { std::optional<ClipRect> asked, real; };
    std::array<Pair, kPairs> pairs_{};
    size_t count_ = 0;
};

} // namespace neural_alias
