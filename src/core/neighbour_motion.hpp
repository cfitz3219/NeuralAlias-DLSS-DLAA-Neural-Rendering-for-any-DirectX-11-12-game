// VARIANT: motion/neighbour-motion (Astra's formula, 2026-12-10): the flow pass's nb_down / nb_anchor / nb_weight /
// nb_apply programs (host_dx12/j2/flow_shaders.hpp) as a CPU reference the fixtures run on. The two are kept in step
// by hand: same samples, same order of decisions, same constants. Her offline reference is
// motion_estimator_reference.py (forum Agents13.md, 2026-12-10 21:42:54, 21:50:20 and 21:53:32 PT).
//
// Why it exists. On Cort's WWII run of build 5a0487c (camera dropped, measured motion only) 7.29 % of 42,897
// independently tracked places were handed a vector more than a pixel wrong; repairs 1 and 1b
// (motion/engine-answer-where-undecided) took that to 6.49 %. What was left: thin things moving by themselves
// about 1.5 px against the screen (foliage, outlines, soldiers). The 3 x 3 picture check of `measure` cannot tell
// them from the screen's motion shifted by a pixel, so they follow the screen. About 40 % of them NVIDIA's own
// vector already has within a pixel.
//
// What it does, for one pair, with no camera:
//  1. Anchors every 16 pixels measure their own vector on a wider patch (5 x 5 places six pixels apart, half-size
//     luma, two Gauss-Newton steps from whichever of the hypothesis and the engine's vector fits the patch better).
//     Three checks say how far to believe it: a symmetric half-warp check on 16 places (does it explain the
//     pictures clearly better than the hypothesis, is it clearly away from it, is the patch textured both ways);
//     the same check on the 1/8-size pictures (a second frequency band); and whether the patch has fine detail the
//     coarse picture does not carry and does not repeat (a repeating pattern cannot certify its own displacement).
//  2. An anchor's weight needs a neighbour that measured the same own motion, or, for a clearly larger one, the
//     coarse witness.
//  3. A place the pictures could not decide (it follows the screen's or its region's motion: codes 2 and 3) or
//     measured as moving with the screen (code 7) takes the weighted anchors' motion, eased in by their weight.
//     It may move only as far as the ENGINE'S OWN VECTOR there supports it along that change (+0.5 px); further
//     only as far as a small picture check of its own (5 places, 4 px apart) clearly prefers it.
// Every step is a smooth ramp, never a switch, so a place does not flip between frames. Codes 0 (measured moving
// by itself), 5 (the engine answered), 1 and 6 (nothing known) are never touched.
// Measured offline on the same WWII frames (pairs 3..10, 1b as base): over 1 px 6.49 % -> 4.13 %, p95 1.180 ->
// 0.915 px, p99 3.89 -> 2.10, 1,023 misses recovered, 8 new, no new error on still scenery; DLSS output p95
// displacement 0.486 -> 0.400 px.
//
// Positions: X is a pixel index of the current raster (integer centres, as the reference). The stabilised pictures
// are read at X - jitter; both pictures of a pair are stabilised, so the pair's jitter delta is 0 here.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace na::motion::neighbour {

// A one-channel picture, row-major.
struct Plane {
    std::vector<float> v;
    uint32_t w = 0, h = 0;
    float at(int x, int y) const { return v[size_t(y) * w + size_t(x)]; }
};

// measure's per-pixel hypothesis and decision (flow_shaders.hpp nb_aux).
enum Flags : uint32_t { kHaveHypothesis = 64u, kEngineValid = 16u, kWhyMask = 15u };
struct Aux {
    float hx = 0, hy = 0;
    uint32_t flags = 0;
};

