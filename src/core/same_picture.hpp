// VARIANT: motion/still-means-still. CPU reference of the `same_sums`, `same_tiles`, `same_view` and `same_still` programs and
// of what `measure` asks in a still view (host_dx12/j2/flow_shaders.hpp); the two are kept in step by hand: same sums, same
// order of decisions, same constants.
//
// With no camera, two pictures of a still screen are taken at two jitter samples, and one pair cannot tell what the jitter
// changed from what moved: a line thinner than a pixel lands on other pixels each time, and a shift along or across the
// pattern then fits the pair better than standing still does. DLSS is told that parts of a still screen move, another way each
// frame, and they flicker. But when the jitter comes back to a sample it used before, normally one cycle ago, a still scene
// gives the same picture again; what moved in between, however slowly, does not.
//
// The view comes first. Before anything of a pair is measured, each tile is held against the frame with the same sample, by
// the pictures alone (ViewStands). Where at least half of the tiles with detail are the same again, the view stands still: in
// a moving one only the interface does, and flat areas do not count. The fit of the whole screen has no say in that. On thin
// lines it is itself wrong by up to a pixel, and sometimes there is none (measured 2026-12-27 on the card and rebuilt with the
// program's own jitter; until then a pixel was asked to follow a fit larger than 0.75 even in a still view, its false motion
// made the tile look as if it moved, and that kept the view from being known as still in the pairs after it).
// In a still view (Asked):
//   - a pixel of a tile that is the same is asked whether it moved against a screen that stands still;
//   - in a tile that changed something moves, or something was uncovered. There the pixel follows what it was given, the
//     screen's motion or its region's, unless standing still explains its own surroundings better.
//
// One exception: a repeating pattern that moved by a whole number of its periods looks the same too. The pairs in between saw
// it go. They are the very measurements that are in doubt here, so they count only where they agree with each other:
//   - within a tile, its moving pixels go one way;
//   - over the frames in between, it moved in most pairs and the way travelled is most of the path (false motion of a still
//     line comes and goes with the samples and changes direction), or it goes the same way for kSameRun pairs in a row.
// Where more tiles were seen moving like that than are the same (kMoving, SeenMoving), the pattern is the view itself, and the
// next pair does not take it for still.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace na::motion::same {

constexpr int kTile = 16;
constexpr float kTravel = 64.f;        // steps per pixel of the distances kept; 12 bits, so they wrap at 64 pixels
constexpr int kMovers = 32;            // pixels of a tile that must move before the tile does
constexpr float kOneWay = .7f;         // ... and the share of their mean length that their mean vector keeps
constexpr float kLeast = 1.f / 16.f;   // pixels: a shorter vector is no movement
constexpr float kWay = 1.5f;           // pixels: a pattern has to move two or more to look the same
constexpr float kDirect = .6f;         // the way over the path, and
constexpr float kPairs = .6f;          // the share of the pairs in which the tile moved
constexpr unsigned kSameRun = 5;       // pairs in a row one way
constexpr float kFitStill = .25f;      // pixels: the screen's own motion at a tile, up to which it may be cleared outside a still view
constexpr unsigned kViewLeast = 32;    // tiles with detail that are the same again, at least

struct Tile {
    int sums[7] = {};    // brightness, its x- and y-weighted sums, three scattered ones; [3] squares (not kept)
    int travel_x = 0, travel_y = 0, path = 0, last_x = 0, last_y = 0; // in kTravel steps
    unsigned pairs = 0, running = 0;     // pairs in which the tile moved; those in a row one way
};
// kMoving: the pictures are the same, the pairs in between saw it go.
enum Verdict : int8_t { kMoving = -2, kChanged = -1, kUnknown = 0, kSameFlat = 1, kSameDetail = 2 };

inline int Weight(uint32_t x, uint32_t y, uint32_t which)
{
    uint32_t n = (y * 16u + x + 1u) * 2654435761u;
    n = (n ^ (n >> 15)) * 2246822519u;
    n ^= n >> 13;
    return int((n >> (which * 3u)) & 7u) * 2 - 7;
}
inline int Wrapped(int a) { return int(uint32_t(a) << 20) >> 20; } // the shorter way round 12 bits

// same_sums, before the pair is measured. `luma`: the raw raster picture, 0..1. `then`: the tile in the frame that had this
// frame's sample (null: none).
inline Tile Sums(const float* luma, int w, int h, int tx, int ty, const Tile* then, int8_t& verdict)
{
    Tile t;
    for (int y = 0; y < kTile; ++y)
        for (int x = 0; x < kTile; ++x) {
            const int px = tx * kTile + x, py = ty * kTile + y;
            if (px >= w || py >= h) continue;
            const size_t at = size_t(py) * w + px;
            const int value = int(luma[at] * 255.f + .5f);
            t.sums[0] += value;
            t.sums[1] += value * (x * 2 - 15);
            t.sums[2] += value * (y * 2 - 15);
            t.sums[3] += value * value;
            for (int k = 0; k < 3; ++k) t.sums[4 + k] += value * Weight(uint32_t(x), uint32_t(y), uint32_t(k));
        }
    for (int k : {1, 2, 4, 5, 6}) t.sums[k] = (t.sums[k] + 8) >> 4;
    verdict = kUnknown;
    if (then) {
        const bool same = std::abs(t.sums[0] - then->sums[0]) <= 128 && std::abs(t.sums[1] - then->sums[1]) <= 12 &&
                          std::abs(t.sums[2] - then->sums[2]) <= 12 && std::abs(t.sums[4] - then->sums[4]) <= 12 &&
                          std::abs(t.sums[5] - then->sums[5]) <= 12 && std::abs(t.sums[6] - then->sums[6]) <= 12;
        const bool detail = float(t.sums[3]) - float(t.sums[0]) * float(t.sums[0]) / 256.f >= 256.f; // a deviation of one level
        verdict = !same ? kChanged : detail ? kSameDetail : kSameFlat;
    }
    return t;
}

