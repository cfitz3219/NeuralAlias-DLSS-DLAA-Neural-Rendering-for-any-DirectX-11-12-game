// A still screen stands still (core/same_picture.hpp, the CPU reference of same_tiles, same_view and same_still). A made-up
// screen of thin lines, taken at the samples of a jitter cycle; the vectors are what a measurement of such pictures says.
#include "test_support.hpp"
#include "core/same_picture.hpp"
#include <functional>

using namespace na::motion::same;

namespace {
constexpr int kW = 320, kH = 192, kGw = kW / kTile, kGh = kH / kTile, kCycle = 16;

struct Sample { float x, y; };
Sample Jitter(int frame)
{
    const int k = frame % kCycle + 1;
    const auto part = [](double v) { return float(v - std::floor(v) - .5); };
    return {part(k * .7548776662466927), part(k * .5698402909980532)};
}
// A line thinner than a pixel every eight pixels, slanted a little, that moved by `sx`: what one sample a pixel sees of it.
float Lines(int x, int y, Sample j, float sx)
{
    const float at = (float(x) + .5f - j.x - sx) + (float(y) + .5f - j.y) * .125f;
    return at - 8.f * std::floor(at / 8.f) < .6f ? .8f : .3f;
}

struct Vector { float x, y; };
struct Screen {
    std::function<float(int x, int y, int frame, Sample)> picture;
    std::function<Vector(int x, int y, int frame)> measured;
};
struct Result {
    std::vector<int8_t> verdicts;
    bool still = false;
    double Share(int verdict) const
    {
        double n = 0;
        for (const int8_t v : verdicts) n += v == verdict;
        return n / double(verdicts.size());
    }
};
// Every frame of `frames` pairs; the verdicts of the last one.
Result Run(const Screen& s, int frames = 40)
{
    std::vector<std::vector<Tile>> kept(size_t(frames), std::vector<Tile>(size_t(kGw * kGh)));
    std::vector<float> luma(size_t(kW * kH)), vx(luma.size()), vy(luma.size()), valid(luma.size(), 1.f);
    Result r;
    for (int f = 0; f < frames; ++f) {
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const size_t at = size_t(y) * kW + size_t(x);
                luma[at] = s.picture(x, y, f, Jitter(f));
                const Vector v = s.measured(x, y, f);
                vx[at] = v.x;
                vy[at] = v.y;
            }
        r.verdicts.assign(size_t(kGw * kGh), 0);
        for (int ty = 0; ty < kGh; ++ty)
            for (int tx = 0; tx < kGw; ++tx) {
                const size_t t = size_t(ty) * kGw + size_t(tx);
                kept[size_t(f)][t] = Measure(luma.data(), vx.data(), vy.data(), valid.data(), kW, kH, tx, ty,
                                             f ? &kept[size_t(f - 1)][t] : nullptr, f >= kCycle ? &kept[size_t(f - kCycle)][t] : nullptr,
                                             kCycle, r.verdicts[t]);
            }
        r.still = ViewStill(r.verdicts);
    }
    return r;
}
Vector Still(int, int, int) { return {0, 0}; }

// The false motion of a still thin line: a shift across or along the pattern, on most of a tile, other ones each pair.
Vector FalseMotion(int x, int y, int frame)
{
    uint32_t n = uint32_t(x / kTile) * 73856093u ^ uint32_t(y / kTile) * 19349663u ^ uint32_t(frame) * 83492791u;
    n = (n ^ (n >> 13)) * 2654435761u;
    n ^= n >> 16;
    if (n % 3u == 0u || (x + y) % 4 == 0) return {0, 0};
    static constexpr Vector ways[4]{{1, 0}, {-1, 0}, {-8, 1}, {8, -1}};
    return ways[(n >> 8) & 3u];
}

const auto lines = [](int x, int y, int, Sample j) { return Lines(x, y, j, 0); };
} // namespace


