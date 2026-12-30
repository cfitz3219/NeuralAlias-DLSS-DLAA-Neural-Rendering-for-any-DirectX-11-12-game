// A generated picture's world goes on moving behind a see-through interface, and a solid interface stays solid
// (core/see_through.hpp). Each picture: a detailed world, an interface over it, and the world moved on.
#include "test_support.hpp"
#include "core/see_through.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>

namespace {
using Fn = std::function<double(int, int)>;
double World(double x, double y) { return 0.45 + 0.16 * std::sin(x * 0.55 + y * 0.21) + 0.14 * std::sin(y * 0.71 - x * 0.13) + 0.06 * std::sin(x * 1.9) * std::cos(y * 1.6); }

struct Errors { double now = 0, frozen = 0, share = 0; };
// Interface colour and opacity by place; the world behind it moves 5 pixels.
Errors Run(const Fn& colour, const Fn& alpha)
{
    Errors e;
    int n = 0;
    for (int y = 0; y < 60; ++y)
        for (int x = 0; x < 60; ++x) {
            const auto laid = [&](int px, int py, double w) { const double a = alpha(px, py); return a * colour(px, py) + (1 - a) * w; };
            float d[25], b[25];
            int k = 0;
            for (int j = -2; j <= 2; ++j)
                for (int i = -2; i <= 2; ++i, ++k) { b[k] = float(World(x + i, y + j)); d[k] = float(laid(x + i, y + j, World(x + i, y + j))); }
            const double below = b[12], drawn = d[12], moved = World(x + 5, y + 1), right = laid(x, y, moved);
            const double s = na::see_through::Share(d, b, 25, float(std::fabs(drawn - below)));
            e.now += std::fabs(drawn + s * (moved - below) - right);
            e.frozen += std::fabs(drawn - right);
            e.share += s;
            ++n;
        }
    e.now /= n; e.frozen /= n; e.share /= n;
    return e;
}
Fn Flat(double v) { return [v](int, int) { return v; }; }

// The smaller window: the game draws at half the size with a shift that changes every picture; DLSS's full-size picture is
// calm and sharp, made from the picture before the layer. `layer(small picture, x, y)` is what the game shows. How far a
// full-size pixel swings over a cycle of shifts, with the interface laid back by the rule given.
enum class Rule { AddTheChange, ShowThrough };
double Branches(double x, double y) { return 0.45 + 0.22 * std::sin(x * 1.1 + y * 0.35) + 0.15 * std::sin(y * 0.9 - x * 0.5); }
using Layer = std::function<double(const Fn&, int, int)>;
double Swing(const Layer& layer, Rule rule)
{
    double worst = 0, sum = 0; int n = 0;
    for (int fy = 40; fy < 80; fy += 3)
        for (int fx = 40; fx < 80; fx += 3) {
            double lo = 1e9, hi = -1e9;
            for (int t = 0; t < 32; ++t) {
                const double jx = std::fmod(0.5 + t * 0.7548776662, 1.0) - 0.5, jy = std::fmod(0.5 + t * 0.5698402910, 1.0) - 0.5;
                const Fn below = [&](int x, int y) { return Branches((x + 0.5 + jx) * 2, (y + 0.5 + jy) * 2); };
                const double sx = (fx + 0.5) / 2 - 0.5, sy = (fy + 0.5) / 2 - 0.5;
                const int bx = int(std::floor(sx)), by = int(std::floor(sy));
                const auto smooth = [&](const Fn& p) {
                    const double u = sx - bx, v = sy - by;
                    return (p(bx, by) * (1 - u) + p(bx + 1, by) * u) * (1 - v) + (p(bx, by + 1) * (1 - u) + p(bx + 1, by + 1) * u) * v;
                };
                const Fn drawn = [&](int x, int y) { return layer(below, x, y); };
                const double dr = smooth(drawn), be = smooth(below), finished = Branches(fx + 0.5, fy + 0.5), change = std::fabs(dr - be);
                double shown;
                if (rule == Rule::AddTheChange) {
                    const double solid = na::see_through::Smooth(0.10f, 0.30f, float(change));
                    shown = (finished + dr - be) * (1 - solid) + dr * solid;
                } else {
                    float d[25], b[25]; int k = 0;
                    for (int j = -2; j <= 2; ++j)
                        for (int i = -2; i <= 2; ++i, ++k) { b[k] = float(below(fx / 2 + i, fy / 2 + j)); d[k] = float(drawn(fx / 2 + i, fy / 2 + j)); }
                    shown = dr + na::see_through::Share(d, b, 25, float(change)) * (finished - be);
                }
                lo = std::min(lo, shown); hi = std::max(hi, shown);
            }
            worst = std::max(worst, hi - lo); sum += hi - lo; ++n;
        }
    std::printf("swing: %.4f on average, %.4f at worst\n", sum / n, worst);
    return sum / n;
}
double Blur(const Fn& below, int x, int y)
{
    double s = 0;
    for (int j = -5; j <= 5; ++j) for (int i = -5; i <= 5; ++i) s += below(x + i, y + j);
    return s / 121;
}
double Shade(const Fn& below, int x, int y) { return 0.5 * below(x, y); }
// Of 32 x 32 places: changed, with detail under them, and lost.
bool Remade(const Layer& layer, const Fn& below, float limit = .5f)
{
    uint32_t hits = 0, there = 0, lost = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            float d[25], b[25]; int k = 0;
            for (int j = -2; j <= 2; ++j)
                for (int i = -2; i <= 2; ++i, ++k) { b[k] = float(below(x * 7 + i, y * 7 + j)); d[k] = float(layer(below, x * 7 + i, y * 7 + j)); }
            if (std::fabs(d[12] - b[12]) <= 4.f / 255) continue;
            const auto seen = na::see_through::DetailAt(d, b, 25);
            ++hits; there += seen.there; lost += seen.lost;
        }
    std::printf("changed %u, detail %u, lost %u\n", hits, there, lost);
    return na::see_through::RemakesTheWorld(hits, there, lost, 1024, limit);
}
} // namespace