// same_tiles, after it: what the pair measured in the tile, kept with its sums. `vx`, `vy`, `valid`: the total field. `last`:
// the tile in the frame before (null: the run starts here). `then`: as in Sums, `apart` pairs ago. `verdict`: Sums' in, the
// tile's out.
inline void Travel(const float* vx, const float* vy, const float* valid, int w, int h, int tx, int ty, const Tile* last,
                   const Tile* then, unsigned apart, Tile& t, int8_t& verdict)
{
    int movers = 0;
    float sx = 0, sy = 0, lengths = 0;
    for (int y = 0; y < kTile; ++y)
        for (int x = 0; x < kTile; ++x) {
            const int px = tx * kTile + x, py = ty * kTile + y;
            if (px >= w || py >= h) continue;
            const size_t at = size_t(py) * w + px;
            const float len = std::hypot(vx[at], vy[at]);
            if (valid[at] >= .5f && len >= kLeast) { ++movers; sx += vx[at]; sy += vy[at]; lengths += len; }
        }
    int step = 0;
    if (movers >= kMovers && std::hypot(sx, sy) >= kOneWay * lengths) {
        t.last_x = int(std::lround(sx / float(movers) * kTravel));
        t.last_y = int(std::lround(sy / float(movers) * kTravel));
        step = int(std::lround(std::hypot(float(t.last_x), float(t.last_y))));
    }
    t.pairs = t.running = step ? 1 : 0;
    t.travel_x = t.last_x; t.travel_y = t.last_y; t.path = step;
    if (last) {
        t.travel_x += last->travel_x; t.travel_y += last->travel_y; t.path += last->path; t.pairs += last->pairs;
        const float together = float(t.last_x) * float(last->last_x) + float(t.last_y) * float(last->last_y);
        if (step && together > .5f * float(step) * std::hypot(float(last->last_x), float(last->last_y))) t.running = (std::min)(last->running + 1, 255u);
    }
    t.travel_x &= 4095; t.travel_y &= 4095; t.path &= 0xffff; t.pairs &= 255;
    if (then && verdict > 0) {
        const float way = std::hypot(float(Wrapped(t.travel_x - then->travel_x)), float(Wrapped(t.travel_y - then->travel_y)));
        const float path = float((t.path - then->path) & 0xffff);
        const float pairs = float((t.pairs - then->pairs) & 255);
        if (t.running >= kSameRun || (way >= kWay * kTravel && way >= kDirect * path && pairs >= kPairs * float(apart))) verdict = kMoving;
    }
}

// same_view, on the verdicts of a whole picture: the view stands still.
inline bool ViewStill(const std::vector<int8_t>& verdicts)
{
    unsigned same = 0, changed = 0;
    for (const int8_t v : verdicts) { same += v == kSameDetail; changed += v < 0; }
    return same >= kViewLeast && same >= changed;
}

// ... and after the pair is measured: a pattern that moves by its own periods is most of what looks the same.
inline bool SeenMoving(const std::vector<int8_t>& verdicts)
{
    size_t same = 0, moving = 0;
    for (const int8_t v : verdicts) { same += v == kSameDetail; moving += v == kMoving; }
    return moving > same;
}
// What `measure` goes by: Sums' verdicts, and what the pair before was found to be (false: it was not compared).
inline bool ViewStands(const std::vector<int8_t>& verdicts, bool moved_before) { return !moved_before && ViewStill(verdicts); }

// `measure`: the motion a pixel is asked to follow, (x, y) at first. `verdict`: Sums' for its tile. `errors(e_still, e_given)`:
// what standing still and (x, y) leave unexplained of the picture around the pixel (total_motion.hpp WindowErrors).
template <class Errors>
inline void Asked(bool view_stands, int8_t verdict, float& x, float& y, Errors&& errors)
{
    if (!view_stands || (x == 0 && y == 0)) return;
    if (verdict <= 0) {
        float still = 0, given = 0;
        errors(still, given);
        if (still >= given) return;
    }
    x = y = 0;
}

// same_still for one tile: it stands still. In a still view every tile that is the same does, whatever the fit says.
// `fit`: the screen's own motion at the tile's centre, in pixels; negative: there is no fit, and outside a still view nothing
// is overruled.
inline bool Clear(const std::vector<int8_t>& verdicts, int gw, int gh, int tx, int ty, float fit, bool view_still)
{
    const int8_t here = verdicts[size_t(ty) * gw + tx];
    if (here <= 0) return false;
    if (view_still) return true;
    if (fit < 0 || fit > kFitStill) return false;
    int changed = 0, detail = 0;
    for (int k = 0; k < 9; ++k) {
        const int x = tx + k % 3 - 1, y = ty + k / 3 - 1;
        const int8_t v = x < 0 || y < 0 || x >= gw || y >= gh ? int8_t(kUnknown) : verdicts[size_t(y) * gw + x];
        changed += v < 0;
        detail += v == kSameDetail;
    }
    return changed <= 3 && detail > 0;
}

} // namespace na::motion::same
