// What stands off the jitter in a view at rest (core/referee_rest.hpp, RestMemory in core/referee.hpp), on pictures made here:
// a floor of thin lines, and a wall of windows whose edges all lie along the raster, taken at the program's own jitter.
#include "test_support.hpp"
#include "core/referee.hpp"
#include "core/temporal_jitter.hpp"
#include <functional>
#include <memory>

using namespace na::referee;

namespace {
constexpr uint32_t W = 640, H = 360;
constexpr unsigned kCycle = 16;

float Floor(float x, float y)
{
    const float horizon = H * .42f;
    if (y < horizon + 3) return .55f + .1f * y / H;
    const float z = 900.f / (y - horizon), u = (x - W / 2) * z / 350.f;
    const float a = u - std::floor(u), b = z - std::floor(z);
    if (a < .05f || b < .05f) return .75f;
    return .32f + .1f * float((int(std::floor(u)) + int(std::floor(z))) & 1) + .02f * std::sin(9.f * u) * std::sin(7.f * z);
}
float Windows(float x, float y)
{
    const float a = x / 12.3f - std::floor(x / 12.3f), b = y / 17.7f - std::floor(y / 17.7f);
    return a < .45f && b < .55f ? .7f : .25f;
}

struct View {
    std::function<float(float, float)> scene;
    std::function<bool(uint32_t x, uint32_t y)> off = [](uint32_t, uint32_t) { return false; }; // drawn without the jitter
    float at_x = 0, at_y = 0; // where the camera looks
    std::vector<Image> frames{};
    float jitter[kCycle][2]{};
    void Draw()
    {
        frames.clear();
        for (unsigned k = 0; k < kCycle; ++k) {
            const auto j = neural_alias::scene_jitter(k, kCycle, true, false);
            jitter[k][0] = float(j.x_pixels);
            jitter[k][1] = float(j.y_pixels);
            Image im{W, H, std::vector<float>(size_t(W) * H)};
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    const bool still = off(x, y);
                    im.v[size_t(y) * W + x] = scene(float(x) + .5f + at_x - (still ? 0 : jitter[k][0]), float(y) + .5f + at_y - (still ? 0 : jitter[k][1]));
                }
            frames.push_back(std::move(im));
        }
    }
};
struct Watch {
    std::unique_ptr<RestMemory> memory = std::make_unique<RestMemory>();
    uint32_t random = 7;
    unsigned frame = 100;
    // `pairs` pairs, half a second apart, at whatever samples the cycle has got to.
    Window Look(const View& view, int pairs, float moving = 0)
    {
        Window w;
        const std::vector<float> motion = [&] {
            std::vector<float> m(size_t(W) * H * 2, 0.f);
            for (size_t i = 0; i < m.size(); i += 2) m[i] = moving;
            return m;
        }();
        std::vector<float> data(kResultFloats, 0.f);
        for (int i = 0; i < pairs; ++i) {
            random = random * 1664525u + 1013904223u;
            frame += 20 + (random >> 16) % 30;
            const unsigned now = frame % kCycle, before = (frame + kCycle - 1) % kCycle;
            MotionInputs in;
            in.current = &view.frames[now];
            in.previous = &view.frames[before];
            in.motion = &motion;
            in.motion_w = W;
            in.motion_h = H;
            Sample s;
            for (int k = 0; k < 2; ++k) {
                in.jitter_now[k] = s.jitter_now[k] = view.jitter[now][k];
                in.jitter_before[k] = s.jitter_before[k] = view.jitter[before][k];
            }
            SampleThumb(view.frames[now], data.data() + BlockOffset(kThumbInput));
            SamplePoints(in, data.data() + BlockOffset(kPoints));
            s.data = data.data();
            s.have_motion = true;
            s.jitter_change = std::hypot(s.jitter_now[0] - s.jitter_before[0], s.jitter_now[1] - s.jitter_before[1]);
            s.rest = memory.get();
            w.Add(Score(s));
        }
        return w;
    }
};
View Make(float (*scene)(float, float), std::function<bool(uint32_t, uint32_t)> off = {})
{
    View v{scene};
    if (off) v.off = std::move(off);
    v.Draw();
    return v;
}
bool LowerThird(uint32_t, uint32_t y) { return y >= H * 2 / 3; }
bool Pieces(uint32_t x, uint32_t y) { return (x / 60) % 4 == 1 && (y / 60) % 3 == 2; }
} // namespace

int main()
{
    return test::run({
        {"thin lines drawn with the jitter are no fault, however many no sample crosses in one pair", [] {
            const View healthy = Make(Floor);
            Watch watch;
            watch.Look(healthy, 10);
            for (int window = 0; window < 4; ++window) {
                const Window w = watch.Look(healthy, 10);
                CHECK(w.RestJudged() && w.AtRest() > 500 && w.OffTheJitter() < .003f);
            }
        }},
        {"nor are edges that all lie along the raster", [] {
            const View healthy = Make(Windows);
            Watch watch;
            watch.Look(healthy, 10);
            const Window w = watch.Look(healthy, 30);
            CHECK(w.RestJudged() && w.OffTheJitter() < .006f);
        }},
        {"a part of the picture without the jitter is seen, a third of it or scattered pieces", [] {
            for (auto* scene : {Floor, Windows}) {
                Watch a, b;
                const View third = Make(scene, LowerThird), pieces = Make(scene, Pieces);
                a.Look(third, 10);
                b.Look(pieces, 10);
                const Window t = a.Look(third, 10), p = b.Look(pieces, 10);
                CHECK(t.RestJudged() && t.OffTheJitter() > .1f && t.OffTheJitter() < .6f);
                CHECK(p.RestJudged() && p.OffTheJitter() > .01f && p.OffTheJitter() < .15f);
            }
        }},
        {"put on the jitter it votes for it within a few pairs", [] {
            Watch watch;
            watch.Look(Make(Floor, LowerThird), 20);
            const View healthy = Make(Floor);
            watch.Look(healthy, 6);
            CHECK(watch.Look(healthy, 10).OffTheJitter() < .006f);
        }},
        {"after the view has moved nothing is said until it has rested long enough", [] {
            Watch watch;
            const View third = Make(Floor, LowerThird);
            watch.Look(third, 20);
            CHECK(watch.Look(third, 1, 3.f).AtRest() == 0); // it moves
            const Window first = watch.Look(third, 2);      // it stands again: too early, for either side
            CHECK(first.AtRest() == 0 && first.total.rest_young > 200 && !first.RestJudged());
            watch.Look(third, 8);
            CHECK(watch.Look(third, 10).OffTheJitter() > .1f);
        }},
        {"the same when it moved and stopped between two looks", [] {
            Watch watch;
            watch.Look(Make(Floor, LowerThird), 20);
            View turned = Make(Floor, LowerThird);
            turned.at_x = 37.f;
            turned.Draw();
            CHECK(watch.Look(turned, 1).AtRest() == 0);
        }},
        {"one pair of samples again and again proves nothing", [] {
            const View third = Make(Floor, LowerThird);
            Watch watch;
            for (int i = 0; i < 40; ++i) {
                watch.frame = 100;
                watch.random = 7;
                CHECK(watch.Look(third, 1).AtRest() == 0);
            }
        }},
    });
}
