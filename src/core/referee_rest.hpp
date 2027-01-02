#pragma once
// VARIANT: referee/rest-remembers (2026-12-27)
// Which parts of a view that stands still are drawn off the jitter, over many samples instead of one.
//
// A game takes one sample a pixel. A hard edge that no sample crossed between two frames is unchanged although it was drawn
// with the jitter, so one pair of frames cannot tell it from an edge drawn without. On a floor of thin lines four points in
// ten look like that, whole lines of them side by side, and 6 % of a healthy picture was taken for a fault (measured on the
// card, 2026-12-27; a real fault there read 36 %). But the next pair moves the sample another way, and sooner or later one
// crosses the edge. What is drawn off the jitter never changes, whatever the jitter does.
//
// So every point at rest remembers how far the sample has travelled over it, in four directions (an edge only shows movement
// across itself): since it came to rest, and since its picture last changed. The same two jitter samples again add nothing.
//   - A point that has not rested long enough does not vote at all, for neither side. Otherwise the share would start low
//     after every movement of the view, and a class of draws on trial then would look repaired.
//   - One that has, and has stayed the same all that time, stands off the jitter, if five in six of those around it say the
//     same. (Edges that lie along the raster can stay uncrossed for long, but beside them others are not.)
//   - Any other point follows it.
// Simulated with the program's own jitter, 16 and 32 samples: healthy thin lines 6.3 to 0.0 %, a map 0.7 to 0.0 %, a picture
// made of lines along the raster 27 to 0.4 %; a third of the picture off the jitter 20 to 43 %, scattered pieces 2 to 8 %.
//
// The view can move and come to rest again between two looked-at pairs. Then the vectors of both say "still", but the points
// are on other surfaces: the caller compares the pictures and says Forget (core/referee.hpp, RestMemory).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace na::referee {

template <uint32_t W, uint32_t H>
class RestPoints {
public:
    // What one pair of frames shows at a point.
    enum Said : uint8_t {
        kMoves,     // not at rest in the view, or not looked at: whatever was known is about another surface
        kSilent,    // at rest, but the jitter would change nothing here that could be seen
        kUnchanged, // the picture is the same, and following the jitter it would not be
        kChanged,
    };
    struct Votes {
        uint32_t follows = 0, off = 0;
        uint32_t alone = 0; // never changed, but the points around it do not agree: a line that lies along the raster
        uint32_t young = 0; // at rest, not long enough to say
    };
    static constexpr float kEnough = 2.f; // e^-2: one edge in seven stays uncrossed that long, before its neighbours are asked
    static constexpr uint32_t kReach = 2, kLeastAround = 6, kAgree = 5; // points either way; those off the jitter, and how many times those that follow

    void Forget() { points_.fill({}); }

    Votes Note(const std::array<uint8_t, W * H>& said, const float now[2], const float before[2])
    {
        const Travel step = Crossed(now[0] - before[0], now[1] - before[1]);
        bool known = false;
        const uint32_t bit = Slot(now, before, known);
        for (uint32_t i = 0; i < W * H; ++i) {
            Point& p = points_[i];
            if (said[i] == kMoves) { p = {}; continue; }
            if (said[i] == kChanged) { p.same = {}; p.same_seen = 0; }
            if (said[i] == kSilent) continue;
            if (!(p.rest_seen & bit)) { p.rest_seen |= bit; Add(p.rest, step); }
            if (said[i] == kUnchanged && !(p.same_seen & bit)) { p.same_seen |= bit; Add(p.same, step); }
        }
        std::array<uint8_t, W * H> stands{}; // 1 follows, 2 off
        for (uint32_t i = 0; i < W * H; ++i)
            if (said[i] >= kUnchanged && Enough(points_[i].rest)) stands[i] = said[i] == kUnchanged && Enough(points_[i].same) ? 2 : 1;
        Votes v;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const uint32_t i = y * W + x;
                if (said[i] < kUnchanged) continue;
                if (!stands[i]) { ++v.young; continue; }
                if (stands[i] == 1) { ++v.follows; continue; }
                uint32_t around[3]{};
                for (uint32_t b = y < kReach ? 0 : y - kReach; b <= (std::min)(y + kReach, H - 1); ++b)
                    for (uint32_t a = x < kReach ? 0 : x - kReach; a <= (std::min)(x + kReach, W - 1); ++a) ++around[stands[b * W + a]];
                if (around[2] >= kLeastAround && around[2] >= kAgree * around[1]) ++v.off; else ++v.alone;
            }
        return v;
    }

private:
    using Travel = std::array<float, 4>; // across, down, and the two diagonals
    struct Point {
        Travel rest{}, same{};               // since it came to rest; since it last changed
        uint32_t rest_seen = 0, same_seen = 0; // the pairs of jitter samples already counted in them
    };
    // Of edges lying anywhere within a pixel, a sample that moves by d across them misses the share 1 - d. Shares of several
    // pairs multiply; their logarithms add.
    static Travel Crossed(float dx, float dy)
    {
        constexpr float s = .70710678f;
        const float d[4] = {dx, dy, s * (dx + dy), s * (dx - dy)};
        Travel t{};
        for (unsigned k = 0; k < 4; ++k) t[k] = -std::log(1.f - (std::min)(std::fabs(d[k]), .95f));
        return t;
    }
    static void Add(Travel& t, const Travel& step)
    {
        for (unsigned k = 0; k < 4; ++k) t[k] = (std::min)(t[k] + step[k], 100.f);
    }
    static bool Enough(const Travel& t) { return *std::min_element(t.begin(), t.end()) >= kEnough; }
    // The bit of this pair of jitter samples: the one it had before, or the one longest unused, which is then free again.
    uint32_t Slot(const float now[2], const float before[2], bool& known)
    {
        const std::array<float, 4> pair{now[0], now[1], before[0], before[1]};
        unsigned at = 0;
        for (unsigned k = 0; k < pairs_.size(); ++k) {
            const auto& q = pairs_[k];
            known = q.used && std::fabs(q.pair[0] - pair[0]) + std::fabs(q.pair[1] - pair[1]) + std::fabs(q.pair[2] - pair[2]) + std::fabs(q.pair[3] - pair[3]) < 1e-3f;
            if (known) { at = k; break; }
            if (q.used < pairs_[at].used) at = k;
        }
        const uint32_t bit = 1u << at;
        if (!known) {
            pairs_[at].pair = pair;
            for (Point& p : points_) { p.rest_seen &= ~bit; p.same_seen &= ~bit; }
        }
        pairs_[at].used = ++clock_;
        return bit;
    }
    struct Known { std::array<float, 4> pair{}; uint64_t used = 0; };
    std::array<Known, 32> pairs_{};
    uint64_t clock_ = 0;
    std::array<Point, W * H> points_{};
};

} // namespace na::referee
