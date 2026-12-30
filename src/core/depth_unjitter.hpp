// Scene depth with the raster jitter taken back out, for the GAME'S OWN shader reads of it.
//
// Why (the tester's Sniper Elite Resistance run on 7933efc, 2026-11-18: a ground mark and a lamp's pool
// of light switched on and off with the jitter sample, far away only): viewport jitter moves the
// scene's geometry, and so its depth, by a fraction of a pixel. A game that does not jitter by
// itself does not know that. Its lighting, decal and shadow passes take a pixel's depth and rebuild
// the place in the world along the ray through the pixel's CENTRE, while the depth was measured
// along the nudged ray. On a surface the two differ by j . grad(depth); in distance from the camera
// that is about j * z^2 / (f * h) for ground seen from height h with a lens of f pixels, so
// centimetres nearby and metres far away. A thin decal volume, the edge of a light, a shadow bias:
// each is a threshold on the rebuilt place, and a whole patch crosses it with the jitter.
//
// What this gives: for a jittered depth picture D_j, where D_j(p) = D(p - j) (the picture moved by
// +j pixels, +x right, +y down), the depth the same surface has at the pixel's centre,
//   D'(p) = D_j(p) + j . grad D_j(p).
// Depth as the depth buffer stores it is a straight line across the screen on any flat surface, so
// on a flat surface this is exact, not an approximation. The jittered depth itself is left alone:
// depth tests and the DLAA input keep using it.
//
// The slope, one axis at a time:
//  - on the side the nudge points to, when the surface continues there (the next two samples lie
//    on one line with this one): then the answer lies BETWEEN two samples of the same surface;
//  - else on the other side, when the surface continues there: the surface's line carried on past
//    its edge, which is the depth this pixel's own colour and normal belong to;
//  - else none: the depth stays as it is on that axis (something a pixel or two wide; no worse
//    than without this).
// "Continues" = the second difference is small against the first (`curve`), or below what the
// number format can tell apart (`noise`, a fraction of the depth's size). Past the picture's border
// nothing continues: a repeated border sample would look like a surface with no slope.
// Known limit: where two surfaces meet at an angle (a wall's foot) the one line of pixels on the
// fold can be judged as continuing onto the other surface; the error there is at most
// |j| * curve of the local slope, against |j| of it with no correction.
//
// The card's program (host_dx12/scale/depth_unjitter.cpp) is kept in step with this by hand.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace na::depth::unjitter {

struct Params {
    float curve = 0.25f;              // second difference allowed, as a share of the first
    float noise = 1.0f / 1048576.0f;  // ... or as a share of the depth's own size (8 float steps)
    // VARIANT: depth-reads/whole-pixels-read-on (off: depth-reads/registered-with-colour, the rule since 2026-12-11).
    // A nudge of over half a pixel (a level shaded in blocks: up to a pixel and a half) can be taken out two ways.
    // Reading its whole pixels on, D_j(p + n), gives the depth picture as it would be with no nudge at all: every
    // outline moves by n pixels. The game's passes that read this depth lay their result (atmosphere, lighting)
    // over a colour picture that still HAS the nudge, pixel for pixel, so the result's outlines then sit n pixels
    // off the colour's, differently each frame: in the tester's WWII runs of 2026-12-11 the distant scenery, whose
    // colour is mostly atmosphere, stopped following the jitter while its depth followed it, at levels most of
    // all. Carrying the whole nudge along the surface's slope keeps every pixel on its own surface (registered
    // with the colour) and is just as exact on a flat surface, where depth is a straight line across the screen.
    bool whole_pixels = false;
};

