#pragma once
// What was moving when the Referee voted on a found camera, and the vote on a camera it has dropped
// (2026-12-11, Cort: "The Referee keeps scoring a dropped camera and takes it back once it agrees again").
//
// While a camera has its trust, each pair is measured AGAINST it and says how much the pictures had to
// correct it (core/referee_camera_trust.hpp). Once it is dropped the frame is measured on the pictures
// alone and nothing was asked of the camera any more: a camera that was wrong for a fifth of a second
// (Cort's WWII run of efa62198, pid 35836: 858 pairs agreed, then 12 against in 0.19 s with no trial
// live) stayed dropped for the whole session, and every frame after it had to do without it.
//
// Nothing new is measured for this. The no-camera path already fits one whole-picture movement to the
// pictures (core/screen_motion.hpp: eleven terms, no lens, no matrix from the game), and the camera's
// own matrices are still tracked every frame. The vote asks both, at a fixed grid of places across the
// picture and at the depths the fit has evidence for (sky up to its nearest agreeing sample), where each
// says the picture moved. Where they say the same, the camera describes this picture again.
//
// Only the far group's fit is asked (with a split, the near group is a held weapon, a cockpit or a figure
// in front: it does not move with the world's camera, and the camera is not judged by it). A fit that is
// not one camera's movement (its regions contradict it), or that is not valid, does not vote. A pair in
// which neither says anything moved by more than `moving_px` does not vote either: a still camera agreeing
// with a still picture says nothing about a moving one.
//
// Universal: any game whose camera is found, any picture size, DX11 and DX12 (the same compute_flow).
// Portable, no host calls. VARIANT: camera/kept-scoring-when-dropped
#include "core/screen_motion.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace na::referee {

// The camera of one pair, as the camera route would have reprojected it: one composed current clip ->
// previous clip matrix (row vectors, the same composed matrix the arbiter is given), the raster sample of
// the current picture in its own pixels, and the depth's clear value (0 reversed, 1 not).
struct ShadowCamera {
    bool valid = false;
    float clip_to_previous[16] = {};
    float jitter_px[2] = {0, 0};
    float depth_clear = 1.0f;
};

// What was moving: medians over the places asked, render pixels per frame.
struct Movement {
    bool camera_known = false, picture_known = false;
    unsigned places = 0;           // places both could answer
    float camera_px = 0;           // how far the camera says the picture moved
    float picture_px = 0;          // how far the pictures' own fit says it moved
    float differ_px = 0;           // how far apart the two are
    float camera_dx = 0, camera_dy = 0;   // the camera's movement at the centre of the picture, at the sky
    float picture_dx = 0, picture_dy = 0; // the pictures' at the same place
    float disagree = 0;            // share of the places where the two differ by more than the tolerance
    bool near_layer = false;       // the pictures split into a near group moving by itself (not judged)
};

struct ShadowRules {
    unsigned columns = 8, rows = 5;  // places across the picture (at most 8 x 8), inset by `inset` of each side
    float inset = 0.06f;
    float tolerance_px = 0.5f;       // a place agrees when the two differ by less than this
    float tolerance_share = 0.05f;   // plus this share of the movement there (a fast turn is not held to half a pixel)
    float moving_px = 0.5f;          // a pair votes only when one of the two moved at least this far somewhere
    float min_places = 10;           // places both could answer
};

namespace shadow_detail {
inline float Median(float* v, unsigned n)
{
    if (!n) return 0;
    std::nth_element(v, v + n / 2, v + n);
    return v[n / 2];
}
inline bool CameraAt(const ShadowCamera& cam, uint32_t w, uint32_t h, uint32_t x, uint32_t y, float nearness, float& vx, float& vy)
{
    // The same arithmetic as core/motion_arbiter.cpp ReprojectPixel with the composed matrix and an identity second
    // matrix (that header is not included here: the hosts have their own na::motion types beside it).
    // The fit's e is the depth value's distance from its far end: back to a raw depth value; the sky (the clear
    // value) is reprojected just inside the far end, as there.
    float depth = nearness <= 0.0f ? cam.depth_clear : cam.depth_clear == 0.0f ? nearness : 1.0f - nearness;
    if (depth == cam.depth_clear) depth = cam.depth_clear == 0.0f ? 1e-6f : 0.999999f;
    if (!(depth >= 0.0f && depth <= 1.0f) || !w || !h) return false;
    const float px = float(x) + 0.5f - cam.jitter_px[0], py = float(y) + 0.5f - cam.jitter_px[1];
    const float ndc[4] = {px / float(w) * 2.0f - 1.0f, 1.0f - py / float(h) * 2.0f, depth, 1.0f};
    float clip[4];
    for (int j = 0; j < 4; ++j) {
        clip[j] = 0.0f;
        for (int k = 0; k < 4; ++k) clip[j] += ndc[k] * cam.clip_to_previous[k * 4 + j];
    }
    if (!std::isfinite(clip[3]) || std::fabs(clip[3]) < 1e-20f) return false;
    const float nx = clip[0] / clip[3], ny = clip[1] / clip[3];
    if (!std::isfinite(nx) || !std::isfinite(ny)) return false;
    vx = (nx + 1.0f) * 0.5f * float(w) - px;
    vy = (1.0f - ny) * 0.5f * float(h) - py;
    return std::isfinite(vx) && std::isfinite(vy);
}
} // namespace shadow_detail

