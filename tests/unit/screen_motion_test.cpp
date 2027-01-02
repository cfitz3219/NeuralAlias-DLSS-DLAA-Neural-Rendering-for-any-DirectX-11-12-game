// The screen's own motion (core/screen_motion.hpp) with core/total_motion.hpp, on pictures made
// like a real frame: the tester's Sniper Elite Resistance captures of 2026-11-17 (build 3621e3a8) showed
// about two thirds of a real frame too low in contrast for the per-pixel measurement, and those
// pixels were handed the block search's raw vector, which changes with every jitter sample. The
// earlier fixtures are textured everywhere and never showed it. Here most of the picture is dark and
// flat, the depth runs from a sky to near ground, and the camera is a real pinhole camera with a
// lens the fit is never told.
//
// What must hold:
//  - exact camera motion (walk, strafe, turn, roll, all at once) is reproduced by the eleven terms
//    to a small fraction of a pixel, for two different lenses and both depth directions' far ends;
//  - noise, things moving by themselves and plain wrong samples do not pull the fit away;
//  - too few samples, or samples that do not agree, give no model at all;
//  - the model is never asked about a depth nearer than its nearest agreeing sample;
//  - a large near figure moving by itself in front of a still far scene (the tester's Shadow of War
//    character screen of 2026-11-18) bends the one fit and with it the still scene; with the depths
//    fitted as two groups the still scene is handed nothing that depends on the figure at all, a
//    rigid scene with the same two groups keeps its exact camera motion, and depths that run on
//    without a gap are one group and one fit, exactly as before;
//  - on a mostly flat picture, still or moving, a pixel that cannot be measured follows the fit and
//    never the search's vector, however wrong the search is there. Nearer than the nearest patch
//    that can be measured it carries that patch's depth's motion: less than the truth, and stated.
// The numbers asserted are loose bounds around what this reference measures today; the printed
// lines are the measurements themselves.
#include "test_support.hpp"
#include "core/screen_motion.hpp"
#include "core/total_motion.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace na::motion;

