// Native DX11 route: real sub-pixel jitter through the game's viewports (the DX12
// host's method, observe/producers.cpp vpj_before_draw). A draw into the scene
// depth with depth test on gets the game's viewports moved by (x, y) render
// pixels (+x right, +y down); the rasterised content moves with them and DLSS is
// told exactly that value. No camera-matrix write, so it does not depend on
// knowing which matrix the game's vertex shader reads.
//
// Portable C++17 (Linux-tested); the D3D11 layer copies viewports in and out.
#pragma once

#include "core/temporal_jitter.hpp"
#include <array>
#include <cstdint>

namespace na::native11 {

struct ViewportRect {
    float x = 0, y = 0, w = 0, h = 0;
};

// Moves `n` viewports by (dx, dy) pixels. A single full-target viewport is first
// widened by `border` pixels on each side: a translation would otherwise
// truncate the coverage and leave a row or column of clear pixels. The border is
// the largest offset the frame's sample can have (core/fold_shading.hpp
// RasterBorder: half a pixel for DLAA, more when the sample spans a block).
// The expansion is centred, so the declared jitter is unchanged; the depth
// attachment and the game's scissor still clip writes.
// Returns the border applied (0: none). Carry this with the executed
// draw, including deferred lists: it is part of the raster projection, not jitter.
inline float JitterViewports(ViewportRect* v, uint32_t n, float dx, float dy, uint32_t target_w, uint32_t target_h,
                             float border = .5f)
{
    if (!v || !n) return 0.f;
    const bool expanded = border > 0.f && n == 1 && target_w && target_h && v[0].x == 0.f && v[0].y == 0.f &&
        v[0].w == static_cast<float>(target_w) && v[0].h == static_cast<float>(target_h);
    if (expanded) {
        v[0].x -= border;
        v[0].y -= border;
        v[0].w += 2.f * border;
        v[0].h += 2.f * border;
    }
    for (uint32_t i = 0; i < n; ++i) {
        v[i].x += dx;
        v[i].y += dy;
    }
    return expanded ? border : 0.f;
}

// VARIANT: jitter11/expanded-raster
// Column-vector VP in the original W x H viewport -> the same unjittered
// geometry as viewport (-border, -border, W + 2 border, H + 2 border). The centre is unchanged; clip X/Y
// scale, while depth and W do not. Apply BEFORE the camera tracker so its
// current, inverse and previous matrices all describe the actual raster grid,
// including the transition back to the original viewport when jitter turns off.
// The separately declared pixel jitter is not scaled or baked into this matrix.
inline std::array<double, 16> RasterViewProjection(std::array<double, 16> vp,
                                                  float border, uint32_t w, uint32_t h)
{
    if (border > 0.f && w && h) {
        const double sx = (double(w) + 2.0 * border) / w, sy = (double(h) + 2.0 * border) / h;
        for (uint32_t c = 0; c < 4; ++c) {
            vp[c] *= sx;
            vp[4 + c] *= sy;
        }
    }
    return vp;
}

// The sample for a phase of a cycle of `positions` (core/fold_shading.hpp JitterCycle: DLAA 16, Quality 20,
// Balanced 24, Performance 32). The same count for R2 and Halton.
// Both stay inside the same [-.5, .5) pixel range.
inline neural_alias::JitterSample DlaaJitterSample(uint32_t phase, bool r2, uint32_t positions = 16, bool fsr = false,
                                                    uint32_t dlss_model = 0)
{
    return neural_alias::scene_jitter(phase, positions, r2, fsr, dlss_model);
}

// Whether a draw is a scene draw for jitter: it writes the selected scene depth with depth test on.
inline bool WantsViewportJitter(bool active, uint64_t bound_depth, uint64_t scene_depth, bool depth_test, uint32_t viewports)
{
    return viewports && neural_alias::SceneDrawTakesJitter(active, bound_depth, scene_depth, depth_test, false);
}

} // namespace na::native11
