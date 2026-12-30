// A scene change has to be seen where things are (core/scene_cut.hpp), not only in how often each brightness occurs. AMD's test is
// rebuilt here from its own source (ffx_opticalflow_generate_scd_histogram.h, ffx_opticalflow_compute_scd_divergence.h).
#include "test_support.hpp"
#include "core/scene_cut.hpp"
#include <array>
#include <functional>
#include <vector>

using namespace na::motion;

namespace {
constexpr int kW = 288, kH = 162, kCycle = 32;
struct Sample { float x, y; };
Sample Jitter(int frame)
{
    const int k = frame % kCycle + 1;
    const auto part = [](double v) { return float(v - std::floor(v) - .5); };
    return {part(k * .7548776662466927), part(k * .5698402909980532)};
}
struct Picture {
    std::vector<float> at = std::vector<float>(size_t(kW * kH));
    float operator()(float u, float v) const // linear, held at the edges
    {
        const float x = u * kW - .5f, y = v * kH - .5f, fx = x - std::floor(x), fy = y - std::floor(y);
        const auto one = [&](int px, int py) { return at[size_t((std::clamp)(py, 0, kH - 1)) * kW + size_t((std::clamp)(px, 0, kW - 1))]; };
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        return (one(ix, iy) * (1 - fx) + one(ix + 1, iy) * fx) * (1 - fy) + (one(ix, iy + 1) * (1 - fx) + one(ix + 1, iy + 1) * fx) * fy;
    }
};
using Scene = std::function<float(float x, float y)>;
// One sample a pixel at the frame's jitter, kept in 8 bits and then shifted back, as `encode` hands it to the engines.
Picture Draw(const Scene& s, int frame)
{
    const Sample j = Jitter(frame);
    Picture raw, out;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) raw.at[size_t(y) * kW + size_t(x)] = std::round(s(float(x) + .5f - j.x, float(y) + .5f - j.y) * 255.f) / 255.f;
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x)
            out.at[size_t(y) * kW + size_t(x)] = std::round(raw((float(x) + .5f + j.x) / kW, (float(y) + .5f + j.y) / kH) * 255.f) / 255.f;
    return out;
}

using Histogram = std::array<double, 256>;
std::array<Histogram, 9> Histograms(const Picture& p)
{
    std::array<Histogram, 9> h{};
    const int dx = kW / 3, dy = kH / 3;
    for (int n = 0; n < 9; ++n)
        for (int y = 0; y < dy; ++y)
            for (int x = 0; x < dx; ++x) ++h[size_t(n)][size_t(p.at[size_t(n / 3 * dy + y) * kW + size_t(n % 3 * dx + x)] * 255.f + .5f)];
    return h;
}
Histogram Filtered(const Histogram& h, int shift)
{
    static constexpr double k[11]{.0088122291, .027143577, .065114059, .12164907, .17699835, .20056541, .17699835, .12164907, .065114059, .027143577, .0088122291};
    Histogram f{};
    for (int i = 0; i < 256; ++i) {
        double v = 1;
        for (int j = 0; j < 11; ++j) v += k[j] * h[size_t((std::clamp)(i + j - 5, 0, 255))];
        if (shift == 0) f[size_t(i ? i - 1 : 255)] = i ? v : 1;
        if (shift == 1) f[size_t(i)] = v;
        if (shift == 2) f[size_t(i == 255 ? 0 : i + 1)] = i == 255 ? 1 : v;
    }
    double all = 0;
    for (double v : f) all += v;
    for (double& v : f) v /= all;
    return f;
}
bool AmdSaysCut(const Picture& now, const Picture& before)
{
    const auto a = Histograms(now), b = Histograms(before);
    double least = 1;
    for (int shift = 0; shift < 3; ++shift) {
        double sum = 0;
        for (size_t n = 0; n < 9; ++n) {
            const auto c = Filtered(a[n], shift), p = Filtered(b[n], 1);
            double x = 0, y = 0;
            for (size_t i = 0; i < 256; ++i) { x += c[i] * std::log(c[i] / p[i]); y += p[i] * std::log(p[i] / c[i]); }
            sum += (1 - std::exp(-(std::fabs(x) + std::fabs(y)))) / 9;
        }
        least = (std::min)(least, sum);
    }
    return least > .45;
}
bool Seen(const Picture& now, const Picture& before) { return cut::Confirmed(cut::ChangedParts(now, before)); }

float Noise(int x, int y, unsigned seed)
{
    unsigned n = unsigned(x) * 73856093u ^ unsigned(y) * 19349663u ^ seed * 83492791u;
    n = (n ^ (n >> 13)) * 2654435761u;
    return float((n ^ (n >> 16)) & 1023u) / 1023.f;
}
float Blocks(float x, float y, float size, unsigned seed) { return Noise(int(std::floor(x / size)), int(std::floor(y / size)), seed); }
// Sticks thinner than a pixel, close together, before a sky.
Scene Branches(float sky, float wood, float every)
{
    return [=](float x, float y) {
        const float a = x + y * .37f, b = x * .21f + y;
        return a - every * std::floor(a / every) < .7f || b - 2 * every * std::floor(b / (2 * every)) < .6f ? wood : sky;
    };
}
Scene Rooms(float dark, float light, unsigned seed)
{
    return [=](float x, float y) { return dark + (light - dark) * (.7f * Blocks(x, y, 60.f, seed) + .3f * Blocks(x, y, 7.f, seed + 9)); };
}
} // namespace

int main()
{
    return test::run({
        {"a still picture is no new scene, however its brightnesses fall", [] {
            int amd = 0;
            for (const Scene& s : {Branches(.9f, .1f, 4.f), Branches(.9f, .1f, 9.f), Branches(.25f, .02f, 5.f), Branches(.05f, .6f, 6.f), Rooms(.1f, .8f, 3)}) {
                Picture before = Draw(s, 0);
                for (int f = 1; f <= kCycle; ++f) {
                    const Picture now = Draw(s, f);
                    amd += AmdSaysCut(now, before);
                    CHECK(!Seen(now, before));
                    before = now;
                }
            }
            std::printf("  AMD's test alone called %d of %d still pairs a new scene\n", amd, 5 * kCycle);
            CHECK(amd > 0);
        }},
        {"another scene is one", [] {
            for (unsigned i = 0; i < 12; ++i) {
                const auto before = Draw(Rooms(.05f, .5f, i), 3), now = Draw(Rooms(.1f, .9f, i + 50), 4);
                CHECK(Seen(now, before));
            }
            CHECK(Seen(Draw(Rooms(.02f, .15f, 1), 5), Draw(Rooms(.02f, .15f, 2), 4))); // from one dark room to another
            CHECK(Seen(Draw(Branches(.9f, .1f, 5.f), 5), Draw(Rooms(.1f, .5f, 2), 4)));
            CHECK(Seen(Draw([](float, float) { return 0.f; }, 5), Draw(Rooms(.1f, .5f, 2), 4)));
        }},
    });
}