namespace {
constexpr uint32_t kW = 640, kH = 360;
constexpr float kNear = 0.1f;

struct Rng {
    uint32_t s;
    float Next() { s = s * 1664525u + 1013904223u; return float(s >> 8) / 16777216.0f; }
    float Gauss() { float a = 0; for (int i = 0; i < 6; ++i) a += Next(); return (a - 3.0f) * 1.41421356f; }
};

// A pinhole camera: `focal` in pixels, the picture's centre its axis. The previous camera sees a
// point X of the current camera's space at R X + T.
struct Camera {
    float focal = 400;
    float wx = 0, wy = 0, wz = 0; // rotation about x, y, z (radians), applied in that order
    float tx = 0, ty = 0, tz = 0; // world units
};
// v = previous position - current position, for the pixel (px, py) whose depth value is `nearness` from
// the far end (near / distance; 0 = infinitely far).
void TrueFlow(const Camera& c, float px, float py, float nearness, float& vx, float& vy)
{
    const double e = (std::max)(double(nearness), 1e-9), z = double(kNear) / e;
    double X = (double(px) - 0.5 * kW) / c.focal * z, Y = (double(py) - 0.5 * kH) / c.focal * z, Z = z;
    { const double cs = std::cos(double(c.wx)), sn = std::sin(double(c.wx)); const double y = Y * cs - Z * sn, zz = Y * sn + Z * cs; Y = y; Z = zz; }
    { const double cs = std::cos(double(c.wy)), sn = std::sin(double(c.wy)); const double x = X * cs + Z * sn, zz = -X * sn + Z * cs; X = x; Z = zz; }
    { const double cs = std::cos(double(c.wz)), sn = std::sin(double(c.wz)); const double x = X * cs - Y * sn, y = X * sn + Y * cs; X = x; Y = y; }
    X += c.tx; Y += c.ty; Z += c.tz;
    vx = float(X / Z * c.focal + 0.5 * kW - double(px));
    vy = float(Y / Z * c.focal + 0.5 * kH - double(py));
}

// The scene's depth: sky above the horizon, ground coming nearer down the picture, a wall on the right.
float FarAt(float px, float py)
{
    const float horizon = 0.42f * kH;
    float e = py <= horizon ? 0.0f : 0.045f * (py - horizon) / (float(kH) - horizon);
    if (px > 0.8f * kW && py > 0.2f * kH) e = (std::max)(e, 0.012f + 0.01f * (px - 0.8f * kW) / (0.2f * kW));
    return e;
}

std::vector<screen::Sample> BlockSamples(const Camera& c)
{
    std::vector<screen::Sample> s;
    for (uint32_t y = 4; y < kH; y += 8)
        for (uint32_t x = 4; x < kW; x += 8) {
            screen::Sample a;
            a.px = float(x) + 0.5f;
            a.py = float(y) + 0.5f;
            a.nearness = FarAt(a.px, a.py);
            TrueFlow(c, a.px, a.py, a.nearness, a.vx, a.vy);
            a.confirmed = true;
            s.push_back(a);
        }
    return s;
}

struct Errors { float mean = 0, worst = 0; };
// `measured_depths_only`: leave out the pixels nearer than the model's nearness_limit, where it carries the
// nearest measured depth's motion on purpose.
Errors Against(const screen::Model& m, const Camera& c, bool measured_depths_only = false)
{
    Errors e;
    int n = 0;
    for (uint32_t y = 0; y < kH; y += 3)
        for (uint32_t x = 0; x < kW; x += 3) {
            const float px = float(x) + 0.5f, py = float(y) + 0.5f, nearness = FarAt(px, py);
            if (measured_depths_only && nearness > m.nearness_limit) continue;
            float tx, ty, mx, my;
            TrueFlow(c, px, py, nearness, tx, ty);
            screen::Evaluate(m, px, py, nearness, kW, kH, mx, my);
            const float d = std::hypot(mx - tx, my - ty);
            e.mean += d;
            e.worst = (std::max)(e.worst, d);
            ++n;
        }
    e.mean /= float((std::max)(n, 1));
    return e;
}

// The Shadow of War character screen as the fit sees it: a figure over 28% of the picture, every
// block of it measurable, bending as it moves (`speed` px a frame, not a camera's motion and not a
// rigid body's); behind it a still scene a dozen times further off of which three blocks in ten can
// be measured, with the measurement's own noise. The camera does not move.
bool OnFigure(float px, float py)
{
    const float u = (px - 0.42f * kW) / (0.19f * kW), v = (py - 0.55f * kH) / (0.5f * kH);
    return u * u + v * v < 1.0f;
}
float FigureSceneNearness(float px, float py)
{
    if (OnFigure(px, py)) {
        const float u = (px - 0.42f * kW) / (0.19f * kW), v = (py - 0.55f * kH) / (0.5f * kH);
        return 0.009f + 0.005f * (0.5f + 0.5f * std::sin(7.0f * u) * std::cos(5.0f * v));
    }
    const float horizon = 0.45f * kH;
    return py < horizon ? 0.0002f * (py / horizon) : 0.0004f + 0.00035f * (py - horizon) / (float(kH) - horizon);
}
std::vector<screen::Sample> FigureSamples(float speed, uint32_t seed)
{
    std::vector<screen::Sample> s;
    Rng rng{seed};
    for (uint32_t y = 4; y < kH; y += 8)
        for (uint32_t x = 4; x < kW; x += 8) {
            screen::Sample a;
            a.px = float(x) + 0.5f;
            a.py = float(y) + 0.5f;
            a.nearness = FigureSceneNearness(a.px, a.py);
            // The same random draws whatever the speed, so two speeds differ in the figure's motion only.
            const float draw = rng.Next(), nx = rng.Gauss(), ny = rng.Gauss();
            if (OnFigure(a.px, a.py)) {
                const float u = (a.px - 0.42f * kW) / (0.19f * kW), v = (a.py - 0.55f * kH) / (0.5f * kH);
                a.confirmed = true;
                a.vx = speed * (0.8f * std::sin(3.1f * v + 0.4f) + 0.5f * u * v + 0.3f) + 0.1f * nx;
                a.vy = speed * (0.6f * std::cos(2.3f * u) - 0.4f * v * v + 0.5f * u) + 0.1f * ny;
            } else {
                a.confirmed = draw < 0.3f;
                a.vx = 0.1f * nx;
                a.vy = 0.1f * ny;
            }
            s.push_back(a);
        }
    return s;
}
// What the still far scene is handed: all of it, and the part that differs from place to place
// (the part DLSS turns into waves; a uniform shift moves the picture as one).
struct Handed { float rms = 0, uneven = 0, worst = 0; };
template <typename ModelAt>
Handed HandedToFarScene(ModelAt&& model_at)
{
    double sum = 0, sx = 0, sy = 0;
    int n = 0;
    Handed h;
    for (uint32_t y = 1; y < kH; y += 3)
        for (uint32_t x = 1; x < kW; x += 3) {
            const float px = float(x) + 0.5f, py = float(y) + 0.5f;
            if (OnFigure(px, py)) continue;
            const float nearness = FigureSceneNearness(px, py);
            const screen::Model* m = model_at(nearness);
            if (!m) continue;
            float vx, vy;
            screen::Evaluate(*m, px, py, nearness, kW, kH, vx, vy);
            sum += double(vx) * vx + double(vy) * vy;
            sx += vx;
            sy += vy;
            h.worst = (std::max)(h.worst, std::hypot(vx, vy));
            ++n;
        }
    if (!n) return h;
    const double mx = sx / n, my = sy / n;
    h.rms = float(std::sqrt(sum / n));
    h.uneven = float(std::sqrt((std::max)(0.0, sum / n - mx * mx - my * my)));
    return h;
}

// A rigid scene with the same two groups of depths: a far landscape and something near and large
// that is part of the scene (a wall, a cockpit frame), all of it seen by one moving camera.
float TwoGroupNearness(float px, float py)
{
    if (px > 0.62f * kW) return 0.03f + 0.02f * (px - 0.62f * kW) / (0.38f * kW);
    const float horizon = 0.42f * kH;
    return py <= horizon ? 0.0f : 0.004f * (py - horizon) / (float(kH) - horizon);
}

const Camera kMoves[] = {
    {400, 0, 0, 0, 0, 0, 0},                       // still
    {400, 0, 0, 0, 0, 0, -0.07f},                  // walking forward
    {400, 0, 0, 0, 0.07f, 0, 0},                   // strafing
    {400, 0, 0.004f, 0, 0, 0, 0},                  // turning
    {400, 0.0015f, 0.003f, 0, 0.02f, 0, -0.06f},   // walking, turning and looking up
    {400, 0, 0, 0.003f, 0.05f, 0.01f, 0},          // rolling and strafing
    {400, 0, 0.02f, 0, 0.03f, 0, 0},               // a fast turn
    {250, 0.002f, -0.006f, 0.001f, -0.03f, 0.01f, 0.05f}, // a wide lens, everything at once
};
const char* const kMoveNames[] = {"still", "walk forward", "strafe", "turn", "walk + turn + look up", "roll + strafe", "fast turn",
                                  "wide lens, everything"};

// A picture like a real frame: dark and flat almost everywhere, textured in patches.
float Texture(float x, float y)
{
    const bool patch = (std::fmod(x, 96.0f) < 30.0f && std::fmod(y, 72.0f) < 26.0f);
    if (!patch) return 0.11f + 0.004f * std::sin(x * 0.013f) * std::cos(y * 0.017f); // far under texture_min
    return 0.45f + 0.2f * std::sin(x * 0.55f + y * 0.21f) + 0.16f * std::sin(x * 0.19f - y * 0.61f) + 0.1f * std::cos(x * 0.83f + y * 0.37f);
}
float Q10(float v) { return std::round(std::clamp(v, 0.0f, 1.0f) * 1023.0f) / 1023.0f; }

struct Scene {
    std::vector<float> current, previous;
};
// The current picture shows Texture at each pixel; the previous one shows the same surface where the
// camera saw it a frame ago: previous(p + v(p)) = current(p), inverted by fixed point.
Scene MakeScene(const Camera& c)
{
    Scene s;
    s.current.resize(size_t(kW) * kH);
    s.previous.resize(size_t(kW) * kH);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const float qx = float(x) + 0.5f, qy = float(y) + 0.5f;
            s.current[size_t(y) * kW + x] = Q10(Texture(qx, qy));
            float gx = qx, gy = qy;
            for (int it = 0; it < 6; ++it) {
                float vx, vy;
                TrueFlow(c, gx, gy, FarAt(gx, gy), vx, vy);
                gx = qx - vx;
                gy = qy - vy;
            }
            s.previous[size_t(y) * kW + x] = Q10(Texture(gx, gy));
        }
    return s;
}
} // namespace

