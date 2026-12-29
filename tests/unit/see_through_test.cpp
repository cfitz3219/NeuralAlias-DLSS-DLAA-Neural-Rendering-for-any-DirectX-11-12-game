// A generated picture's world goes on moving behind a see-through interface, and a solid interface stays solid
// (core/see_through.hpp). Each picture: a detailed world, an interface over it, and the world moved on.
#include "test_support.hpp"
#include "core/see_through.hpp"
#include <cmath>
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
    });
}