// The camera's own movement only (a pair measured against the camera: the log says what it said).
inline Movement CameraMovement(const ShadowCamera& cam, uint32_t w, uint32_t h, const ShadowRules& r = {})
{
    Movement m;
    if (!cam.valid || !w || !h || !r.columns || !r.rows) return m;
    float mag[64];
    unsigned n = 0;
    const unsigned cols = (std::min)(r.columns, 8u), rows = (std::min)(r.rows, 8u);
    for (unsigned j = 0; j < rows; ++j)
        for (unsigned i = 0; i < cols; ++i) {
            const float fx = cols > 1 ? r.inset + (1 - 2 * r.inset) * float(i) / float(cols - 1) : 0.5f;
            const float fy = rows > 1 ? r.inset + (1 - 2 * r.inset) * float(j) / float(rows - 1) : 0.5f;
            float vx, vy;
            if (shadow_detail::CameraAt(cam, w, h, uint32_t(fx * float(w - 1)), uint32_t(fy * float(h - 1)), 0.0f, vx, vy)) mag[n++] = std::hypot(vx, vy);
        }
    float cx, cy;
    if (shadow_detail::CameraAt(cam, w, h, w / 2, h / 2, 0.0f, cx, cy)) { m.camera_dx = cx; m.camera_dy = cy; }
    m.camera_known = n > 0;
    m.camera_px = shadow_detail::Median(mag, n);
    return m;
}

// The vote on a dropped camera: where the camera and the pictures' own fit say the picture moved.
// `fit`: the far group's fit (or the one fit of every depth) of this pair; `fit_not_one`: its regions say
// it is not one camera's movement; `split`: a near group was fitted by itself. Returns the movement;
// `speaks` / `against` say whether the pair votes and which way (against: at least `contradicted` of the
// places disagree, the same share that makes a measured pair speak against a trusted camera).
inline Movement ShadowVote(const ShadowCamera& cam, const motion::screen::Model& fit, bool fit_not_one, bool split, uint32_t w, uint32_t h,
                           float contradicted, bool& speaks, bool& against, const ShadowRules& r = {})
{
    speaks = against = false;
    Movement m;
    m.near_layer = split;
    if (!cam.valid || !w || !h) return m;
    m.camera_known = true;
    if (!fit.valid || fit_not_one) return m;
    m.picture_known = true;
    // The depths the fit has evidence for: the sky, and up to its nearest agreeing sample.
    float depths[3] = {0.0f, 0.5f * fit.nearness_limit, fit.nearness_limit};
    const unsigned nd = fit.nearness_limit > 0.0f ? 3u : 1u;
    constexpr unsigned kMax = 8 * 8 * 3;
    float cam_mag[kMax], pic_mag[kMax], diff[kMax];
    unsigned n = 0, off = 0;
    float most = 0;
    const unsigned cols = (std::min)(r.columns, 8u), rows = (std::min)(r.rows, 8u);
    for (unsigned d = 0; d < nd; ++d)
        for (unsigned j = 0; j < rows; ++j)
            for (unsigned i = 0; i < cols; ++i) {
                const float fx = cols > 1 ? r.inset + (1 - 2 * r.inset) * float(i) / float(cols - 1) : 0.5f;
                const float fy = rows > 1 ? r.inset + (1 - 2 * r.inset) * float(j) / float(rows - 1) : 0.5f;
                const uint32_t x = uint32_t(fx * float(w - 1)), y = uint32_t(fy * float(h - 1));
                float cx, cy, px, py;
                if (!shadow_detail::CameraAt(cam, w, h, x, y, depths[d], cx, cy)) continue;
                motion::screen::Evaluate(fit, float(x) + 0.5f, float(y) + 0.5f, depths[d], w, h, px, py);
                if (!std::isfinite(px) || !std::isfinite(py)) continue;
                const float c = std::hypot(cx, cy), p = std::hypot(px, py), e = std::hypot(cx - px, cy - py);
                most = (std::max)(most, (std::max)(c, p));
                if (e > r.tolerance_px + r.tolerance_share * (std::max)(c, p)) ++off;
                cam_mag[n] = c; pic_mag[n] = p; diff[n] = e; ++n;
            }
    m.places = n;
    if (!n) return m;
    float cx, cy, px, py;
    if (shadow_detail::CameraAt(cam, w, h, w / 2, h / 2, 0.0f, cx, cy)) { m.camera_dx = cx; m.camera_dy = cy; }
    motion::screen::Evaluate(fit, float(w / 2) + 0.5f, float(h / 2) + 0.5f, 0.0f, w, h, px, py);
    m.picture_dx = px; m.picture_dy = py;
    m.disagree = float(off) / float(n);
    m.camera_px = shadow_detail::Median(cam_mag, n);
    m.picture_px = shadow_detail::Median(pic_mag, n);
    m.differ_px = shadow_detail::Median(diff, n);
    speaks = float(n) >= r.min_places && most >= r.moving_px;
    against = speaks && m.disagree >= contradicted;
    return m;
}

} // namespace na::referee
