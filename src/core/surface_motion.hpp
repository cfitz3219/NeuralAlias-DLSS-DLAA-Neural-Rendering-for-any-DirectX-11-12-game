// Whose motion does a plain surface have? (VARIANT surface/whose-motion.) The motion arbiter's surface_votes,
// surface_fill, surface_verify and surface_motion (core/motion_arbiter_gpu.cpp) as a CPU reference its tests run on. The two are kept
// in step by hand: same numbers, same order of decisions.
//
// Beside a camera every pixel follows that camera unless the pictures show, at that very pixel, a motion of its own. A
// plain part of a thing can never show that. A weapon in the player's hands, a cockpit, a figure walking before the
// camera: their edges and marks were given their own motion and everything between them the world's, so a turn or a
// zoom read a dark gun barrel from tens of pixels away. Here the parts with detail speak for the surface:
//  - The picture is cut into tiles. In each tile, places with a strong match of a motion of their own vote for "own",
//    places where the pictures confirm the camera vote for "camera", each in its bin of depth (four per octave).
//    A match beside something clearly nearer is the edge of that nearer thing, and no vote for what lies behind it.
//  - A plain part says nothing alone, but many together do: a faint pattern that fits the camera better than standing
//    still (than places beside it, where the camera itself stands still) keeps its bin with the camera, where the bin
//    has no surface of its own.
//  - A surface is a run of bins, from near to far, in which own motion is seen at least twice as often as the camera's.
//    A bin that belongs to the camera ends it; so does a gap of an octave without votes.
//    A thing's plain parts reach a little farther and nearer than its marks do.
//  - Its motion is the mean of its votes, only when they agree with each other.
//  - Two kinds of surfaces do not stand on their own (Field::Stands). One with few votes at a distance where two tiles
//    around it see the camera's motion confirmed is a wrong search beside a moving edge. One where the camera points
//    outside the last picture (nothing there could have spoken for the camera) needs a tile near it that moves alike.
//  - A tile without votes of its own takes the surface of the strongest tile within two tiles. Bins its own votes give
//    to the camera stay with the camera.
//  - The votes come from the places with detail; the motion goes to the others. So it is compared with the camera's on
//    the two pictures at the places that receive it, and a distance where the camera explains them better goes back to
//    the camera in that tile (Field::Check; the shader's surface_verify).
// Nothing here is about weapons: which depth, which side of the screen and which motion all come from the votes, and a
// game without such a surface gets none.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace na::motion::surface {

inline constexpr uint32_t kColumns = 32, kRows = 9, kWords = 8, kBins = 128;
inline constexpr uint32_t kPlainPlaces = 16, kPlainBetter = 4; // of 16384: a sixteenth of one step of an 8-bit picture
inline constexpr uint32_t kStrayShare = 16; // of its votes: so few at an end of the range do not say where a surface lies
inline constexpr int kEdgeReach = 4; // pixels
inline constexpr float kEdgeNearer = 1.5f; // times: less is the shape of the thing itself
inline constexpr int kNearBins = 4, kFarBins = 2; // a thing reaches this much nearer and farther than its marks, up to a bin of the camera
inline constexpr float kAlike = 4.f; // pixels between tiles that see one thing
inline constexpr uint32_t kFitAlone = 8, kFitWorse = 18, kFitStep = 4; // Field::Check: places for a bin of its own; of 16; of 4096 a place
inline constexpr uint32_t kBytes = 2 * kColumns * kRows * kWords * 4; // the tiles as voted, then as filled

// A tile's side in pixels: a multiple of 8, a ninth of the height or more, so that 32 x 9 tiles cover any picture.
constexpr uint32_t TileSize(uint32_t width, uint32_t height)
{
    return ((std::max)((height + kRows - 1) / kRows, (width + kColumns - 1) / kColumns) + 7u) & ~7u;
}

// Votes a surface needs in a tile: one of 64 places asked and never below 40; a wrong block of the flow makes 16.
constexpr uint32_t VotesNeeded(uint32_t tile) { return (std::max)(40u, tile * tile / 256u); }

// Four bins per octave of distance from clear depth. Nearer is higher, 0 says nothing (sky, or no depth).
inline uint32_t DepthBin(float depth, float depth_clear)
{
    if (!std::isfinite(depth) || depth <= 0.f || depth >= 1.f) return 0;
    const float d = depth_clear == 0.f ? depth : 1.f - depth;
    uint32_t bits;
    std::memcpy(&bits, &d, sizeof bits);
    return uint32_t((std::clamp)(int(bits >> 21) - 96 * 4, 0, int(kBins) - 1));
}

