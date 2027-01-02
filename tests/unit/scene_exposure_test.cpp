// DLSS's own exposure turned down for lights far too bright for it (src/host_dx12/dlss/scene_exposure.hpp).
#include "host_dx12/dlss/scene_exposure.hpp"
#include <cstdio>
#include <vector>

using namespace na::dlss::scene_exposure;
static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

struct Part { double share, luma; bool smooth = false; };
static Measured Picture(const std::vector<Part>& parts)
{
    uint32_t all[kBins] = {}, smooth[kBins] = {};
    for (const Part& p : parts) {
        const double at = (std::log2(p.luma + 1e-6) - kLowestStop) * kBinsPerStop;
        const auto bin = static_cast<uint32_t>((std::min)((std::max)(at, 0.0), double(kBins - 1)));
        const auto n = static_cast<uint32_t>(130560 * p.share + 0.5);
        all[bin] += n;
        if (p.smooth) smooth[bin] += n;
    }
    return Read(all, smooth);
}
static bool Near(double a, double b, double part) { return std::fabs(a - b) <= part * b; }

int main()
{
    // A dark room with a smooth lamp (Battlefield 4's numbers): the lamp comes down to the steady level.
    const Measured lamp = Picture({{0.973, 0.00143}, {0.02, 6.8, true}, {0.007, 5.0}});
    CHECK(lamp.valid && Near(lamp.log_average, 0.0018, 0.1));
    CHECK(Near(lamp.level, 6.8 * kMiddleGrey / lamp.log_average, 0.1));
    CHECK(Near(ScaleFor(lamp) * lamp.level, kSteady, 0.01));
    // Its small lamp, a thousandth of the picture, is held down as far.
    CHECK(Near(ScaleFor(Picture({{0.999, 0.002}, {0.001, 6.0, true}})), kSteady / (6.0 * kMiddleGrey / 0.002), 0.15));

    // Left alone, exactly, at any brightness unit:
    for (const double unit : {0.001, 1.0, 100.0}) { // the last one reaches the brightest a 16-bit picture can hold, and past it
        CHECK(ScaleFor(Picture({{0.5, 0.2 * unit, true}, {0.3, 0.6 * unit, true}, {0.2, 2.0 * unit, true}})) == 1.f);
        CHECK(ScaleFor(Picture({{1.0, 0.01 * unit, true}})) == 1.f);
        CHECK(ScaleFor(Picture({{0.99, 0.28 * unit}, {0.01, 230.0 * unit}})) == 1.f);          // daylight: bright, but textured
        CHECK(ScaleFor(Picture({{0.99, 0.28 * unit}, {0.01, 5000.0 * unit, true}})) == 1.f);   // a sun DLSS shows as plain white
        CHECK(ScaleFor(Picture({{0.9999, 0.2 * unit}, {0.0001, 500.0 * unit, true}})) == 1.f); // a glint
    }
    // The rule does not depend on the game's brightness unit.
    CHECK(Near(ScaleFor(Picture({{0.97, 2.0}, {0.03, 2.0 * 4096, true}})), ScaleFor(Picture({{0.97, 0.125}, {0.03, 0.125 * 4096, true}})), 0.01));
    // It comes in from exactly 1 and without a step, by share and by brightness.
    CHECK(ScaleFor({true, 1, kShareFrom, 800}) == 1.f && ScaleFor({true, 1, kShareFrom * 1.01f, 800}) > 0.98f);
    CHECK(Breaks(kBreaksFrom) == 0.f && Breaks(kBreaksFrom * 1.01f) < 0.02f && Breaks(500) == 1.f);
    CHECK(Breaks(kWhiteFully) == 0.f && Breaks(kWhiteFully * 0.99f) < 0.05f && Breaks(0) == 0.f);
    // Nothing usable: left alone. Never below the floor.
    uint32_t none[kBins] = {};
    CHECK(!Read(none, none).valid && ScaleFor(Read(none, none)) == 1.f && LitFrom(Read(none, none)) == 0.f);
    CHECK(ScaleFor(Picture({{1.0, 0.0, true}})) == 1.f);
    CHECK(ScaleFor({true, 1, 1, 1e9f}) == kLowestScale);
    // What the pass skips can never count.
    CHECK(Breaks(LitFrom(lamp) * kMiddleGrey / lamp.log_average) == 0.f);

    // Over time, at 60 pictures a second.
    Follow f;
    f.Take(1.f, 1, 1000);
    CHECK(f.scale == 1.f);
    uint64_t n = 1, ms = 1000;
    const auto run = [&](float target, int pictures) { for (int i = 0; i < pictures; ++i) f.Take(target, ++n, ms += 16); };
    float before = f.scale;
    run(0.05f, 1);
    CHECK(f.scale < before && f.scale > 0.7f); // no leap while a picture is on screen
    f.Take(0.05f, ++n, ms += 5000);
    CHECK(f.scale > 0.35f); // nor after a long pause
    run(0.05f, 90);
    CHECK(Near(f.scale, 0.05, 0.02)); // a second and a half
    // A lamp that blinks, or shows more and less of its smooth part, does not swing it.
    before = f.scale;
    for (int i = 0; i < 10; ++i) { run(1.f, 40); run(0.3f, 20); run(0.05f, 10); }
    CHECK(Near(f.scale, before, 0.02));
    run(1.f, 100);
    CHECK(Near(f.scale, before, 0.02)); // held for two seconds after its end
    run(1.f, 40);
    CHECK(f.scale > before * 1.2f && f.scale < 0.5f); // then slowly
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