int main()
{
    return test::run({
        {"perspective motion survives a distant contradiction only with local depth support", [] {
            screen::TileGrid tiles;
            tiles.Shape(192, 64, 64);
            screen::Layers layers;
            layers.far_fit.valid = true;
            layers.far_fit.nearness_limit = 1;
            layers.far_fit.theta[0] = 7;
            auto& parts = layers.far_parts;
            auto judge = [&] {
                screen::Regions(tiles, {}, parts);
                parts.agreed.assign(3, 1);
                parts.one_movement = false;
            };
            float vx = 0, vy = 0;
            auto given = [&](float depth) { return screen::Given(layers, 96, 32, depth, 192, 64, {}, vx, vy); };
            // Each endpoint is a sloping surface; its measured vectors vary across the tile.
            for (auto tile : {0, 2}) {
                for (int i = 0; i < 4; ++i)
                    tiles.own[tile].push_back({float(6 + i), 0, .2f + .01f * i, 1, .25f});
            }
            judge();
            CHECK(given(.21f) && vx == 7);
            CHECK(!given(.7f));
            parts.agreed[0] = 0;
            CHECK(!given(.21f));
            tiles.own[0].pop_back();
            judge();
            CHECK(!given(.21f));
            // A coherent object measured at the queried depth keeps its own motion.
            parts.measured[1] = 1; parts.lo[1] = .2f; parts.hi[1] = .23f;
            parts.rx[1] = -9;
            CHECK(given(.21f) && vx == -9);
        }},
        {"exact camera motion is reproduced with no lens given", [] {
            int i = 0;
            for (const Camera& c : kMoves) {
                const auto samples = BlockSamples(c);
                const screen::Model m = screen::Fit(samples.data(), samples.size(), kW, kH);
                CHECK(m.valid);
                const Errors e = Against(m, c);
                screen::Params samples_only;
                samples_only.tile_px = 0;
                const Errors plain = Against(screen::Fit(samples.data(), samples.size(), kW, kH, samples_only), c);
                // Tile weights must not cost a rigid scene anything that matters.
                CHECK(e.mean < plain.mean + 0.01f && e.worst < plain.worst + 0.05f);
                float biggest = 0;
                for (const auto& a : samples) biggest = (std::max)(biggest, std::hypot(a.vx, a.vy));
                std::printf("  %-24s largest motion %6.2f px  fit error mean %.4f worst %.4f  agree %.0f of %.0f\n", kMoveNames[i], biggest, e.mean,
                            e.worst, m.agree, m.samples);
                // What is left is the damping and the nearness limit: the form itself is exact.
                CHECK(e.mean < 0.05f && e.worst < 0.35f);
                CHECK(m.agree > 0.98f * m.samples);
                ++i;
            }
        }},
        {"a quick turn and a sprint are exact too, also with noise and something moving by itself", [] {
            // 5 and 8 degrees in one picture, and a long step forward: past what the terms without their divisor can say.
            const Camera quick[] = {{400, 0, 0.0873f, 0, 0, 0, 0}, {400, 0.05f, 0.14f, 0, 0, 0, 0}, {400, 0, 0, 0, 0, 0, -0.5f}, {400, 0, 0.0873f, 0, 0, 0, -0.4f}};
            for (const Camera& c : quick) {
                auto samples = BlockSamples(c);
                Rng rng{777};
                for (auto& a : samples) {
                    a.vx += 0.1f * rng.Gauss();
                    a.vy += 0.1f * rng.Gauss();
                    if (a.px > 0.8f * kW && a.py < 0.2f * kH) { a.vx -= 7.0f; a.vy += 3.0f; }
                }
                const screen::Model m = screen::Fit(samples.data(), samples.size(), kW, kH);
                CHECK(m.valid);
                const Errors e = Against(m, c, true);
                std::printf("  turn %.1f degrees, step %.2f: fit error mean %.4f worst %.4f  agree %.0f of %.0f\n", c.wy * 57.29578f, -c.tz, e.mean, e.worst,
                            m.agree, m.samples);
                CHECK(e.mean < 0.02f && e.worst < 0.1f);
            }
        }},
        {"the divisor never turns a place behind the camera inside out", [] {
            screen::Model m;
            m.valid = true;
            m.nearness_limit = 1.0f;
            m.theta[0] = 10.0f;
            m.theta[10] = 1.0e6f; // a step past the point itself
            float vx, vy;
            screen::Evaluate(m, 0.5f * kW, 0.5f * kH, 1.0f, kW, kH, vx, vy);
            CHECK(std::fabs(vx - 40.0f) < 1e-3f && std::fabs(vy) < 1e-3f); // ten over the least divisor
        }},
        {"noise, things moving by themselves and wrong samples do not pull the fit away", [] {
            const Camera c = kMoves[4];
            auto samples = BlockSamples(c);
            Rng rng{12345};
            int own = 0, wrong = 0;
            for (auto& a : samples) {
                a.vx += 0.15f * rng.Gauss();
                a.vy += 0.15f * rng.Gauss();
                // A vehicle crossing the lower left: a quarter of the ground moves by itself.
                if (a.px < 0.3f * kW && a.py > 0.55f * kH) { a.vx += 9.0f; a.vy -= 2.0f; ++own; }
                else if (rng.Next() < 0.12f) { a.vx = 60.0f * (rng.Next() - 0.5f); a.vy = 60.0f * (rng.Next() - 0.5f); ++wrong; }
            }
            const screen::Model m = screen::Fit(samples.data(), samples.size(), kW, kH);
            CHECK(m.valid);
            const Errors e = Against(m, c);
            std::printf("  %zu samples, %d on a thing moving by itself, %d plain wrong: fit error mean %.4f worst %.4f  agree %.0f\n", samples.size(), own,
                        wrong, e.mean, e.worst, m.agree);
            CHECK(e.mean < 0.05f && e.worst < 0.35f);
            CHECK(m.agree >= float(samples.size() - size_t(own) - size_t(wrong)) - 2.0f); // every sample of the scene itself
            // One plain least-squares step alone is pulled off by the same samples: the reweighting is what holds.
            screen::Params plain;
            plain.steps = 1;
            const Errors p = Against(screen::Fit(samples.data(), samples.size(), kW, kH, plain), c);
            std::printf("  the first, unweighted step alone: mean %.4f worst %.4f\n", p.mean, p.worst);
            CHECK(p.mean > 4 * e.mean);
        }},
        {"the fit stops when a step no longer moves its samples, with the answer of all twelve", [] {
            int i = 0;
            for (const Camera& c : kMoves) {
                auto samples = BlockSamples(c);
                Rng rng{4242};
                for (auto& a : samples) {
                    a.vx += 0.15f * rng.Gauss();
                    a.vy += 0.15f * rng.Gauss();
                    if (a.px > 0.8f * kW && a.py < 0.25f * kH) { a.vx -= 7.0f; a.vy += 3.0f; } // something moving by itself in a corner
                }
                screen::Params all;
                all.converged_px = 0; // never stops early
                const screen::Model full = screen::Fit(samples.data(), samples.size(), kW, kH, all);
                const screen::Model m = screen::Fit(samples.data(), samples.size(), kW, kH);
                float apart = 0;
                for (const auto& a : samples) {
                    float fx, fy, mx, my;
                    screen::Evaluate(full, a.px, a.py, a.nearness, kW, kH, fx, fy);
                    screen::Evaluate(m, a.px, a.py, a.nearness, kW, kH, mx, my);
                    apart = (std::max)(apart, std::hypot(fx - mx, fy - my));
                }
                std::printf("  %-24s %2d solves instead of %2d; furthest from the full answer %.5f px; agree %.0f against %.0f\n", kMoveNames[i], m.steps,
                            full.steps, apart, m.agree, full.agree);
                CHECK(full.steps == all.steps);
                CHECK(m.valid && full.valid && m.steps < full.steps);
                CHECK(apart < 0.01f);
                CHECK(std::fabs(m.agree - full.agree) <= 2.0f);
                ++i;
            }
        }},
        {"too few samples or samples that do not agree give no model", [] {
            auto samples = BlockSamples(kMoves[3]);
            size_t kept = 0;
            for (auto& a : samples) a.confirmed = kept++ < 200;
            CHECK(!screen::Fit(samples.data(), samples.size(), kW, kH).valid);
            for (auto& a : samples) a.confirmed = true;
            CHECK(screen::Fit(samples.data(), samples.size(), kW, kH).valid);
            // Every sample its own random vector: nothing to agree with.
            Rng rng{99};
            for (auto& a : samples) { a.vx = 80.0f * (rng.Next() - 0.5f); a.vy = 80.0f * (rng.Next() - 0.5f); }
            const screen::Model none = screen::Fit(samples.data(), samples.size(), kW, kH);
            std::printf("  random vectors: agree %.0f of %.0f, valid %d\n", none.agree, none.samples, none.valid ? 1 : 0);
            CHECK(!none.valid);
            // Unusable numbers are not samples.
            auto bad = BlockSamples(kMoves[3]);
            for (size_t i = 0; i < bad.size(); i += 3) { bad[i].vx = std::nanf(""); bad[i + 1].vy = 4000.0f; }
            const screen::Model m = screen::Fit(bad.data(), bad.size(), kW, kH);
            CHECK(m.valid && Against(m, kMoves[3]).worst < 0.35f);
        }},
        {"the model is not asked about depths nearer than its nearest agreeing sample", [] {
            // Only the sky and the far ground can be measured, and the samples carry a little noise.
            const Camera still = kMoves[0];
            auto samples = BlockSamples(still);
            Rng rng{7};
            float nearness_kept = 0;
            for (auto& a : samples) {
                a.confirmed = a.nearness < 0.004f;
                a.vx += 0.08f * rng.Gauss();
                a.vy += 0.08f * rng.Gauss();
                if (a.confirmed) nearness_kept = (std::max)(nearness_kept, a.nearness);
            }
            const screen::Model m = screen::Fit(samples.data(), samples.size(), kW, kH);
            CHECK(m.valid && m.nearness_limit <= nearness_kept && m.nearness_limit > 0);
            const Errors limited = Against(m, still);
            // The same terms asked about every depth: the parallax terms carry their noise ten times further.
            screen::Model open = m;
            open.nearness_limit = 1.0f;
            const Errors unlimited = Against(open, still);
            std::printf("  still scene, only depths under 0.004 measurable: worst false motion %.4f px limited, %.4f px if asked anyway\n", limited.worst,
                        unlimited.worst);
            CHECK(limited.worst < 0.08f);
            CHECK(unlimited.worst > 2 * limited.worst);
            float a0, a1, b0, b1;
            screen::Evaluate(m, 100.5f, 300.5f, m.nearness_limit, kW, kH, a0, a1);
            screen::Evaluate(m, 100.5f, 300.5f, 0.04f, kW, kH, b0, b1);
            CHECK(a0 == b0 && a1 == b1);
        }},
        {"a large near figure moving by itself cannot decide what the still far scene is handed", [] {
            Handed slowest;
            int i = 0;
            for (const float speed : {0.3f, 0.6f, 1.2f}) {
                const auto samples = FigureSamples(speed, 77);
                // The one fit with sample weights only (the fit as it was): the figure agrees with it (within
                // robust_px), holds most of the samples, and bends it.
                screen::Params samples_only;
                samples_only.tile_px = 0;
                const screen::Model one = screen::Fit(samples.data(), samples.size(), kW, kH, samples_only);
                CHECK(one.valid && one.agree > 0.98f * one.samples);
                const Handed before = HandedToFarScene([&](float) { return &one; });
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                CHECK(l.split.found && l.far_fit.valid && l.near_fit.valid);
                CHECK(l.split.nearness > 0.00075f && l.split.nearness < 0.009f);
                const Handed after = HandedToFarScene([&](float nearness) { return screen::ModelFor(l, nearness); });
                std::printf("  figure moving %.1f px: split at nearness %.5f (%.0f far samples, %.0f near, %.0f between)\n"
                            "      as it was:  still scene handed %.4f px, uneven %.4f, worst %.4f\n"
                            "      now:        still scene handed %.4f px, uneven %.4f, worst %.4f\n",
                            speed, l.split.nearness, l.split.far_samples, l.split.near_samples, l.split.stray, before.rms, before.uneven, before.worst,
                            after.rms, after.uneven, after.worst);
                // The fault: uneven false motion that grows with the figure's speed (the captures: 0.04 to 0.22 px).
                CHECK(before.uneven > 0.25f * speed);
                // The correction: what is left is the far samples' own noise, and it is the SAME numbers whatever the figure does.
                CHECK(after.uneven < 0.02f && after.worst < 0.05f);
                if (i == 0) slowest = after;
                else CHECK(after.rms == slowest.rms && after.uneven == slowest.uneven && after.worst == slowest.worst);
                // The figure is given its own group's fit, which follows it better than the one fit did.
                double own_one = 0, own_two = 0;
                int n = 0;
                for (const auto& a : samples) {
                    if (!OnFigure(a.px, a.py)) continue;
                    float ox, oy, tx, ty;
                    screen::Evaluate(one, a.px, a.py, a.nearness, kW, kH, ox, oy);
                    screen::Evaluate(*screen::ModelFor(l, a.nearness), a.px, a.py, a.nearness, kW, kH, tx, ty);
                    own_one += std::hypot(ox - a.vx, oy - a.vy);
                    own_two += std::hypot(tx - a.vx, ty - a.vy);
                    ++n;
                }
                std::printf("      the figure's own samples against the fit they follow: %.4f px with one fit, %.4f px with their own\n", own_one / n, own_two / n);
                CHECK(own_two <= own_one);
                ++i;
            }
        }},
        {"a figure moving by itself cannot bend still things at its own depth either, camera still or moving", [] {
            // The player on a rampart: the figure and the floor it stands on are one group of depths, a far
            // landscape is the other, and three blocks in ten of the landscape can be measured. Depth cannot
            // part the figure from the floor; the tiles' mean disagreement can.
            const auto kind = [](float px, float py) { // 0 far landscape, 1 the floor, 2 the figure
                const float u = (px - 0.5f * kW) / (0.13f * kW), v = (py - 0.6f * kH) / (0.4f * kH);
                return u * u + v * v < 1.0f ? 2 : py > 0.72f * kH ? 1 : 0;
            };
            const auto nearness_at = [&](float px, float py) {
                const int k = kind(px, py);
                if (k == 2) return 0.012f + 0.004f * std::sin(px * 0.03f);
                if (k == 1) return 0.008f + 0.012f * (py - 0.72f * kH) / (0.28f * kH);
                const float horizon = 0.45f * kH;
                return py < horizon ? 0.0f : 0.0003f + 0.0006f * (py - horizon) / (float(kH) - horizon);
            };
            int i = 0;
            for (const Camera& c : {kMoves[0], kMoves[3], kMoves[4], kMoves[5]}) {
                Rng rng{31};
                std::vector<screen::Sample> samples;
                for (uint32_t y = 4; y < kH; y += 8)
                    for (uint32_t x = 4; x < kW; x += 8) {
                        screen::Sample a;
                        a.px = float(x) + 0.5f;
                        a.py = float(y) + 0.5f;
                        a.nearness = nearness_at(a.px, a.py);
                        TrueFlow(c, a.px, a.py, a.nearness, a.vx, a.vy);
                        const int k = kind(a.px, a.py);
                        a.confirmed = k != 0 || rng.Next() < 0.3f;
                        a.vx += 0.15f * rng.Gauss();
                        a.vy += 0.15f * rng.Gauss();
                        if (k == 2) {
                            const float u = (a.px - 0.5f * kW) / (0.13f * kW), v = (a.py - 0.6f * kH) / (0.4f * kH);
                            a.vx += 0.6f * (0.8f * std::sin(3.1f * v + 0.4f) + 0.5f * u * v + 0.3f);
                            a.vy += 0.6f * (0.6f * std::cos(2.3f * u) - 0.4f * v * v + 0.5f * u);
                        }
                        samples.push_back(a);
                    }
                screen::Params samples_only;
                samples_only.tile_px = 0;
                const screen::Model was = screen::Fit(samples.data(), samples.size(), kW, kH, samples_only);
                const screen::Layers groups_only = screen::FitLayers(samples.data(), samples.size(), kW, kH, samples_only);
                const screen::Layers now = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                CHECK(was.valid && now.split.found && now.far_fit.valid && now.near_fit.valid);
                // Mean error against the camera's true motion on the still things: [0] landscape, [1] floor.
                double e_was[2] = {}, e_groups[2] = {}, e_now[2] = {};
                float worst_now[2] = {};
                int n[2] = {};
                for (uint32_t y = 1; y < kH; y += 3)
                    for (uint32_t x = 1; x < kW; x += 3) {
                        const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                        const int k = kind(px, py);
                        if (k == 2) continue;
                        const float e = nearness_at(px, py);
                        float tx, ty, ax, ay, gx, gy, bx, by;
                        TrueFlow(c, px, py, e, tx, ty);
                        screen::Evaluate(was, px, py, e, kW, kH, ax, ay);
                        screen::Evaluate(*screen::ModelFor(groups_only, e), px, py, e, kW, kH, gx, gy);
                        screen::Evaluate(*screen::ModelFor(now, e), px, py, e, kW, kH, bx, by);
                        e_was[k] += std::hypot(ax - tx, ay - ty);
                        e_groups[k] += std::hypot(gx - tx, gy - ty);
                        const float d = std::hypot(bx - tx, by - ty);
                        e_now[k] += d;
                        worst_now[k] = (std::max)(worst_now[k], d);
                        ++n[k];
                    }
                for (int k = 0; k < 2; ++k) { e_was[k] /= n[k]; e_groups[k] /= n[k]; e_now[k] /= n[k]; }
                std::printf("  %-22s landscape: as it was %.4f, depth groups alone %.4f, now %.4f (worst %.4f)\n"
                            "                         floor:     as it was %.4f, depth groups alone %.4f, now %.4f (worst %.4f)\n",
                            i == 0 ? "still" : i == 1 ? "turn" : i == 2 ? "walk + turn + look up" : "roll + strafe", e_was[0], e_groups[0], e_now[0],
                            double(worst_now[0]), e_was[1], e_groups[1], e_now[1], double(worst_now[1]));
                // As it was, both still things are bent; depth groups alone free the landscape and bend the floor more.
                CHECK(e_was[0] > 0.04 && e_was[1] > 0.04 && e_groups[1] > e_was[1]);
                // Now neither is.
                CHECK(e_now[0] < 0.04 && e_now[1] < 0.03);
                CHECK(e_now[0] < 0.5 * e_was[0] && e_now[1] < 0.5 * e_was[1]);
                ++i;
            }
        }},
        {"a rigid scene with two groups of depths keeps its exact camera motion", [] {
            int i = 0;
            for (const Camera& c : kMoves) {
                std::vector<screen::Sample> samples;
                for (uint32_t y = 4; y < kH; y += 8)
                    for (uint32_t x = 4; x < kW; x += 8) {
                        screen::Sample a;
                        a.px = float(x) + 0.5f;
                        a.py = float(y) + 0.5f;
                        a.nearness = TwoGroupNearness(a.px, a.py);
                        TrueFlow(c, a.px, a.py, a.nearness, a.vx, a.vy);
                        a.confirmed = true;
                        samples.push_back(a);
                    }
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                CHECK(l.split.found && l.far_fit.valid && l.near_fit.valid);
                float mean = 0, worst = 0, biggest = 0;
                int n = 0;
                for (uint32_t y = 0; y < kH; y += 3)
                    for (uint32_t x = 0; x < kW; x += 3) {
                        const float px = float(x) + 0.5f, py = float(y) + 0.5f, nearness = TwoGroupNearness(px, py);
                        float tx, ty, mx, my;
                        TrueFlow(c, px, py, nearness, tx, ty);
                        screen::Evaluate(*screen::ModelFor(l, nearness), px, py, nearness, kW, kH, mx, my);
                        const float d = std::hypot(mx - tx, my - ty);
                        mean += d;
                        worst = (std::max)(worst, d);
                        biggest = (std::max)(biggest, std::hypot(tx, ty));
                        ++n;
                    }
                mean /= float(n);
                std::printf("  %-24s largest motion %6.2f px  two-group fit error mean %.4f worst %.4f  (split at %.5f)\n", kMoveNames[i], biggest, mean, worst,
                            l.split.nearness);
                CHECK(mean < 0.05f && worst < 0.35f);
                ++i;
            }
        }},
        {"depths that run on without a gap are one group and the one fit, as before", [] {
            for (const Camera& c : kMoves) {
                // Sky at nearness 0 over ground that comes steadily nearer, and a wall: no two groups here.
                const auto samples = BlockSamples(c);
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                const screen::Model one = screen::Fit(samples.data(), samples.size(), kW, kH);
                CHECK(!l.split.found && !l.near_fit.valid && l.far_fit.valid == one.valid);
                for (int k = 0; k < screen::kTerms; ++k) CHECK(l.far_fit.theta[k] == one.theta[k]);
                CHECK(screen::ModelFor(l, 0.0f) == &l.far_fit && screen::ModelFor(l, 0.04f) == &l.far_fit);
            }
            // A gap needs enough samples on both sides, and a few strays inside it do not close it.
            auto samples = FigureSamples(0.6f, 5);
            CHECK(screen::FitLayers(samples.data(), samples.size(), kW, kH).split.found);
            int strays = 0;
            for (auto& a : samples)
                if (!OnFigure(a.px, a.py) && a.confirmed && strays < 3) { a.nearness = 0.003f; ++strays; }
            CHECK(screen::FitLayers(samples.data(), samples.size(), kW, kH).split.found);
            int kept = 0;
            for (auto& a : samples)
                if (OnFigure(a.px, a.py)) a.confirmed = kept++ < 200; // a small near thing: too few samples to be a group
            const screen::Layers small = screen::FitLayers(samples.data(), samples.size(), kW, kH);
            CHECK(!small.split.found && !small.near_fit.valid);
            // With neither group's fit valid there is no model at all; with one, the other's pixels are given it.
            screen::Layers none;
            CHECK(screen::ModelFor(none, 0.5f) == nullptr);
            screen::Layers only_far = screen::FitLayers(FigureSamples(0.6f, 5).data(), FigureSamples(0.6f, 5).size(), kW, kH);
            only_far.near_fit.valid = false;
            CHECK(screen::ModelFor(only_far, 0.012f) == &only_far.far_fit);
        }},
        {"on a mostly flat picture a pixel that cannot be measured follows the fit, never the search", [] {
            int i = 0;
            for (const Camera& c : {kMoves[0], kMoves[2], kMoves[4]}) {
                const Scene scene = MakeScene(c);
                const total::Image cur{scene.current.data(), kW, kH}, prev{scene.previous.data(), kW, kH};
                // The search: right to the whole pixel where there is texture; on flat ground it returns
                // whatever the jitter made of it, a different wrong vector on every block.
                Rng rng{4242u + uint32_t(i)};
                std::vector<float> raw(size_t(kW / 8) * (kH / 8) * 2);
                for (uint32_t by = 0; by < kH / 8; ++by)
                    for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                        const float px = float(bx * 8 + 4) + 0.5f, py = float(by * 8 + 4) + 0.5f;
                        float tx, ty;
                        TrueFlow(c, px, py, FarAt(px, py), tx, ty);
                        const total::Window w = total::WindowAt(cur, px, py);
                        float* r = &raw[(size_t(by) * (kW / 8) + bx) * 2];
                        if (w.contrast >= 0.03f) { r[0] = std::round(tx); r[1] = std::round(ty); }
                        else { r[0] = std::round(14.0f * (rng.Next() - 0.5f)); r[1] = std::round(14.0f * (rng.Next() - 0.5f)); }
                    }
                // The fit's samples: the block centres the pictures can measure.
                std::vector<screen::Sample> samples;
                for (uint32_t by = 0; by < kH / 8; ++by)
                    for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                        screen::Sample a;
                        a.px = float(bx * 8 + 4) + 0.5f;
                        a.py = float(by * 8 + 4) + 0.5f;
                        a.nearness = FarAt(a.px, a.py);
                        const float* r = &raw[(size_t(by) * (kW / 8) + bx) * 2];
                        a.confirmed = total::SamplePixel(cur, prev, a.px, a.py, true, r[0], r[1], a.vx, a.vy);
                        samples.push_back(a);
                    }
                const screen::Model model = screen::Fit(samples.data(), samples.size(), kW, kH);
                CHECK(model.valid);
                int pixels = 0, follows = 0, with = 0, own = 0, nothing = 0, guesses_old = 0, off_new = 0, off_old = 0, nearer = 0;
                double err_new = 0, err_old = 0, err_nearer = 0;
                for (uint32_t y = 12; y < kH - 12; y += 2)
                    for (uint32_t x = 12; x < kW - 12; x += 2) {
                        const float px = float(x) + 0.5f, py = float(y) + 0.5f, nearness = FarAt(px, py);
                        const float* r = &raw[(size_t(y / 8) * (kW / 8) + x / 8) * 2];
                        float sx, sy, tx, ty;
                        screen::Evaluate(model, px, py, nearness, kW, kH, sx, sy);
                        TrueFlow(c, px, py, nearness, tx, ty);
                        const total::Result now = total::MeasurePixel(cur, prev, px, py, true, r[0], r[1], {}, true, sx, sy);
                        ++pixels;
                        if (now.why == total::kScreen) { ++follows; CHECK(now.x == sx && now.y == sy && now.valid == total::kApproximate); }
                        else if (now.why == total::kStill) ++with;
                        else if (now.why == total::kMoving) ++own;
                        else ++nothing;
                        const float en = std::hypot(now.x - tx, now.y - ty);
                        if (nearness > model.nearness_limit && now.why == total::kScreen) {
                            // Nearer than anything measured: the motion of the nearest measured depth, no more.
                            float lx, ly;
                            TrueFlow(c, px, py, model.nearness_limit, lx, ly);
                            CHECK(std::hypot(now.x - lx, now.y - ly) < 0.3f);
                            ++nearer;
                            err_nearer += en;
                        } else {
                            err_new += en;
                            if (en > 1.0f) ++off_new;
                        }
                        // What 3621e3a8 handed on: the search's vector wherever the pixel was not confirmed.
                        const total::Result before = total::MeasurePixel(cur, prev, px, py, true, r[0], r[1]);
                        const float ox = before.valid == total::kMeasured ? before.x : r[0], oy = before.valid == total::kMeasured ? before.y : r[1];
                        if (before.valid != total::kMeasured) ++guesses_old;
                        const float eo = std::hypot(ox - tx, oy - ty);
                        err_old += eo;
                        if (eo > 1.0f) ++off_old;
                    }
                const Errors fit = Against(model, c, true);
                const int judged = pixels - nearer;
                std::printf("  %-22s cannot be measured %4.1f%% of pixels; fit error at the depths it measured: mean %.3f worst %.3f\n"
                            "      now:    follows the fit %4.1f%%  with the screen %4.1f%%  own vector %4.1f%%  mean error %.3f px  over 1 px %5.2f%%\n"
                            "      nearer than anything measured: %4.1f%% of pixels, given the nearest measured depth's motion, mean %.3f px short\n"
                            "      before: the search's vector on %4.1f%%  mean error %.3f px  over 1 px %5.2f%%\n",
                            i == 0 ? "still" : i == 1 ? "strafe" : "walk + turn + look up", 100.0 * follows / pixels, fit.mean, fit.worst, 100.0 * follows / pixels,
                            100.0 * with / pixels, 100.0 * own / pixels, err_new / judged, 100.0 * off_new / judged, 100.0 * nearer / pixels,
                            nearer ? err_nearer / nearer : 0.0, 100.0 * guesses_old / pixels, err_old / pixels, 100.0 * off_old / pixels);
                CHECK(nothing == 0);
                CHECK(follows > pixels / 2);            // most of the picture cannot be measured, as on a real frame
                CHECK(fit.mean < 0.08f && fit.worst < 0.5f);
                CHECK(err_new / judged < 0.1);
                CHECK(off_new < judged / 100);
                CHECK(nearer < pixels / 6);
                CHECK(off_old > pixels / 3);            // what the run showed: most of the screen handed guesses
                ++i;
            }
        }},
        // Flat cameras (Referee part 15, 2026-12-03): kinds of game not run yet. A map seen from above and a
        // side view have no perspective for the parallax terms to hold on to; these say what the fit does there.
        {"a map seen from above, all of it at one depth: a pan and a zoom are reproduced exactly", [] {
            for (const float depth : {0.0f, 0.3f, 1.0f}) { // a game that writes no depth, a flat world in the middle, one at the near end
                std::vector<screen::Sample> samples;
                for (uint32_t by = 0; by < kH / 8; ++by)
                    for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                        screen::Sample a;
                        a.px = float(bx * 8 + 4) + 0.5f; a.py = float(by * 8 + 4) + 0.5f; a.nearness = depth;
                        a.vx = 0.04f * (a.px - 0.5f * kW) + 7.0f; a.vy = 0.04f * (a.py - 0.5f * kH) - 3.0f; // zoom about the centre plus a pan
                        a.confirmed = true;
                        samples.push_back(a);
                    }
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                const screen::Model* m = screen::ModelFor(l, depth);
                CHECK(m && m->valid && !l.split.found);
                if (!m) continue;
                float worst = 0;
                for (const auto& a : samples) {
                    float x, y;
                    screen::Evaluate(*m, a.px, a.py, a.nearness, kW, kH, x, y);
                    worst = (std::max)(worst, std::hypot(x - a.vx, y - a.vy));
                }
                // A place at the depth's far end that cannot be measured (a cleared backdrop beyond the map's edge):
                // one depth cannot tell a turn from a slide, so the fit gives it half the pan. Stated, not corrected.
                float fx, fy;
                screen::Evaluate(*m, 0.5f * kW, 0.5f * kH, 0.0f, kW, kH, fx, fy);
                std::printf("  one depth %.1f: worst %.4f px over the map, agree %.0f of %.0f; a backdrop at the far end is given %.2f,%.2f of the pan 7,-3\n",
                            depth, worst, m->agree, m->samples, fx, fy);
                CHECK(worst < 0.01f && m->agree > 0.99f * m->samples);
            }
        }},
        {"a side view with scrolling layers apart in depth: each layer keeps its own speed", [] {
            // Three bands scrolling at speeds an artist chose (not in line with depth), under a sky that cannot be
            // measured. With a stretch of empty depths between them the far band is one group and the two near
            // bands the other; two depths are exactly what the parallax terms can hold.
            const float depths[3] = {0.02f, 0.1f, 0.6f}, speeds[3] = {2.0f, 5.0f, 14.0f};
            std::vector<screen::Sample> samples;
            auto band = [](uint32_t by) { return by < 12 ? -1 : by < 22 ? 0 : by < 34 ? 1 : 2; };
            for (uint32_t by = 0; by < kH / 8; ++by)
                for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                    screen::Sample a;
                    a.px = float(bx * 8 + 4) + 0.5f; a.py = float(by * 8 + 4) + 0.5f;
                    const int k = band(by);
                    if (k >= 0) { a.nearness = depths[k]; a.vx = speeds[k]; a.vy = 0; a.confirmed = true; }
                    samples.push_back(a);
                }
            const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
            CHECK(l.split.found && l.far_fit.valid && l.near_fit.valid);
            float worst = 0;
            for (const auto& a : samples) {
                if (!a.confirmed) continue;
                const screen::Model* m = screen::ModelFor(l, a.nearness);
                CHECK(m != nullptr);
                if (!m) continue;
                float x, y;
                screen::Evaluate(*m, a.px, a.py, a.nearness, kW, kH, x, y);
                worst = (std::max)(worst, std::hypot(x - a.vx, y - a.vy));
            }
            std::printf("  three layers apart in depth: worst %.4f px on the layers, split at %.4f\n", worst, l.split.nearness);
            CHECK(worst < 0.02f);
        }},
        {"a side view with layers close in depth: flat patches follow their own layer and the sky is told nothing", [] {
            // The same three bands within a factor 2.25 of depth: no empty stretch, one fit. Any two layers are a
            // camera walking sideways while it turns, so the fit settles on two and hands the sky above them that
            // camera's turn (the stated limit of 2026-12-03, Referee part 15). Now the picture's regions are asked:
            // the third layer, measured and moving together, contradicts the fit, so the fit is used nowhere and each
            // place gets its own tile's measured motion or nothing.
            // The last three sets are the stated limit: speeds in line with the layers' depths to within a pixel
            // (1, 3, 6 exactly; 1, 2, 4 and 0, 4, 9 nearly) ARE a camera's movement as far as any pair of pictures
            // can tell. Nothing contradicts, the fit stands, and the sky is given the turn's share.
            // `strays`: the middle layer is measured 2 px wrong along its last row of blocks (against the faster
            // layer) and in one block of six elsewhere, as the real search does there (RTX, b1cab99). Those few once
            // silenced every region of that layer, and the fit passed for a camera's movement.
            struct Speeds { float s[3]; bool like_a_camera = false; bool strays = false; };
            for (const Speeds sp : {Speeds{{2.0f, 5.0f, 14.0f}}, Speeds{{1.0f, 3.0f, 9.0f}}, Speeds{{-4.0f, -9.0f, -20.0f}}, Speeds{{3.0f, 3.0f, 12.0f}}, Speeds{{6.0f, 2.0f, 10.0f}}, Speeds{{2.0f, 5.0f, 14.0f}, false, true}, Speeds{{1.0f, 3.0f, 6.0f}, true}, Speeds{{1.0f, 2.0f, 4.0f}, true}, Speeds{{0.0f, 4.0f, 9.0f}, true}}) {
                const float depths[3] = {0.02f, 0.03f, 0.045f};
                std::vector<screen::Sample> samples;
                auto band = [](uint32_t by) { return by < 12 ? -1 : by < 22 ? 0 : by < 34 ? 1 : 2; };
                Rng rng{17};
                for (uint32_t by = 0; by < kH / 8; ++by)
                    for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                        screen::Sample a;
                        a.px = float(bx * 8 + 4) + 0.5f; a.py = float(by * 8 + 4) + 0.5f;
                        const int k = band(by);
                        // Four blocks in ten of a layer can be measured, with the measurement's own noise; the rest is flat.
                        if (k >= 0) { a.nearness = depths[k]; a.vx = sp.s[k] + 0.15f * rng.Gauss(); a.vy = 0.15f * rng.Gauss(); a.confirmed = rng.Next() < 0.4f;
                            if (sp.strays && k == 1 && (by == 33 || (bx + by) % 6 == 0)) a.vx += 2.0f; }
                        samples.push_back(a);
                    }
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                CHECK(!l.split.found);
                // What the fit alone would hand the sky, and what it is handed now. (Speeds no bend can follow leave
                // no fit at all: before, nothing anywhere followed anything; the tiles still speak for themselves.)
                float old_x = 0, old_y = 0;
                if (l.far_fit.valid) screen::Evaluate(l.far_fit, 0.5f * kW, 44.5f, 0.0f, kW, kH, old_x, old_y);
                int sky = 0, sky_given = 0;
                for (uint32_t by = 0; by < 12; ++by)
                    for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                        float x, y;
                        ++sky;
                        if (screen::Given(l, float(bx * 8 + 4) + 0.5f, float(by * 8 + 4) + 0.5f, 0.0f, kW, kH, {}, x, y)) ++sky_given;
                    }
                // Flat blocks inside the layers: given their own layer's speed, by region.
                int flat = 0, flat_given = 0, flat_region = 0;
                float worst = 0, worst_old = 0;
                for (const auto& a : samples) {
                    const int k = band(uint32_t(a.py) / 8);
                    if (k < 0 || a.confirmed) continue;
                    ++flat;
                    float ox = 0, oy = 0;
                    if (l.far_fit.valid) screen::Evaluate(l.far_fit, a.px, a.py, depths[k], kW, kH, ox, oy);
                    worst_old = (std::max)(worst_old, std::hypot(ox - sp.s[k], oy));
                    float x, y;
                    bool by_region = false;
                    if (!screen::Given(l, a.px, a.py, depths[k], kW, kH, {}, x, y, &by_region)) continue;
                    ++flat_given;
                    flat_region += by_region ? 1 : 0;
                    worst = (std::max)(worst, std::hypot(x - sp.s[k], y));
                }
                std::printf("  layers at %.0f, %.0f, %.0f px%s: the fit alone %s the sky %.2f px; now %d of %d sky places are given a movement.\n"
                            "      flat blocks inside the layers: %d of %d given their layer's speed (%d by region), worst %.2f px off (the fit alone: %.2f)\n",
                            sp.s[0], sp.s[1], sp.s[2], sp.strays ? " (middle layer measured 2 px wrong here and there)" : "", l.far_fit.valid ? "handed" : "did not exist and handed", old_x, sky_given, sky, flat_given, flat, flat_region, worst, worst_old);
                std::printf("      %d of the %d regions that speak contradict the fit: %s\n", l.far_parts.contradicting, l.far_parts.speaking, l.far_parts.one_movement ? "still a camera's movement" : "not a camera's movement");
                CHECK(l.far_parts.one_movement == sp.like_a_camera);
                if (sp.like_a_camera) { CHECK(sky_given == sky && worst < screen::Params{}.consensus_px); continue; }
                CHECK(sky_given == 0);                 // nothing in the picture says how the sky moves
                CHECK(flat_given > flat * 8 / 10);     // a flat patch inside a layer still scrolls with it
                CHECK(worst < 1.1f);                   // a tile across two layers that differ by less than its samples' spread: their mean
            }
        }},
        {"an ordinary camera pan over ground under a sky: no region contradicts the fit and nothing changes", [] {
            // The control. Sky that cannot be measured over ground and a wall, the camera turning, walking, both:
            // every region that speaks lies within half a pixel of the fit, so every place is given the fit's answer
            // exactly as before, the sky included, and no tile is asked.
            for (const Camera& c : kMoves) {
                auto samples = BlockSamples(c);
                Rng rng{5};
                for (auto& a : samples) {
                    if (a.nearness <= 0.0f || rng.Next() > 0.35f) a.confirmed = false; // the sky and most of the ground: flat
                    a.vx += 0.15f * rng.Gauss(); a.vy += 0.15f * rng.Gauss();
                }
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                CHECK(l.far_fit.valid);
                int places = 0, same = 0, regions = 0;
                float widest = 0;
                for (uint32_t y = 4; y < kH; y += 8)
                    for (uint32_t x = 4; x < kW; x += 8) {
                        const float px = float(x) + 0.5f, py = float(y) + 0.5f, e = FarAt(px, py);
                        const screen::Model* m = screen::ModelFor(l, e);
                        if (!m) continue;
                        ++places;
                        float fx, fy, gx, gy;
                        bool by_region = false;
                        screen::Evaluate(*m, px, py, e, kW, kH, fx, fy);
                        if (screen::Given(l, px, py, e, kW, kH, {}, gx, gy, &by_region) && gx == fx && gy == fy) ++same;
                        regions += by_region ? 1 : 0;
                    }
                for (size_t t = 0; t < l.far_parts.measured.size(); ++t)
                    if (l.far_parts.measured[t]) widest = (std::max)(widest, screen::Contradiction(l.far_parts, t));
                std::printf("  pan/walk: %d of %d places given the fit's own answer; %d regions speak, the most the fit leaves unexplained in one %.3f px, %d contradict\n", same, places, l.far_parts.speaking, widest, l.far_parts.contradicting);
                CHECK(l.far_parts.one_movement && l.far_parts.contradicting == 0);
                CHECK(same == places && regions == 0);
                CHECK(widest < 0.5f * screen::Params{}.consensus_px);
            }
        }},
        {"a straight edge between two flat areas does not speak for its region", [] {
            // A picture panning 5 px. In some regions the only thing to see is the straight edge between a flat sky and a
            // flat stretch of ground: one row of eight blocks. Along that edge nothing can be measured; the search says
            // "still" and the pictures confirm it (RTX, 3e61518: 8 samples at 0.00 px in a 5 px pan). Such samples show
            // movement one way only and do not speak. Counted as if they showed both, the same samples contradict a fit
            // that is right and the flat stretch under them is told to stand still.
            for (const bool both_ways : {false, true}) {
                std::vector<screen::Sample> samples;
                Rng rng{23};
                for (uint32_t by = 0; by < kH / 8; ++by)
                    for (uint32_t bx = 0; bx < kW / 8; ++bx) {
                        screen::Sample a;
                        a.px = float(bx * 8 + 4) + 0.5f; a.py = float(by * 8 + 4) + 0.5f;
                        const bool edge_region = (bx / 8) % 3 == 2 && by / 8 == 1;
                        if (by >= 8) { a.nearness = 0.03f; a.vx = -5.0f + 0.1f * rng.Gauss(); a.vy = 0.1f * rng.Gauss(); a.confirmed = rng.Next() < 0.4f; }
                        if (edge_region) { a.confirmed = by == 8; a.vx = 0.0f; a.vy = 0.0f; a.two_way = both_ways; }
                        samples.push_back(a);
                    }
                const screen::Layers l = screen::FitLayers(samples.data(), samples.size(), kW, kH);
                CHECK(l.far_fit.valid);
                int flat = 0, right = 0;
                for (const auto& a : samples) {
                    const uint32_t bx = uint32_t(a.px) / 8, by = uint32_t(a.py) / 8;
                    if (!((bx / 8) % 3 == 2 && by / 8 == 1) || by == 8) continue;
                    ++flat;
                    float x, y;
                    if (screen::Given(l, a.px, a.py, 0.03f, kW, kH, {}, x, y) && std::fabs(x + 5.0f) < 0.25f && std::fabs(y) < 0.25f) ++right;
                }
                std::printf("  edge samples counted as %s: %d regions contradict the fit, %d of %d flat places under the edge are given the pan\n",
                            both_ways ? "showing movement both ways (the old reading)" : "what they are", l.far_parts.contradicting, right, flat);
                if (both_ways) { CHECK(l.far_parts.contradicting > 0 && right < flat); }
                else { CHECK(l.far_parts.contradicting == 0 && right == flat && l.far_parts.one_movement); }
            }
        }},
    });
}
