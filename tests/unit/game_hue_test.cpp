// The menu's colours follow the game's picture, on an HDR screen as on an SDR one (overlay/glass/game_hue.hpp).
#include "test_support.hpp"
#include "host_dx12/overlay/glass/game_hue.hpp"
using namespace na::glass;
namespace {
double Linear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double Pq(double nits)
{
    const double p = std::pow(nits / 10000, 0.1593017578125);
    return std::pow((0.8359375 + 18.8515625 * p) / (1 + 18.6875 * p), 78.84375);
}
// An SDR colour as the game writes it on that screen, its white at `white` nits.
Rgb Written(const Rgb& c, uint32_t screen, double white)
{
    if (!screen) return c;
    const double r = Linear(c.r) * white, g = Linear(c.g) * white, b = Linear(c.b) * white;
    if (screen == 2) return {float(r / 80), float(g / 80), float(b / 80)};
    return {float(Pq(0.6274 * r + 0.3293 * g + 0.0433 * b)), float(Pq(0.0691 * r + 0.9195 * g + 0.0114 * b)), float(Pq(0.0164 * r + 0.0880 * g + 0.8956 * b))};
}
GameHue Of(const Rgb& c, uint32_t screen, double white)
{
    GameHue h;
    for (int i = 0; i < 100; ++i) h.Add(MenuColour(Written(c, screen, white), screen, float(white)), i % 2 == 0);
    return h;
}
} // namespace
int main()
{
    return test::run({
        {"a picture has the same leading colour on every kind of screen", [] {
            for (const Rgb& c : {Rgb{0.18f, 0.11f, 0.09f}, Rgb{0.2f, 0.4f, 0.7f}, Rgb{0.9f, 0.6f, 0.3f}}) {
                const GameHue sdr = Of(c, 0, 0);
                for (const uint32_t screen : {1u, 2u})
                    for (const double white : {200.0, 400.0}) {
                        const GameHue hdr = Of(c, screen, white);
                        CHECK(std::fabs(hdr.strength() - sdr.strength()) < 0.01);
                        CHECK(std::fabs(hdr.degrees() - sdr.degrees()) < 2.0f);
                        CHECK(hdr.strength() > GameHue::kGrey);
                    }
            }
        }},
        {"a colour brighter than the menu's white keeps its hue", [] {
            GameHue h;
            h.Add(MenuColour({4.0f, 9.0f, 30.0f}, 2, 200), true);
            CHECK(h.strength() > 0.3);
            CHECK(h.degrees() > 200 && h.degrees() < 260);
        }},
        {"grey, and what is no number, is no colour", [] {
            GameHue h;
            h.Add(MenuColour({5.0f, 5.0f, 5.0f}, 2, 200), false);
            h.Add(MenuColour({std::nanf(""), 1.0f, 0.0f}, 2, 200), false);
            h.Add(MenuColour({INFINITY, 1.0f, 0.0f}, 2, 200), false);
            h.Add(MenuColour({1.0f, 0.0f, std::nanf("")}, 2, 200), false);
            h.Add(MenuColour({std::nanf(""), 0.5f, 0.0f}, 1, 200), false);
            CHECK(h.strength() < GameHue::kGrey);
        }},
        {"how even the picture is behind the bar", [] {
            GameHue flat, busy;
            for (int i = 0; i < 100; ++i) {
                flat.Add({0.3f, 0.3f, 0.3f}, true);
                busy.Add({i % 2 ? 0.1f : 0.5f, 0.1f, 0.1f}, true);
            }
            CHECK(flat.bar_spread() < 1e-3 && std::fabs(flat.bar_mean() - 0.3) < 1e-3);
            CHECK(std::fabs(busy.bar_spread() - 0.2) < 1e-3);
        }},
    });
}