int main()
{
    return test::run({
        {"a still screen, whatever its lines were measured to do", [] {
            // A still screen whose pairs say nothing moves, and the same one whose lines are measured to jump about.
            Result r = Run({lines, Still});
            CHECK(r.still && r.Share(kSameDetail) == 1.0);
            r = Run({lines, FalseMotion});
            CHECK(r.still);
            CHECK(r.Share(kSameDetail) > .8);
        }},
        {"the error of the screen's fit is no movement", [] {
            // The error of the screen's fit, a tenth of a pixel over the whole screen, another way each pair, is no movement either.
            Result r = Run({lines, [](int, int, int f) { return Vector{.1f * std::cos(float(f) * 2.4f), .1f * std::sin(float(f) * 2.4f)}; }});
            CHECK(r.still && r.Share(kSameDetail) > .95);
        }},
        {"before the first sample comes round again nothing is known", [] {
            // Before the first sample comes round again nothing is known.
            Result r = Run({lines, Still}, kCycle);
            CHECK(!r.still && r.Share(kUnknown) == 1.0);
        }},
        {"a sliding pattern that looks the same again", [] {
            // Lines that slide by half a pixel a frame are back in place after one cycle (eight pixels, their period): the pictures are
            // the same, the pairs saw them go. The whole screen does it, and then only a belt in a still screen.
            const auto sliding = [](int x, int y, int f, Sample j) { return Lines(x, y, j, .5f * float(f % kCycle)); };
            Result r = Run({sliding, [](int, int, int) { return Vector{-.5f, 0}; }});
            CHECK(!r.still && r.Share(kChanged) == 1.0);
            // ... also where the measurement misses it in every fourth pair.
            r = Run({sliding, [](int, int, int f) { return f % 4 ? Vector{-.5f, 0} : Vector{0, 0}; }});
            CHECK(!r.still && r.Share(kChanged) == 1.0);
            const auto belt = [](int y) { return y >= 64 && y < 96; };
            r = Run({[&](int x, int y, int f, Sample j) { return belt(y) ? sliding(x, y, f, j) : Lines(x, y, j, 0); },
                     [&](int x, int y, int f) { return belt(y) ? Vector{-.5f, 0} : FalseMotion(x, y, f); }});
            CHECK(r.still);
            for (int tx = 0; tx < kGw; ++tx)
                for (int ty = 4; ty < 6; ++ty) CHECK(r.verdicts[size_t(ty * kGw + tx)] == kChanged && !Clear(r.verdicts, kGw, kGh, tx, ty, 0, true));
        }},
        {"a slow pan with an interface on it", [] {
            // A slow pan is not a still view, however small the step; the interface on it is the same and stays so.
            const auto hud = [](int x, int y) { return y < 48 && x < 160; };
            Result r = Run({[&](int x, int y, int f, Sample j) { return hud(x, y) ? Lines(x, y, {0, 0}, 0) : Lines(x, y, j, .07f * float(f)); },
                     [&](int x, int y, int) { return hud(x, y) ? Vector{0, 0} : Vector{-.07f, 0}; }});
            CHECK(!r.still);
            CHECK(r.verdicts[size_t(kGw + 1)] == kSameDetail && r.verdicts[size_t(8 * kGw + 5)] == kChanged);
        }},
        {"a flat screen says nothing", [] {
            // A flat screen says nothing about the view.
            Result r = Run({[](int, int, int, Sample) { return .4f; }, Still});
            CHECK(!r.still && r.Share(kSameFlat) == 1.0);
        }},
        {"which tiles stand still", [] {
            // Which tiles are handed on as standing still. Without a fit none is.
            std::vector<int8_t> map(9, int8_t(kSameDetail));
            CHECK(!Clear(map, 3, 3, 1, 1, -1.f, true));
            CHECK(Clear(map, 3, 3, 1, 1, .2f, false) && !Clear(map, 3, 3, 1, 1, .5f, false));
            CHECK(Clear(map, 3, 3, 1, 1, .5f, true) && !Clear(map, 3, 3, 1, 1, .9f, true));
            map.assign(9, int8_t(kSameFlat));
            CHECK(!Clear(map, 3, 3, 1, 1, 0, false) && Clear(map, 3, 3, 1, 1, 0, true));
            map.assign(9, int8_t(kChanged));
            map[4] = kSameDetail;
            CHECK(!Clear(map, 3, 3, 1, 1, 0, false) && Clear(map, 3, 3, 1, 1, 0, true) && !Clear(map, 3, 3, 0, 0, 0, true));
        }},
        {"what a pixel is asked to follow", [] {
            // What a pixel is asked to follow: the fit's error is not a motion, a pan is.
            float x = .3f, y = -.2f;
            StillScreen(false, x, y);
            CHECK(x == .3f && y == -.2f);
            StillScreen(true, x, y);
            CHECK(x == 0 && y == 0);
            x = 2.f;
            StillScreen(true, x, y);
            CHECK(x == 2.f);
        }},
    });
}