// One place asked (every second pixel both ways). said: > 0 a strong match with a motion of its own; -1 the camera's
// motion confirmed; -0.5 a plain part, with `better` how much better the camera fits there than standing still, or places beside it (both
// asked on every fourth pixel both ways only); within 1/32 of 0 the same of a plain part with a measurement of its own,
// a sixteenth of `better`; else above 0 and below 0.5 a refused match that fits, 0 nothing.
struct Place {
    float said = 0, better = 0;
    float depth = 0;
    float camera[2] = {}, residual[2] = {}; // full-size pixels, p_previous - p_current
    bool behind = false; // something clearly nearer stands within the pixels that the match compared (BesideNearer)
    bool outside = false; // the camera points outside the last picture: nothing here could have spoken for it
};

// depth(x, y) of the whole picture.
template <typename F> bool BesideNearer(int px, int py, int width, int height, float depth_clear, F&& depth)
{
    const auto near_ness = [&](int x, int y) { const float d = depth(x, y); return depth_clear == 0.f ? d : 1.f - d; };
    const float far_limit = kEdgeNearer * near_ness(px, py);
    for (int i = 0; i < 9; ++i) {
        const int x = px + (i % 3 - 1) * kEdgeReach, y = py + (i / 3 - 1) * kEdgeReach;
        if (x < 0 || y < 0 || x >= width || y >= height) continue;
        if (near_ness(x, y) > far_limit) return true;
    }
    return false;
}

struct Tile {
    float motion[2] = {};
    uint32_t votes = 0, nearest = 0, farthest = 0; // the surface's bins, both included; votes 0: none
    uint32_t voted_near = 0, voted_far = 0;        // the bins where the votes lie
    bool outside = false;                          // most of the votes lie where the camera points outside the last picture
    std::array<uint32_t, 4> camera_bins{};
    bool Holds(uint32_t bin) const { return votes && bin >= farthest && bin <= nearest; }
    bool Cameras(uint32_t bin) const { return (camera_bins[bin >> 5] >> (bin & 31u)) & 1u; }
};

struct Votes {
    std::array<uint32_t, kBins> own{}, camera{}, square{}, apart{};
    std::array<uint32_t, kBins> plain{}, outside{};
    std::array<int32_t, kBins> x{}, y{}, rough_x{}, rough_y{}, faint{};

    void Add(Place p, float depth_clear)
    {
        if (p.said != 0 && std::fabs(p.said) < 1.f / 32) { p.better = 16 * p.said; p.said = -.5f; }
        if (p.said == 0 || (p.said > 0 && p.said < .5f)) return; // a refused match is no vote
        const uint32_t bin = DepthBin(p.depth, depth_clear);
        if (!bin) return;
        if (p.said < 0) {
            if (p.said == -1.f) ++camera[bin];
            else { ++plain[bin]; faint[bin] += int(std::nearbyint(p.better * 16384)); }
            return;
        }
        const float r2 = p.residual[0] * p.residual[0] + p.residual[1] * p.residual[1];
        if (!(r2 >= 1.f) || p.behind) return;
        const float vx = p.camera[0] + p.residual[0], vy = p.camera[1] + p.residual[1];
        if (!(std::fabs(vx) <= 64.f && std::fabs(vy) <= 64.f)) return;
        const int rx = int(std::nearbyint(vx * 4)), ry = int(std::nearbyint(vy * 4));
        ++own[bin];
        outside[bin] += p.outside;
        x[bin] += int(std::nearbyint(vx * 16));
        y[bin] += int(std::nearbyint(vy * 16));
        rough_x[bin] += rx; rough_y[bin] += ry;
        square[bin] += uint32_t(rx * rx + ry * ry);
        apart[bin] += uint32_t((std::min)(std::sqrt(r2), 256.f) * 4);
    }