// The slope of depth per +1 pixel at sample `c`, from the samples at -2, -1, +1, +2 on one axis.
// `j` is the nudge on that axis; its sign picks the side that is tried first. `minus_inside` /
// `plus_inside`: both samples of that side lie inside the picture.
inline float Slope(float m2, float m1, float c, float p1, float p2, float j, const Params& p = {}, bool minus_inside = true,
    bool plus_inside = true)
{
    if (j == 0.0f) return 0.0f;
    const float floor_ = p.noise * (std::max)({std::fabs(c), std::fabs(m1), std::fabs(p1)});
    const auto continues = [&](float n1, float n2) {
        const float first = n1 - c, second = c - 2.0f * n1 + n2;
        return std::fabs(second) <= (std::max)(p.curve * std::fabs(first), floor_);
    };
    const bool plus = plus_inside && continues(p1, p2), minus = minus_inside && continues(m1, m2);
    const float g_plus = p1 - c, g_minus = c - m1;
    if (j > 0.0f) return plus ? g_plus : minus ? g_minus : 0.0f;
    return minus ? g_minus : plus ? g_plus : 0.0f;
}

// One pixel of a w x h row-major depth picture.
inline float Pixel(const float* d, int w, int h, int x, int y, float jx, float jy, const Params& p = {})
{
    const auto at = [&](int sx, int sy) {
        return d[static_cast<size_t>((std::clamp)(sy, 0, h - 1)) * w + (std::clamp)(sx, 0, w - 1)];
    };
    // A nudge of more than half a pixel (a level shaded in blocks moves the picture by up to a pixel and a
    // half: core/fold_shading.hpp). With `whole_pixels`: its whole pixels are taken by reading that many
    // pixels on, D(p) = D_j(p + n + f), and only the rest f, at most half a pixel, is carried along the slope.
    // Without (the rule): the whole nudge is carried along the slope, so the pixel keeps its own surface. Below
    // half a pixel n is 0 and the two are the same. (Until 2026-12-10 the DX11 route refused any nudge over half a pixel:
    // at Performance three frames in four read the uncorrected depth, the fourth the corrected one.)
    const int nx = p.whole_pixels ? static_cast<int>(std::floor(jx + 0.5f)) : 0;
    const int ny = p.whole_pixels ? static_cast<int>(std::floor(jy + 0.5f)) : 0;
    // At the picture's edge fewer whole pixels can be read on: only those actually taken leave the nudge.
    const int tx = (std::clamp)(x + nx, 0, w - 1), ty = (std::clamp)(y + ny, 0, h - 1);
    jx -= static_cast<float>(tx - x); jy -= static_cast<float>(ty - y);
    x = tx; y = ty;
    const float c = at(x, y);
    const float gx = Slope(at(x - 2, y), at(x - 1, y), c, at(x + 1, y), at(x + 2, y), jx, p, x >= 2, x + 2 < w);
    const float gy = Slope(at(x, y - 2), at(x, y - 1), c, at(x, y + 1), at(x, y + 2), jy, p, y >= 2, y + 2 < h);
    return (std::clamp)(c + jx * gx + jy * gy, 0.0f, 1.0f);
}

// VARIANT: depth-reads/copy-keeps-grid
// Which depth a draw that READS the scene depth is given: the corrected one above, or the game's own.
//
// Why (Battlefield 4 with the MSAA override, 2026-12-29: a ceiling lamp vanished and came back with
// the 16-step jitter cycle, a severe flashing; gone with MSAA off): a game that draws its scene
// multisampled can go on drawing it against a SECOND, one-sample depth buffer, made by a full-screen
// pass that reads the multisampled depth and writes the second one. The draws tested against that
// second depth take the frame's sample like every scene draw. Handed the corrected depth, the pass
// wrote a depth WITHOUT the nudge, and the nudged draws were then tested against it: a lamp a
// centimetre under the ceiling passed on some samples and failed on others.
//
// The rule: a draw that writes a depth buffer whose own depth tests are made on the frame's sample
// is a copy of the scene depth FOR depth tests, and depth tests keep the jittered depth (above). It
// is given the game's own depth. Every other reader keeps the corrected depth: a depth written for
// draws left on the game's grid (no sample) wants the depth with the nudge taken out, as before.
struct DepthReadDraw {
    bool writes_depth = false;               // a depth buffer is bound for writing: test on, writes on, not read-only
    bool written_depth_takes_sample = false; // draws tested against that depth buffer take the frame's sample
};
constexpr bool GameDepthForReader(const DepthReadDraw& d) { return d.writes_depth && d.written_depth_takes_sample; }

} // namespace na::depth::unjitter
