#pragma once
// VARIANT: overlays/places-glide: where a game put a flat piece of its interface, from what it handed the card for that one
// draw: the flat matrix in its constants (a scale and a place, in either of the two orders matrices are kept in) and, where
// the game writes the vertices itself, the vertices. Shared by DX11 (native11/gliding.cpp) and DX12 (j2/gliding12.cpp).
#include <cmath>
#include <cstdint>
#include <cstring>

#include "core/gliding_places.hpp"

namespace neural_alias {

struct FlatMatrix { float xx = 1, xy = 0, xw = 0, yx = 0, yy = 1, yw = 0; };

// 16 numbers that place something flat on the screen: no perspective, a scale, and a place on or near the screen.
inline bool ReadFlat(const float* m, FlatMatrix& out)
{
    for (int i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return false;
    if (m[15] != 1.f) return false;
    FlatMatrix f;
    if (m[3] == 0 && m[7] == 0 && m[11] == 0) f = {m[0], m[4], m[12], m[1], m[5], m[13]};
    else if (m[12] == 0 && m[13] == 0 && m[14] == 0) f = {m[0], m[1], m[3], m[4], m[5], m[7]};
    else return false;
    const auto scale = [](float a, float b) { const float s = std::hypot(a, b); return s > 1e-7f && s <= 8.f; };
    if (!scale(f.xx, f.xy) || !scale(f.yx, f.yy) || std::fabs(f.xw) > 16.f || std::fabs(f.yw) > 16.f) return false;
    if (f.xx == 1 && f.yy == 1 && !f.xy && !f.yx && !f.xw && !f.yw) return false; // says nothing
    out = f;
    return true;
}

constexpr uint32_t kFlatBytes = 256; // of each constant block: a draw's own matrix stands at its head

// The matrix that puts a draw on the screen, out of all the blocks it was given. An object's own matrix in the world is flat,
// too, and stays bound from earlier: one that counts in pixels of the screen is the one, any other only without such a one.
struct FlatSearch {
    FlatSearch(float viewport_width, float viewport_height) : width(viewport_width), height(viewport_height) {}
    float width, height;
    FlatMatrix best;
    bool any = false, sure = false;
    bool Look(const void* bytes, uint32_t size)
    {
        float m[16];
        for (uint32_t at = 0; !sure && at + sizeof m <= size && at + sizeof m <= kFlatBytes; at += 16) {
            std::memcpy(m, static_cast<const uint8_t*>(bytes) + at, sizeof m);
            FlatMatrix f;
            if (!ReadFlat(m, f)) continue;
            const float x = std::hypot(f.xx, f.xy) * width * .5f, y = std::hypot(f.yx, f.yy) * height * .5f;
            const bool pixels = x > .05f && x < 16.f && y > .05f && y < 16.f;
            if (pixels || !any) best = f;
            any = true;
            sure = pixels;
        }
        return sure;
    }
};

// The vertices of a draw to look at: its first, middle and last. An index list the game never writes counts through
// quads (four vertices, six indices) or starts at the vertex the draw names.
struct VertexSpan {
    uint64_t at[3]{};
    bool ok = false;
    VertexSpan(bool indexed, uint32_t count, uint32_t start, int32_t base)
    {
        if (!count) return;
        int64_t first = start, n = count;
        if (indexed) { if (count % 6 || start % 6) { first = base; n = 1; } else { first = int64_t(base) + start / 6 * 4; n = count / 6 * 4; } }
        if (first < 0) return;
        at[0] = uint64_t(first); at[1] = uint64_t(first + n / 2); at[2] = uint64_t(first + n - 1);
        ok = true;
    }
};

struct PlacedDraw {
    uint64_t name = 0;                       // the programs, the picture and the number of vertices, mixed
    float vx = 0, vy = 0, vw = 0, vh = 0;    // the viewport
    FlatMatrix matrix;
    float vertex[3][2]{};                    // first, middle and last, where `vertices`
    bool vertices = false;
    bool vertices_due = false;               // the draw has vertices that can be read: then a place without them is no place
};

inline uint64_t MixName(uint64_t h, uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); return h * 0xBF58476D1CE4E5B9ull; }

// Its place in pixels, and its name for GlidingPlaces. Parts that lie elsewhere inside one draw than a picture ago (many
// things written into one draw, each on its own unit) make another name: such a draw cannot be moved as one.
inline bool PlaceOf(const PlacedDraw& d, uint64_t& name, float& px, float& py)
{
    // Without its vertices a draw is named by its matrix alone, a name many pieces share: a picture in which they could
    // not be read would match them to each other and count false hops.
    if (d.vertices_due && !d.vertices) return false;
    float x[3], y[3];
    const int n = d.vertices ? 3 : 1;
    for (int i = 0; i < n; ++i) {
        const float u = d.vertices ? d.vertex[i][0] : 0.f, v = d.vertices ? d.vertex[i][1] : 0.f;
        x[i] = d.vx + (d.matrix.xx * u + d.matrix.xy * v + d.matrix.xw + 1) * .5f * d.vw;
        y[i] = d.vy + (1 - d.matrix.yx * u - d.matrix.yy * v - d.matrix.yw) * .5f * d.vh;
        if (!std::isfinite(x[i]) || !std::isfinite(y[i])) return false;
    }
    if (x[0] < -d.vw || x[0] > 2 * d.vw || y[0] < -d.vh || y[0] > 2 * d.vh) return false;
    name = MixName(d.name, uint64_t(int64_t(std::lround(d.matrix.xx * d.vw * 64))) << 32 ^ uint32_t(std::lround(d.matrix.yy * d.vh * 64)));
    for (int i = 1; i < n; ++i) {
        const float dx = std::clamp(x[i] - x[0], -1e6f, 1e6f), dy = std::clamp(y[i] - y[0], -1e6f, 1e6f);
        name = MixName(name, uint64_t(int64_t(std::floor(dx * 4 + .5f))) << 32 ^ uint32_t(int32_t(std::floor(dy * 4 + .5f))));
    }
    px = x[0]; py = y[0];
    return true;
}

// For the log, since the last line of it.
struct GlideTally {
    uint64_t draws = 0, without_matrix = 0, unread = 0, instanced = 0, with_vertices = 0, places = 0, moved = 0, pictures = 0;
};

} // namespace neural_alias