    Tile Decide(uint32_t needed) const
    {
        Tile out;
        uint32_t n = 0, seen = 0, sq = 0, ap = 0, off = 0;
        int first = 0, last = 0, limit = int(kBins) - 1; // the run lies between first and last; limit: how near it may reach
        int32_t sx = 0, sy = 0, rsx = 0, rsy = 0;
        for (int b = int(kBins) - 1; b >= 0; --b) {
            const uint32_t mine = b ? own[b] : 0, cam = b ? camera[b] : 0;
            const bool cameras = (cam >= 2 && 8 * cam > mine) ||
                                 (b && mine < needed && plain[b] >= kPlainPlaces && faint[b] >= int(kPlainBetter * plain[b]));
            if (cameras) out.camera_bins[uint32_t(b) >> 5] |= 1u << (uint32_t(b) & 31u);
            if (n && (cameras || b == 0 || last - b > 4)) {
                const float mx = float(sx) / (16.f * n), my = float(sy) / (16.f * n);
                const float qx = float(rsx) / (4.f * n), qy = float(rsy) / (4.f * n); // the same rounded numbers as the squares
                const float spread = std::sqrt((std::max)(float(sq) / (16.f * n) - (qx * qx + qy * qy), 0.f));
                if (n >= needed && n >= 8 * seen && n > out.votes && spread <= 1.f + .1f * float(ap) / (4.f * n)) {
                    out.votes = n;
                    out.nearest = uint32_t((std::min)(first + kNearBins, limit)); out.farthest = uint32_t((std::max)(last - kFarBins, b + 1));
                    out.voted_near = uint32_t(first); out.voted_far = uint32_t(last); out.outside = 2 * off > n;
                    out.motion[0] = mx; out.motion[1] = my;
                }
                n = seen = sq = ap = off = 0; sx = sy = rsx = rsy = 0; limit = b + 1;
            }
            if (cameras) limit = b - 1;
            else if (mine) {
                if (!n) first = b;
                n += mine; seen += cam; sq += square[b]; ap += apart[b]; off += outside[b];
                sx += x[b]; sy += y[b]; rsx += rough_x[b]; rsy += rough_y[b]; last = b;
            } else if (n) seen += cam;
        }
        if (out.votes) Trim(out);
        return out;
    }

    // One stray vote at the end of a run made the range a bin wider, and then a tile beside it that holds the bin of all
    // the other votes for the camera was no longer enough to object (Field::Stands): still ground followed a hand
    // (saved recordings, 2026-12-29). The range is where the votes really lie.
    void Trim(Tile& t) const
    {
        const uint32_t stray = t.votes / kStrayShare;
        for (uint32_t count = own[t.voted_near]; t.voted_near > t.voted_far && count <= stray;) count += own[--t.voted_near];
        for (uint32_t count = own[t.voted_far]; t.voted_near > t.voted_far && count <= stray;) count += own[++t.voted_far];
    }
};

struct Field {
    uint32_t width = 0, height = 0, tile = 0, columns = 0, rows = 0;
    std::vector<Tile> voted, tiles;

    // Does the surface that this tile voted for stand?
    bool Stands(int tx, int ty) const
    {
        const Tile& mine = voted[size_t(ty) * columns + tx];
        if (!mine.votes) return false;
        const bool few = mine.votes < 4 * VotesNeeded(tile);
        if (!few && !mine.outside) return true;
        uint32_t against = 0;
        bool backed = !mine.outside;
        for (int y = -2; y <= 2; ++y) for (int x = -3; x <= 3; ++x) {
            const int ox = tx + x, oy = ty + y;
            if ((!x && !y) || ox < 0 || oy < 0 || ox >= int(columns) || oy >= int(rows)) continue;
            const Tile& other = voted[size_t(oy) * columns + ox];
            if (few && std::abs(x) <= 1 && std::abs(y) <= 1) {
                uint32_t held = 0;
                for (uint32_t b = mine.voted_far; b <= mine.voted_near; ++b) held += other.Cameras(b);
                against += 2 * held >= mine.voted_near - mine.voted_far + 1;
            }
            backed |= !other.outside && other.Holds(mine.voted_far) &&
                      std::hypot(other.motion[0] - mine.motion[0], other.motion[1] - mine.motion[1]) <= kAlike;
        }
        return backed && against < 2;
    }

