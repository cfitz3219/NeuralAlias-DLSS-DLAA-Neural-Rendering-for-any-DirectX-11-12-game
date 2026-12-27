// Whose motion does a plain surface have? (VARIANT surface/whose-motion.) The motion arbiter's surface_votes,
// surface_fill and surface_motion (core/motion_arbiter_gpu.cpp) as a CPU reference its tests run on. The two are kept
// in step by hand: same numbers, same order of decisions.
//
// Beside a camera every pixel follows that camera unless the pictures show, at that very pixel, a motion of its own. A
// plain part of a thing can never show that. A weapon in the player's hands, a cockpit, a figure walking before the
// camera: their edges and marks were given their own motion and everything between them the world's, so a turn or a
// zoom read a dark gun barrel from tens of pixels away. Here the parts with detail speak for the surface:
//  - The picture is cut into tiles. In each tile, places with a strong match of a motion of their own vote for "own",
//    places where the pictures confirm the camera vote for "camera", each in its bin of depth (four per octave).
//  - A plain part says nothing alone, but many together do: a faint pattern that fits the camera better than standing
//    still keeps its bin with the camera, where the bin has no surface of its own.
//  - A surface is a run of bins, from near to far, in which own motion is seen at least twice as often as the camera's.
//    A bin that belongs to the camera ends it; so does a gap of an octave without votes.
//  - Its motion is the mean of its votes, only when they agree with each other.
//  - A tile without votes of its own takes the surface of the strongest tile within two tiles. Bins its own votes give
//    to the camera stay with the camera.
// Nothing here is about weapons: which depth, which side of the screen and which motion all come from the votes, and a
// game without such a surface gets none.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace na::motion::surface {

inline constexpr uint32_t kColumns = 32, kRows = 9, kWords = 8, kBins = 128, kVotes = 8;
inline constexpr uint32_t kPlainPlaces = 16, kPlainBetter = 4; // of 16384: a sixteenth of one step of an 8-bit picture
inline constexpr uint32_t kBytes = 2 * kColumns * kRows * kWords * 4; // the tiles as voted, then as filled

// A tile's side in pixels: a multiple of 8, a ninth of the height or more, so that 32 x 9 tiles cover any picture.
constexpr uint32_t TileSize(uint32_t width, uint32_t height)
{
    return ((std::max)((height + kRows - 1) / kRows, (width + kColumns - 1) / kColumns) + 7u) & ~7u;
}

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
// motion confirmed; -0.5 a plain part, with `better` how much better the camera fits there than standing still (both
// asked on every fourth pixel both ways only); 0 nothing.
struct Place {
    float said = 0, better = 0;
    float depth = 0;
    float camera[2] = {}, residual[2] = {}; // full-size pixels, p_previous - p_current
    bool outside = false; // the camera points outside the last picture, which then says nothing about it
};

struct Tile {
    float motion[2] = {};
    uint32_t votes = 0, nearest = 0, farthest = 0; // the surface's bins, both included; votes 0: none
    std::array<uint32_t, 4> camera_bins{};
    bool Holds(uint32_t bin) const { return votes && bin >= farthest && bin <= nearest; }
    bool Cameras(uint32_t bin) const { return (camera_bins[bin >> 5] >> (bin & 31u)) & 1u; }
};

struct Votes {
    std::array<uint32_t, kBins> own{}, camera{}, square{}, apart{};
    std::array<uint32_t, kBins> plain{};
    std::array<int32_t, kBins> x{}, y{}, faint{};

    void Add(const Place& p, float depth_clear)
    {
        if (p.said == 0) return;
        const uint32_t bin = DepthBin(p.depth, depth_clear);
        if (!bin) return;
        if (p.said < 0) {
            if (p.said == -1.f) ++camera[bin];
            else { ++plain[bin]; faint[bin] += int(std::nearbyint(p.better * 16384)); }
            return;
        }
        const float r2 = p.residual[0] * p.residual[0] + p.residual[1] * p.residual[1];
        if (!(r2 >= 1.f) || p.outside) return;
        const float vx = p.camera[0] + p.residual[0], vy = p.camera[1] + p.residual[1];
        if (!(std::fabs(vx) <= 64.f && std::fabs(vy) <= 64.f)) return;
        const int rx = int(std::nearbyint(vx * 4)), ry = int(std::nearbyint(vy * 4));
        ++own[bin];
        x[bin] += int(std::nearbyint(vx * 16));
        y[bin] += int(std::nearbyint(vy * 16));
        square[bin] += uint32_t(rx * rx + ry * ry);
        apart[bin] += uint32_t((std::min)(std::sqrt(r2), 256.f) * 4);
    }

    Tile Decide() const
    {
        Tile out;
        uint32_t n = 0, seen = 0, sq = 0, ap = 0, front = kBins - 1, last = 0;
        int32_t sx = 0, sy = 0;
        for (int b = int(kBins) - 1; b >= 0; --b) {
            const uint32_t mine = b ? own[b] : 0, cam = b ? camera[b] : 0;
            const bool cameras = (cam >= 2 && 8 * cam > mine) ||
                                 (b && mine < kVotes && plain[b] >= kPlainPlaces && faint[b] >= int(kPlainBetter * plain[b]));
            if (cameras) out.camera_bins[uint32_t(b) >> 5] |= 1u << (uint32_t(b) & 31u);
            if (n && (cameras || b == 0 || last - uint32_t(b) > 4)) {
                const float mx = float(sx) / (16.f * n), my = float(sy) / (16.f * n);
                const float spread = std::sqrt((std::max)(float(sq) / (16.f * n) - (mx * mx + my * my), 0.f));
                if (n >= kVotes && n >= 8 * seen && n > out.votes && spread <= 1.f + .1f * float(ap) / (4.f * n)) {
                    out.votes = n; out.nearest = front; out.farthest = last;
                    out.motion[0] = mx; out.motion[1] = my;
                }
                n = seen = sq = ap = 0; sx = sy = 0; front = 0;
            }
            if (cameras) front = 0;
            else if (mine) {
                if (!n && !front) front = (std::min)(uint32_t(b) + 1, kBins - 1);
                n += mine; seen += cam; sq += square[b]; ap += apart[b];
                sx += x[b]; sy += y[b]; last = uint32_t(b);
            } else if (n) seen += cam;
        }
        return out;
    }
};

struct Field {
    uint32_t width = 0, height = 0, tile = 0, columns = 0, rows = 0;
    std::vector<Tile> voted, tiles;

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
            voted[size_t(ty) * columns + tx] = v.Decide();
        }
        tiles = voted;
        for (int ty = 0; ty < int(rows); ++ty) for (int tx = 0; tx < int(columns); ++tx) {
            Tile& mine = tiles[size_t(ty) * columns + tx];
            if (mine.votes) continue;
            const auto camera_bins = mine.camera_bins;
            float most = 0;
            for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x) {
                const int ox = tx + x, oy = ty + y;
                if (ox < 0 || oy < 0 || ox >= int(columns) || oy >= int(rows)) continue;
                const Tile& other = voted[size_t(oy) * columns + ox];
                const float weight = float(other.votes) / float((std::max)(x * x + y * y, 1));
                if (weight > most) { most = weight; mine = other; }
            }
            mine.camera_bins = camera_bins;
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