int main()
{
    return test::run({
    {"a dark glass panel: the world behind it moves on", [] {
        const auto e = Run(Flat(0.02), Flat(0.6));
        std::printf("glass: off by %.4f, frozen %.4f, share %.2f\n", e.now, e.frozen, e.share);
        CHECK(e.now < 0.15 * e.frozen);
    }},
    {"a red flash over the whole screen", [] {
        const auto e = Run(Flat(0.95), Flat(0.45));
        std::printf("flash: off by %.4f, frozen %.4f\n", e.now, e.frozen);
        CHECK(e.now < 0.15 * e.frozen);
    }},
    {"a faint shade", [] {
        const auto e = Run(Flat(0.0), Flat(0.15));
        CHECK(e.now < 0.25 * e.frozen);
    }},
    {"a solid panel keeps nothing of the world", [] {
        const auto e = Run(Flat(0.9), Flat(1.0));
        std::printf("solid: off by %.4f, share %.3f\n", e.now, e.share);
        CHECK(e.now < 0.02);
    }},
    {"solid letters on the bare world: no more of the moving world in them than a trace", [] {
        const auto stroke = [](int x, int y) { return (x % 9) < 3 || (y % 11) < 2 ? 1.0 : 0.0; };
        double off = 0; int n = 0;
        for (int y = 0; y < 60; ++y)
            for (int x = 0; x < 60; ++x) {
                if (stroke(x, y) < 1) continue;
                float d[25], b[25]; int k = 0;
                for (int j = -2; j <= 2; ++j)
                    for (int i = -2; i <= 2; ++i, ++k) { b[k] = float(World(x + i, y + j)); d[k] = stroke(x + i, y + j) > 0 ? 1.f : b[k]; }
                off += std::fabs(na::see_through::Share(d, b, 25, std::fabs(d[12] - b[12])) * (World(x + 5, y + 1) - b[12]));
                ++n;
            }
        std::printf("letters: off by %.4f\n", off / n);
        CHECK(off / n < 0.03);
    }},
    {"the bare world beside them is the generated picture's", [] {
        const auto e = Run(Flat(0.5), Flat(0.0));
        CHECK(e.now < 1e-6);
    }},
    {"a blurred background behind a menu does not shake with the game's shift", [] {
        const double before = Swing(Blur, Rule::AddTheChange), now = Swing(Blur, Rule::ShowThrough);
        CHECK(before > 0.10); // the fault: a tenth of the brightness range and more, every picture
        CHECK(now < 0.02);
    }},
    {"a dimmed background behind a menu is DLSS's calm one", [] {
        const double before = Swing(Shade, Rule::AddTheChange), now = Swing(Shade, Rule::ShowThrough);
        CHECK(before > 0.05);
        CHECK(now < 0.03);
    }},
    {"a layer that drew the world anew is told from an interface", [] {
        const Fn world = [](int x, int y) { return World(x, y); };
        CHECK(Remade(Blur, world));
        CHECK(Remade([](const Fn& b, int x, int y) { return 0.6 * Blur(b, x, y); }, world));       // blurred and dimmed
        CHECK(Remade(Blur, [](int x, int y) { return y < 150 ? 0.7 : World(x, y); }, .2f));          // under an empty sky
        CHECK(!Remade(Shade, world));                                                               // dimmed only
        CHECK(!Remade([](const Fn& b, int x, int y) { return 0.45 * 0.95 + 0.55 * b(x, y); }, world)); // a flash
        CHECK(!Remade([](const Fn& b, int x, int y) { return x < 90 ? 0.2 : b(x, y); }, world));       // panels
        CHECK(!Remade([](const Fn& b, int x, int y) { return b(x, y) + (((x * 7 + y * 13) & 3) - 1.5) * 0.04; }, world)); // grain
        CHECK(!Remade([](const Fn&, int, int) { return 0.9; }, [](int, int) { return 0.2; }));      // nothing under it to lose
    }},
    });
}
