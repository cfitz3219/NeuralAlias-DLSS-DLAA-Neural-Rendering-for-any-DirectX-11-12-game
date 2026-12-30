// DLSS's own exposure turned down for lights far too bright for it (src/host_dx12/dlss/scene_exposure.hpp).
#include "host_dx12/dlss/scene_exposure.hpp"
#include <cstdio>
#include <vector>

using namespace na::dlss::scene_exposure;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

struct Part { double share, luma; };
static Measured Picture(const std::vector<Part>& parts)
{
    uint32_t bins[kBins] = {};
    for (const Part& p : parts) {
        const double at = (std::log2(p.luma + 1e-6) - kLowestStop) * kBinsPerStop;
        bins[static_cast<uint32_t>((std::min)((std::max)(at, 0.0), double(kBins - 1)))] += static_cast<uint32_t>(32640 * p.share + 0.5);
    }
    return Read(bins);
}
static bool Near(double a, double b, double part) { return std::fabs(a - b) <= part * b; }

int main()
{
    // The average and the bright end come out within the bins' quarter stop.
    const Measured lamp = Picture({{0.973, 0.0015}, {0.027, 6.8}});
    CHECK(lamp.valid && Near(lamp.bright, 6.8, 0.19));
    CHECK(Near(lamp.log_average, std::exp2(0.973 * std::log2(0.0015) + 0.027 * std::log2(6.8)), 0.1));
    // A dark room with a lamp: turned down until the lamp sits at the steady level.
    const float s = ScaleFor(lamp);
    CHECK(s < 0.1f && s > 0.01f);
    CHECK(Near(s * lamp.bright * kMiddleGrey / lamp.log_average, kSteadyUpTo, 0.01));

    // Scenes without such lights are left alone, exactly: at any brightness unit, dark or bright.
    for (const double unit : {0.001, 1.0, 5000.0}) {
        CHECK(ScaleFor(Picture({{0.5, 0.2 * unit}, {0.3, 0.6 * unit}, {0.2, 2.0 * unit}})) == 1.f);
        CHECK(ScaleFor(Picture({{1.0, 0.01 * unit}})) == 1.f);
        // ...and glints smaller than a thousandth of the picture do not count.
        CHECK(ScaleFor(Picture({{0.9995, 0.2 * unit}, {0.0005, 500.0 * unit}})) == 1.f);
    }
    // The rule does not depend on the game's brightness unit.
    CHECK(Near(ScaleFor(Picture({{0.97, 2.0}, {0.03, 2.0 * 4096}})), ScaleFor(Picture({{0.97, 0.125}, {0.03, 0.125 * 4096}})), 0.01));
    // It comes in from exactly 1: no step where it starts.
    CHECK(ScaleFor({true, kMiddleGrey, kSteadyUpTo}) == 1.f);
    CHECK(Near(ScaleFor({true, kMiddleGrey, kSteadyUpTo * 1.001f}), 1.0, 0.002));
    // Nothing usable: left alone. Never below the floor.
    uint32_t none[kBins] = {};
    CHECK(!Read(none).valid && ScaleFor(Read(none)) == 1.f);
    CHECK(ScaleFor(Picture({{1.0, 0.0}})) == 1.f);
    CHECK(ScaleFor({true, 1e-6f, 1e9f}) == kLowestScale);

    // Over time, at 60 pictures a second.
    Follow f;
    f.Take(1.f, 1, 1000);
    CHECK(f.scale == 1.f);
    uint64_t n = 1, ms = 1000;
    const auto run = [&](float target, int pictures) { for (int i = 0; i < pictures; ++i) f.Take(target, ++n, ms += 16); };
    float before = f.scale;
    run(0.05f, 1);
    CHECK(f.scale < before && f.scale > 0.05f); // no jump while a picture is on screen
    run(0.05f, 30);
    CHECK(Near(f.scale, 0.05, 0.02)); // half a second
    before = f.scale;
    run(1.f, 6);
    CHECK(f.scale > before && f.scale < 0.1f); // a flash's end does not swing it back at once
    run(1.f, 600);
    CHECK(f.scale == 1.f); // exactly
    // An older measurement coming late changes nothing.
    f.Take(0.05f, n - 1, ms + 1);
    CHECK(f.scale == 1.f);
    // After a restart the first measurement of the new scene counts at once, one of the old scene does not.
    f.Restarted(n + 3);
    f.Take(0.5f, n + 2, ms += 16);
    CHECK(f.scale > 0.5f);
    f.Take(0.1f, n + 3, ms += 16);
    CHECK(f.scale == 0.1f);

    if (!failures) std::printf("scene_exposure: all passed\n");
    return failures ? 1 : 0;
}