    // place(x, y) -> Place of a full-size pixel.
    template <typename F> void Build(uint32_t w, uint32_t h, float depth_clear, F&& place)
    {
        width = w; height = h; tile = TileSize(w, h);
        columns = (w + tile - 1) / tile; rows = (h + tile - 1) / tile;
        voted.assign(size_t(columns) * rows, {});
        for (uint32_t ty = 0; ty < rows; ++ty) for (uint32_t tx = 0; tx < columns; ++tx) {
            Votes v;
            for (uint32_t y = ty * tile; y < (std::min)((ty + 1) * tile, h); y += 2)
                for (uint32_t x = tx * tile; x < (std::min)((tx + 1) * tile, w); x += 2) v.Add(place(x, y), depth_clear);
            voted[size_t(ty) * columns + tx] = v.Decide(VotesNeeded(tile));
        }
        tiles = voted;
        for (int ty = 0; ty < int(rows); ++ty) for (int tx = 0; tx < int(columns); ++tx) {
            Tile& mine = tiles[size_t(ty) * columns + tx];
            if (Stands(tx, ty)) continue;
            const auto camera_bins = mine.camera_bins;
            mine = {};
            float most = 0;
            for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) {
                const int ox = tx + x, oy = ty + y;
                if (ox < 0 || oy < 0 || ox >= int(columns) || oy >= int(rows)) continue;
                const Tile& other = voted[size_t(oy) * columns + ox];
                const float weight = float(other.votes) / float((std::max)(x * x + y * y, 1));
                if (weight > most && Stands(ox, oy)) { most = weight; mine = other; }
            }
            mine.camera_bins = camera_bins;
        }
    }

    // error(x, y, surface's motion or nullptr for the camera's) -> mean difference of the two pictures around that place, 0 to 1;
    // below 0: this place does not take the surface's motion, or cannot be compared.
    // Up to 256 places a tile, as many as the shader asks.
    template <typename F, typename D> void Check(float depth_clear, const float camera[2], D&& depth, F&& error)
    {
        const std::vector<Tile> filled = tiles;
        for (uint32_t ty = 0; ty < rows; ++ty) for (uint32_t tx = 0; tx < columns; ++tx) {
            if (!filled[size_t(ty) * columns + tx].votes) continue;
            struct Sum { uint32_t places = 0, surface = 0, camera = 0; };
            std::array<Sum, kBins> sums{};
            for (uint32_t i = 0; i < 256; ++i) {
                const uint32_t x = tx * tile + ((i % 16) * tile + tile / 2) / 16, y = ty * tile + ((i / 16) * tile + tile / 2) / 16;
                float v[2];
                if (x >= width || y >= height || !Motion(x, y, depth(x, y), depth_clear, camera, v)) continue;
                const float a = error(x, y, v), b = error(x, y, static_cast<const float*>(nullptr));
                if (a < 0 || b < 0) continue;
                Sum& s = sums[DepthBin(depth(x, y), depth_clear)];
                ++s.places;
                s.surface += uint32_t(std::nearbyint((std::min)(a, 1.f) * 4096));
                s.camera += uint32_t(std::nearbyint((std::min)(b, 1.f) * 4096));
            }
            const auto worse = [](const Sum& s) { return s.places && 16 * s.surface > kFitWorse * s.camera + 16 * kFitStep * s.places; };
            Sum few;
            for (const Sum& s : sums) if (s.places < kFitAlone) { few.places += s.places; few.surface += s.surface; few.camera += s.camera; }
            Tile& mine = tiles[size_t(ty) * columns + tx];
            for (uint32_t b = 1; b < kBins; ++b)
                if (sums[b].places && worse(sums[b].places >= kFitAlone ? sums[b] : few)) mine.camera_bins[b >> 5] |= 1u << (b & 31u);
        }
    }

    // The motion of the surface this pixel lies on, where that surface disproved the camera.
    bool Motion(uint32_t px, uint32_t py, float depth, float depth_clear, const float camera[2], float out[2]) const
    {
        const Tile& here = tiles[size_t(py / tile) * columns + px / tile];
        const uint32_t bin = DepthBin(depth, depth_clear);
        if (!bin || !here.Holds(bin) || here.Cameras(bin)) return false;
        const float apart = std::hypot(here.motion[0] - camera[0], here.motion[1] - camera[1]);
        if (apart < 1.f) return false;
        const float mx = (float(px) + .5f) / float(tile) - .5f, my = (float(py) + .5f) / float(tile) - .5f;
        const int fx = int(std::floor(mx)), fy = int(std::floor(my));
        float total = 0, sum[2] = {};
        for (int i = 0; i < 4; ++i) {
            const int ox = fx + (i & 1), oy = fy + (i >> 1);
            if (ox < 0 || oy < 0 || ox >= int(columns) || oy >= int(rows)) continue;
            const Tile& other = tiles[size_t(oy) * columns + ox];
            if (!other.Holds(bin) || std::hypot(other.motion[0] - here.motion[0], other.motion[1] - here.motion[1]) > (std::max)(2.f, .25f * apart)) continue;
            const float u = mx - float(fx), v = my - float(fy);
            const float weight = ((i & 1) ? u : 1 - u) * ((i >> 1) ? v : 1 - v);
            sum[0] += weight * other.motion[0]; sum[1] += weight * other.motion[1];
            total += weight;
        }
        out[0] = total > 0 ? sum[0] / total : here.motion[0];
        out[1] = total > 0 ? sum[1] / total : here.motion[1];
        return true;
    }
};

} // namespace na::motion::surface