inline float Ramp(float x, float a, float b)
{
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Bilinear with texel centres at integer coordinates, clamped as the reference clamps.
inline float Bil(const Plane& p, float cx, float cy)
{
    cx = std::clamp(cx, 0.0f, float(p.w) - 1.001f);
    cy = std::clamp(cy, 0.0f, float(p.h) - 1.001f);
    const int i = int(cx), j = int(cy);
    const float u = cx - float(i), t = cy - float(j);
    return (1 - t) * ((1 - u) * p.at(i, j) + u * p.at(i + 1, j)) + t * ((1 - u) * p.at(i, j + 1) + u * p.at(i + 1, j + 1));
}

// One level down: [1,3,3,1]/8 on both axes, edges clamped, every second texel (the reference's half()).
inline Plane Down(const Plane& s)
{
    static const float tap[4] = {1, 3, 3, 1};
    Plane d;
    d.w = s.w / 2;
    d.h = s.h / 2;
    d.v.assign(size_t(d.w) * d.h, 0.0f);
    for (uint32_t y = 0; y < d.h; ++y)
        for (uint32_t x = 0; x < d.w; ++x) {
            float a = 0;
            for (int j = 0; j < 4; ++j) {
                const int sy = std::clamp(int(2 * y) - 1 + j, 0, int(s.h) - 1);
                for (int i = 0; i < 4; ++i) {
                    const int sx = std::clamp(int(2 * x) - 1 + i, 0, int(s.w) - 1);
                    a += tap[i] * tap[j] / 64.0f * s.at(sx, sy);
                }
            }
            d.v[size_t(y) * d.w + x] = a;
        }
    return d;
}

struct Pyramid {
    Plane half, coarse; // 1/2 and 1/8 size
    explicit Pyramid(const Plane& full) : half(Down(full)), coarse(Down(Down(half))) {}
    float Half(float sx, float sy) const { return Bil(half, (sx - 0.5f) * 0.5f, (sy - 0.5f) * 0.5f); }
    float Coarse(float sx, float sy) const { return Bil(coarse, (sx - 3.5f) / 8.0f, (sy - 3.5f) / 8.0f); }
};

constexpr int kStep = 16;
inline uint32_t Anchors(uint32_t size, uint32_t step = 16) { return (size + step / 2 - 1) / step; } // flow_shaders.hpp nb_anchors_at

struct Anchor {
    float vx = 0, vy = 0, hx = 0, hy = 0;
    float conf = 0, observable = 0, coarse = 0;
};

namespace detail {
inline float Check(const Pyramid& c, const Pyramid& p, float sx, float sy, float vx, float vy, bool coarse)
{
    static const float fine[4] = {-8, -2, 2, 8}, wide[4] = {-12, -4, 4, 12};
    const float* o = coarse ? wide : fine;
    float a[16], b[16], ma = 0, mb = 0;
    for (int k = 0; k < 16; ++k) {
        const float x = sx + o[k % 4], y = sy + o[k / 4];
        a[k] = coarse ? c.Coarse(x - 0.5f * vx, y - 0.5f * vy) : c.Half(x - 0.5f * vx, y - 0.5f * vy);
        b[k] = coarse ? p.Coarse(x + 0.5f * vx, y + 0.5f * vy) : p.Half(x + 0.5f * vx, y + 0.5f * vy);
        ma += a[k];
        mb += b[k];
    }
    ma /= 16;
    mb /= 16;
    float sa = 0, sb = 0;
    for (int k = 0; k < 16; ++k) {
        a[k] -= ma;
        b[k] -= mb;
        sa += a[k] * a[k];
        sb += b[k] * b[k];
    }
    const float floor = coarse ? 0.0001f : 0.001f;
    sa = std::max(std::sqrt(sa / 16), floor);
    sb = std::max(std::sqrt(sb / 16), floor);
    float e = 0;
    for (int k = 0; k < 16; ++k) {
        const float d = a[k] / sa - b[k] / sb;
        e += d * d;
    }
    return std::sqrt(e / 16);
}

inline float Novelty(const float f[25], float scale, bool rows)
{
    float g[5], c[5], t[5], mg = 0, mc = 0, mt = 0;
    for (int i = 0; i < 5; ++i) {
        const int i0 = rows ? i * 5 : i, step = rows ? 1 : 5;
        g[i] = f[i0 + step] + f[i0 + 3 * step];
        c[i] = f[i0 + 2 * step];
        t[i] = f[i0] + f[i0 + 4 * step];
        mg += g[i];
        mc += c[i];
        mt += t[i];
    }
    mg /= 5;
    mc /= 5;
    mt /= 5;
    float hh = 0, gh = 0, th = 0;
    for (int i = 0; i < 5; ++i) {
        g[i] -= mg;
        c[i] -= mc;
        t[i] -= mt;
        hh += c[i] * c[i];
        gh += g[i] * c[i];
        th += t[i] * c[i];
    }
    const float den = std::max(hh / 5, 1e-12f);
    float gg = 0, gt = 0;
    for (int i = 0; i < 5; ++i) {
        g[i] -= (gh / 5) / den * c[i];
        t[i] -= (th / 5) / den * c[i];
        gg += g[i] * g[i];
        gt += g[i] * t[i];
    }
    const float u = (gt / 5) / std::max(gg / 5, 1e-12f);
    float rem = 0;
    for (int i = 0; i < 5; ++i) {
        const float r = t[i] - u * g[i];
        rem += r * r;
    }
    return std::sqrt(rem / 5) / (std::sqrt(scale) + 0.003f);
}
} // namespace detail

// One anchor at pixel (cx, cy) of a w x h raster (the reference's anchors()). `jx, jy`: the current frame's jitter.
inline Anchor MeasureAnchor(const Pyramid& cur, const Pyramid& prev, uint32_t w, uint32_t h, int cx, int cy, float jx, float jy, const Aux& aux,
                            float rx, float ry)
{
    static const float fit[5] = {-12, -6, 0, 6, 12};
    Anchor a;
    a.hx = aux.hx;
    a.hy = aux.hy;
    if (!(aux.flags & kEngineValid) || !std::isfinite(rx) || !std::isfinite(ry) || !(std::hypot(rx - aux.hx, ry - aux.hy) < 64.0f)) {
        rx = aux.hx;
        ry = aux.hy;
    }
    const float sx = float(cx) - jx, sy = float(cy) - jy;
    float cc[25], gx[25], gy[25], mc = 0, mgx = 0, mgy = 0;
    for (int k = 0; k < 25; ++k) {
        const float x = sx + fit[k % 5], y = sy + fit[k / 5];
        cc[k] = cur.Half(x, y);
        gx[k] = 0.5f * (cur.Half(x + 1, y) - cur.Half(x - 1, y));
        gy[k] = 0.5f * (cur.Half(x, y + 1) - cur.Half(x, y - 1));
        mc += cc[k];
        mgx += gx[k];
        mgy += gy[k];
    }
    mc /= 25;
    mgx /= 25;
    mgy /= 25;
    float aa = 0, bb = 0, ab = 0;
    for (int k = 0; k < 25; ++k) {
        cc[k] -= mc;
        gx[k] -= mgx;
        gy[k] -= mgy;
        aa += gx[k] * gx[k];
        bb += gy[k] * gy[k];
        ab += gx[k] * gy[k];
    }
    aa /= 25;
    bb /= 25;
    ab /= 25;
    const float eig = 0.5f * (aa + bb - std::sqrt((aa - bb) * (aa - bb) + 4 * ab * ab));
    aa += 0.000004f;
    bb += 0.000004f;
    const float det = aa * bb - ab * ab;
    const auto cost = [&](float vx, float vy, float r[25]) {
        float m = 0;
        for (int k = 0; k < 25; ++k) {
            r[k] = prev.Half(sx + fit[k % 5] + vx, sy + fit[k / 5] + vy);
            m += r[k];
        }
        m /= 25;
        float e = 0;
        for (int k = 0; k < 25; ++k) {
            r[k] = r[k] - m - cc[k];
            e += r[k] * r[k];
        }
        return e / 25;
    };
    float r[25], r1[25];
    const float e_h = cost(aux.hx, aux.hy, r), e_r = cost(rx, ry, r1);
    float vx = aux.hx, vy = aux.hy, best_cost = e_h;
    if (e_r < e_h) {
        vx = rx;
        vy = ry;
        best_cost = e_r;
        std::copy(r1, r1 + 25, r);
    }
    float bx_ = vx, by_ = vy;
    for (int it = 0; it < 2; ++it) {
        float bx = 0, by = 0;
        for (int k = 0; k < 25; ++k) {
            bx += gx[k] * r[k];
            by += gy[k] * r[k];
        }
        bx /= 25;
        by /= 25;
        float dx = (ab * by - bb * bx) / det, dy = (ab * bx - aa * by) / det;
        const float s = std::max(1.0f, std::hypot(dx, dy) / 2);
        vx += dx / s;
        vy += dy / s;
        const float e = cost(vx, vy, r);
        if (e < best_cost) {
            best_cost = e;
            bx_ = vx;
            by_ = vy;
        }
    }
    a.vx = bx_;
    a.vy = by_;
    const float e0 = detail::Check(cur, prev, sx, sy, aux.hx, aux.hy, false), e1 = detail::Check(cur, prev, sx, sy, a.vx, a.vy, false);
    const float gain = (e0 - e1) / (e0 + 0.015f);
    a.conf = Ramp(std::hypot(a.vx - aux.hx, a.vy - aux.hy), 0.45f, 0.9f) * Ramp(gain, 0.15f, 0.50f) * Ramp(std::sqrt(std::max(0.0f, eig)), 0.0015f, 0.005f);
    const float ex = float(cx) + a.vx, ey = float(cy) + a.vy;
    const bool inside = cx >= 24 && cy >= 24 && float(cx) < float(w) - 24 && float(cy) < float(h) - 24 && ex >= 24 && ey >= 24 && ex < float(w) - 24 &&
                        ey < float(h) - 24;
    if (!inside || !(aux.flags & kHaveHypothesis)) a.conf = 0;
    const float s_h = detail::Check(cur, prev, sx, sy, aux.hx, aux.hy, true), s_v = detail::Check(cur, prev, sx, sy, a.vx, a.vy, true);
    float f[25], l[25], mf = 0, ml = 0;
    for (int k = 0; k < 25; ++k) {
        const float x = sx - 8 + 4 * float(k % 5), y = sy - 8 + 4 * float(k / 5);
        f[k] = cur.Half(x, y);
        l[k] = cur.Coarse(x, y);
        mf += f[k];
        ml += l[k];
    }
    mf /= 25;
    ml /= 25;
    float fl = 0, ll = 0, ff = 0;
    for (int k = 0; k < 25; ++k) {
        f[k] -= mf;
        l[k] -= ml;
        fl += f[k] * l[k];
        ll += l[k] * l[k];
        ff += f[k] * f[k];
    }
    const float beta = (fl / 25) / std::max(ll / 25, 1e-8f);
    float ind = 0;
    for (int k = 0; k < 25; ++k) {
        const float d = f[k] - beta * l[k];
        ind += d * d;
    }
    const float scale = ff / 25;
    a.observable = Ramp(std::sqrt(ind / 25) / (std::sqrt(scale) + 0.003f), 0.18f, 0.40f);
    a.observable *= Ramp(std::max(detail::Novelty(f, scale, true), detail::Novelty(f, scale, false)), 0.001f, 0.005f);
    a.coarse = Ramp((s_h - s_v) / (s_h + 0.015f), 0.04f, 0.28f);
    return a;
}

// Each anchor's weight (the reference's weights()); out: per anchor w * vx, w * vy, w.
inline std::vector<float> Weights(const std::vector<Anchor>& a, uint32_t nx, uint32_t ny)
{
    std::vector<float> out(size_t(nx) * ny * 3, 0.0f);
    for (uint32_t y = 0; y < ny; ++y)
        for (uint32_t x = 0; x < nx; ++x) {
            const Anchor& m = a[size_t(y) * nx + x];
            const float rx = m.vx - m.hx, ry = m.vy - m.hy, len = std::hypot(rx, ry);
            float corroborated = 0;
            static const int dx[4] = {0, 0, -1, 1}, dy[4] = {-1, 1, 0, 0};
            for (int k = 0; k < 4; ++k) {
                const int qx = int(x) + dx[k], qy = int(y) + dy[k];
                const int cx = std::clamp(qx, 0, int(nx) - 1), cy = std::clamp(qy, 0, int(ny) - 1);
                const Anchor& o = a[size_t(cy) * nx + cx];
                const float cw = (qx == cx && qy == cy) ? o.conf : 0.0f;
                const float agree = 1.0f - Ramp(std::hypot(rx - (o.vx - o.hx), ry - (o.vy - o.hy)), 0.45f, 0.9f + 0.15f * len);
                corroborated = std::max(corroborated, agree * cw);
            }
            const float wt = m.conf * m.observable * std::max(Ramp(corroborated, 0.08f, 0.40f), m.coarse * Ramp(len, 0.9f, 1.45f));
            float* o = &out[(size_t(y) * nx + x) * 3];
            o[0] = wt * m.vx;
            o[1] = wt * m.vy;
            o[2] = wt;
        }
    return out;
}

// The small check of one place (the reference's score()).
inline float Score(const Pyramid& cur, const Pyramid& prev, float sx, float sy, float vx, float vy)
{
    static const float ox[5] = {0, 4, -4, 0, 0}, oy[5] = {0, 0, 0, 4, -4};
    float a[5], b[5], ma = 0, mb = 0;
    for (int k = 0; k < 5; ++k) {
        a[k] = cur.Half(sx + ox[k] - 0.5f * vx, sy + oy[k] - 0.5f * vy);
        b[k] = prev.Half(sx + ox[k] + 0.5f * vx, sy + oy[k] + 0.5f * vy);
        ma += a[k];
        mb += b[k];
    }
    ma /= 5;
    mb /= 5;
    float e = 0;
    for (int k = 0; k < 5; ++k) {
        const float d = (a[k] - ma) - (b[k] - mb);
        e += d * d;
    }
    return std::sqrt(e / 5);
}

inline bool Eligible(const Aux& aux)
{
    const uint32_t why = aux.flags & kWhyMask;
    return (aux.flags & kHaveHypothesis) && (why == 2u || why == 3u || why == 7u);
}

// The reference's predict(): the anchors' weighted motion at (px, py), eased in from (bx, by) by their weight.
inline void Predict(const std::vector<float>& weights, uint32_t nx, uint32_t ny, int step, int px, int py, float bx, float by, float& ux, float& uy)
{
    const float half = float(step / 2);
    const float gx = std::clamp((float(px) - half) / float(step), 0.0f, float(nx) - 1.001f), gy = std::clamp((float(py) - half) / float(step), 0.0f, float(ny) - 1.001f);
    const int i = int(gx), j = int(gy);
    const float u = gx - float(i), t = gy - float(j);
    float m[3];
    for (int c = 0; c < 3; ++c) {
        const auto at = [&](int x, int y) { return weights[(size_t(y) * nx + x) * 3 + c]; };
        m[c] = (1 - t) * ((1 - u) * at(i, j) + u * at(i + 1, j)) + t * ((1 - u) * at(i, j + 1) + u * at(i + 1, j + 1));
    }
    const float ex = m[0] / std::max(m[2], 0.00001f), ey = m[1] / std::max(m[2], 0.00001f);
    const float ease = Ramp(m[2], 0.055f, 0.48f);
    ux = bx + ease * (ex - bx);
    uy = by + ease * (ey - by);
}

// The reference's guarded(): from (bx, by) toward (ux, uy) only as far as the engine's own vector supports it
// (+0.5 px), further only as far as the small check prefers it. (rx, ry): the engine's vector, already (bx, by)
// where it is not valid.
inline void Guarded(const Pyramid& cur, const Pyramid& prev, float sx, float sy, float bx, float by, float ux, float uy, bool valid, float rx, float ry,
                    float& vx, float& vy)
{
    vx = bx;
    vy = by;
    const float span = std::hypot(ux - bx, uy - by);
    if (!(span > 0.0f)) return;
    const float dx = (ux - bx) / std::max(span, 1e-8f), dy = (uy - by) / std::max(span, 1e-8f);
    const float limit = valid ? std::max(0.0f, (rx - bx) * dx + (ry - by) * dy) + 0.5f : 0.0f;
    float admissible = std::min(span, limit);
    if (span > limit) {
        const float e0 = Score(cur, prev, sx, sy, bx, by), e1 = Score(cur, prev, sx, sy, ux, uy);
        admissible += Ramp((e0 - e1) / (e0 + 0.003f), 0.25f, 0.50f) * (span - limit);
    }
    if (!(admissible > 0.0f)) return;
    vx = bx + dx * admissible;
    vy = by + dy * admissible;
}

// One pixel (the reference's predict() and guarded()). (vx, vy): the total field there, in and out; for an
// eligible pixel it is the hypothesis itself. False: left as it was.
inline bool ApplyPixel(const Pyramid& cur, const Pyramid& prev, const std::vector<float>& weights, uint32_t nx, uint32_t ny, int px, int py,
                       float jx, float jy, const Aux& aux, float rx, float ry, float& vx, float& vy)
{
    if (!Eligible(aux)) return false;
    const float bx = aux.hx, by = aux.hy;
    float ux, uy;
    Predict(weights, nx, ny, kStep, px, py, bx, by, ux, uy);
    const bool valid = (aux.flags & kEngineValid) != 0;
    if (!valid || !std::isfinite(rx) || !std::isfinite(ry)) {
        rx = bx;
        ry = by;
    }
    float ox, oy;
    Guarded(cur, prev, float(px) - jx, float(py) - jy, bx, by, ux, uy, valid, rx, ry, ox, oy);
    if (ox == bx && oy == by) return false;
    vx = ox;
    vy = oy;
    return true;
}

// ---- VARIANT: motion/neighbour-two-grid (Astra's revised maths, 2026-12-10 22:31 PT; combined-wwii-dec10
// neighbor_math.py, neighbor_support.py). The flow pass's nb_two_grid on the CPU, kept in step by hand.
// Why: the 16-pixel anchors are too far apart for small things moving by themselves, and a place between two anchors
// takes their blend even where one of them alone explains it. Measured on the WWII 184940 frames (GPU, pairs 3..10):
// over 1 px 4.08 % -> 3.87 %, p95 0.912 -> 0.895, p99 2.14 -> 2.02 px, 7 newly wrong (none on still scenery, 1 near
// still as before); on 173836 24.38 % -> 23.81 %. Cost on the RTX 5070 Ti about +0.6 to 0.9 ms for the 8-pixel
// anchors, so it is off by default until it is cheaper.
//
// The reference's patch_score(): 3 x 3 places `scale` pixels apart, each side mean-subtracted, half-warped both ways.
inline float Patch(const Pyramid& cur, const Pyramid& prev, float sx, float sy, float vx, float vy, float scale)
{
    float a[9], b[9], ma = 0, mb = 0;
    for (int k = 0; k < 9; ++k) {
        const float ox = scale * float(k % 3 - 1), oy = scale * float(k / 3 - 1);
        a[k] = cur.Half(sx + ox - 0.5f * vx, sy + oy - 0.5f * vy);
        b[k] = prev.Half(sx + ox + 0.5f * vx, sy + oy + 0.5f * vy);
        ma += a[k];
        mb += b[k];
    }
    ma /= 9;
    mb /= 9;
    float e = 0;
    for (int k = 0; k < 9; ++k) {
        const float d = (a[k] - ma) - (b[k] - mb);
        e += d * d;
    }
    return std::sqrt(e / 9);
}

// One pixel's anchors on both grids: the 16-pixel grid's vectors, the hypotheses they were measured from, and
// weights; the 8-pixel grid's weights.
struct Grids {
    std::vector<Anchor> a16;
    std::vector<float> w16, w8;
    uint32_t nx16 = 0, ny16 = 0, nx8 = 0, ny8 = 0;
};

// From the single grid's answer (ox, oy): (1) the 8-pixel grid's answer competes on two patch sizes and is blended
// in by S(0.08, 0.43, min(g3, g7)); (2) the four surrounding 16-pixel anchors offer their own motion relative to the
// screen's, h(x) + v(a) - h(a); the best positive gain, ranked by (0.88 + 0.12 share), is blended in by
// S(0.12, 0.50, rank) after Guarded(); (3) all of it applied relative to o only as far as
// S(0.25, 0.65, max(|o - h|, |r - h|)) * S(0.25, 0.65, max(|o|, |r|)), r the engine's vector (o when not valid).
inline void TwoGridPixel(const Pyramid& cur, const Pyramid& prev, const Grids& g, uint32_t w, uint32_t h, int px, int py, float jx, float jy,
                         float bx, float by, bool valid, float rx, float ry, float ox, float oy, float& vx, float& vy)
{
    const float sx = float(px) - jx, sy = float(py) - jy;
    float ux, uy, fx, fy;
    Predict(g.w8, g.nx8, g.ny8, 8, px, py, bx, by, ux, uy);
    Guarded(cur, prev, sx, sy, bx, by, ux, uy, valid, rx, ry, fx, fy);
    float ex = ox, ey = oy;
    if (std::hypot(fx - ox, fy - oy) > 0.07f) {
        const float e3 = Patch(cur, prev, sx, sy, ox, oy, 3), e7 = Patch(cur, prev, sx, sy, ox, oy, 7);
        const float g3 = (e3 - Patch(cur, prev, sx, sy, fx, fy, 3)) / (e3 + 0.002f), g7 = (e7 - Patch(cur, prev, sx, sy, fx, fy, 7)) / (e7 + 0.002f);
        const float a = Ramp(std::min(g3, g7), 0.08f, 0.43f);
        ex = ox + a * (fx - ox);
        ey = oy + a * (fy - oy);
    }
    float best_x = ex, best_y = ey, top = 0;
    if (px > 20 && py > 20 && float(px) < float(w) - 20 && float(py) < float(h) - 20) {
        const float gx = std::clamp((float(px) - 8.0f) / kStep, 0.0f, float(g.nx16) - 1.001f), gy = std::clamp((float(py) - 8.0f) / kStep, 0.0f, float(g.ny16) - 1.001f);
        const int i = int(gx), j = int(gy);
        const float u = gx - float(i), t = gy - float(j);
        const float e3 = Patch(cur, prev, sx, sy, ex, ey, 3), e7 = Patch(cur, prev, sx, sy, ex, ey, 7);
        for (int k = 0; k < 4; ++k) {
            const int dx = k & 1, dy = k >> 1;
            const size_t a = size_t(j + dy) * g.nx16 + size_t(i + dx);
            const float share = (dx ? u : 1 - u) * (dy ? t : 1 - t);
            const float wt = g.w16[a * 3 + 2];
            if (!(wt > 0.10f) || !(share > 0.02f)) continue;
            const Anchor& m = g.a16[a];
            const float ax = bx + (m.vx - m.hx), ay = by + (m.vy - m.hy);
            const float dist = std::hypot(ax - ex, ay - ey);
            if (!(dist > 0.32f && dist < 32.0f)) continue;
            const float gain = std::min((e3 - Patch(cur, prev, sx, sy, ax, ay, 3)) / (e3 + 0.002f), (e7 - Patch(cur, prev, sx, sy, ax, ay, 7)) / (e7 + 0.002f));
            const float rank = gain * (0.88f + 0.12f * share);
            if (rank > top) {
                top = rank;
                best_x = ax;
                best_y = ay;
            }
        }
    }
    float cx, cy;
    Guarded(cur, prev, sx, sy, bx, by, best_x, best_y, valid, rx, ry, cx, cy);
    const float wsel = Ramp(top, 0.12f, 0.50f);
    const float nx = ex + wsel * (cx - ex), ny = ey + wsel * (cy - ey);
    const float r_x = valid ? rx : ox, r_y = valid ? ry : oy;
    const float support = Ramp(std::max(std::hypot(ox - bx, oy - by), std::hypot(r_x - bx, r_y - by)), 0.25f, 0.65f) *
                          Ramp(std::max(std::hypot(ox, oy), std::hypot(r_x, r_y)), 0.25f, 0.65f);
    vx = ox + support * (nx - ox);
    vy = oy + support * (ny - oy);
}

// ---- VARIANT: motion/withheld-engine-recovery (Astra, 2026-12-10, withheld_cost_ablation.py "NVIDIA raw + picture").
// A place `measure` withheld (code 6: neither the pictures nor the screen's motion could vouch for anything) takes the
// engine's own vector when the two pictures agree with it clearly better than with no motion (16 places 4 px apart,
// at most 0.75 times the error) and its far end stays 12 px inside the picture. Its validity becomes approximate
// (0.5), as the engine's unconfirmed answer. Measured on the WWII 173836 frames (camera withheld, pairs 3..6):
// over 1 px 24.38 % -> 22.15 %, p95 19.8 -> 3.24 px, no newly wrong place.
constexpr float kWithheldFlat = 0.005f; // flow_shaders.hpp kWithheldFlat
inline float WithheldCheck(const Pyramid& cur, const Pyramid& prev, float sx, float sy, float vx, float vy)
{
    float a[16], b[16], ma = 0, mb = 0;
    for (int k = 0; k < 16; ++k) {
        const float ox = -6.0f + 4.0f * float(k % 4), oy = -6.0f + 4.0f * float(k / 4);
        a[k] = cur.Half(sx + ox - 0.5f * vx, sy + oy - 0.5f * vy);
        b[k] = prev.Half(sx + ox + 0.5f * vx, sy + oy + 0.5f * vy);
        ma += a[k];
        mb += b[k];
    }
    ma /= 16;
    mb /= 16;
    float e = 0;
    for (int k = 0; k < 16; ++k) {
        const float d = (a[k] - ma) - (b[k] - mb);
        e += d * d;
    }
    return std::sqrt(e / 16);
}
inline bool RecoverWithheld(const Pyramid& cur, const Pyramid& prev, uint32_t w, uint32_t h, int px, int py, float jx, float jy, const Aux& aux,
                            float rx, float ry)
{
    if ((aux.flags & kWhyMask) != 6u || !(aux.flags & kEngineValid) || !std::isfinite(rx) || !std::isfinite(ry)) return false;
    const float ex = float(px) + rx, ey = float(py) + ry;
    if (!(ex >= 12 && ey >= 12 && ex < float(w) - 12 && ey < float(h) - 12)) return false;
    const float sx = float(px) - jx, sy = float(py) - jy;
    // A flat place (no motion leaves an error under kWithheldFlat) cannot confirm anything: it stays withheld.
    const float still_error = WithheldCheck(cur, prev, sx, sy, 0, 0);
    return still_error > kWithheldFlat && WithheldCheck(cur, prev, sx, sy, rx, ry) <= 0.75f * still_error;
}

struct Options {
    bool two_grid = false;          // VARIANT motion/neighbour-two-grid (off by default: its cost)
    bool withheld_recovery = true;  // VARIANT motion/withheld-engine-recovery
};

// The whole pass on full-size stabilised luma pictures (row-major, w x h). field: the total field (2 floats a
// pixel), changed in place; valid (optional): measure's validity, set to 0.5 where a withheld place is recovered;
// aux, raw: per pixel. Returns how many pixels it moved.
inline uint64_t Apply(const Plane& cur_full, const Plane& prev_full, float jx, float jy, const std::vector<Aux>& aux, const std::vector<float>& raw,
                      std::vector<float>& field, const Options& opt = {}, std::vector<float>* valid = nullptr)
{
    const uint32_t w = cur_full.w, h = cur_full.h;
    const Pyramid cur(cur_full), prev(prev_full);
    const auto anchors = [&](int step, uint32_t nx, uint32_t ny) {
        std::vector<Anchor> out(size_t(nx) * ny);
        for (uint32_t y = 0; y < ny; ++y)
            for (uint32_t x = 0; x < nx; ++x) {
                const int cx = int(x) * step + step / 2, cy = int(y) * step + step / 2;
                const size_t p = size_t(cy) * w + size_t(cx); // the last anchor, step (n - 1) + step / 2, is at most w - 1
                out[size_t(y) * nx + x] = MeasureAnchor(cur, prev, w, h, cx, cy, jx, jy, aux[p], raw[2 * p], raw[2 * p + 1]);
            }
        return out;
    };
    Grids g;
    g.nx16 = Anchors(w);
    g.ny16 = Anchors(h);
    g.a16 = anchors(kStep, g.nx16, g.ny16);
    g.w16 = Weights(g.a16, g.nx16, g.ny16);
    if (opt.two_grid) {
        g.nx8 = Anchors(w, 8);
        g.ny8 = Anchors(h, 8);
        g.w8 = Weights(anchors(8, g.nx8, g.ny8), g.nx8, g.ny8);
    }
    uint64_t moved = 0;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const size_t p = size_t(y) * w + x;
            float rx = raw[2 * p], ry = raw[2 * p + 1];
            const Aux& a = aux[p];
            if (Eligible(a)) {
                const bool ok = (a.flags & kEngineValid) != 0;
                if (!ok || !std::isfinite(rx) || !std::isfinite(ry)) {
                    rx = a.hx;
                    ry = a.hy;
                }
                float ux, uy, ox, oy;
                Predict(g.w16, g.nx16, g.ny16, kStep, int(x), int(y), a.hx, a.hy, ux, uy);
                Guarded(cur, prev, float(x) - jx, float(y) - jy, a.hx, a.hy, ux, uy, ok, rx, ry, ox, oy);
                float vx = ox, vy = oy;
                if (opt.two_grid) TwoGridPixel(cur, prev, g, w, h, int(x), int(y), jx, jy, a.hx, a.hy, ok, rx, ry, ox, oy, vx, vy);
                if (vx != a.hx || vy != a.hy) {
                    field[2 * p] = vx;
                    field[2 * p + 1] = vy;
                    ++moved;
                }
            } else if (opt.withheld_recovery && RecoverWithheld(cur, prev, w, h, int(x), int(y), jx, jy, a, rx, ry)) {
                field[2 * p] = rx;
                field[2 * p + 1] = ry;
                if (valid) (*valid)[p] = 0.5f;
                ++moved;
            }
        }
    return moved;
}

} // namespace na::motion::neighbour
