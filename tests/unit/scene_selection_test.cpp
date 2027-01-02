// The pictures choose between cameras (providers/camera/scene_selection.hpp). A made-up floor and wall seen by a camera
// that turns and walks; the evidence is what a perfect measurement of the two pictures would say.
#include "test_support.hpp"
#include "providers/camera/scene_selection.hpp"

using namespace na::camera;
using namespace na::camera::scene;

namespace {
constexpr uint32_t kW = 1600, kH = 900;

struct View { double yaw = 0, x = 0, y = 0, z = 0, shift_x = 0, shift_y = 0; };

Matrix Camera(const View& v)
{
    const double c = std::cos(v.yaw), s = std::sin(v.yaw), pos[3]{v.x, v.y, v.z};
    const double rows[3][3]{{c, 0, -s}, {0, 1, 0}, {s, 0, c}};
    Matrix view{};
    for (int r = 0; r < 3; ++r) {
        double t = 0;
        for (int j = 0; j < 3; ++j) { view[r * 4 + j] = rows[r][j]; t -= rows[r][j] * pos[j]; }
        view[r * 4 + 3] = t;
    }
    view[15] = 1;
    // The game's own shift, in pixels, as an off-axis term.
    const Matrix proj{1.5 * kH / kW, 0, 2 * v.shift_x / kW, 0, 0, 1.5, -2 * v.shift_y / kH, 0, 0, 0, 0, 0.1, 0, 0, 1, 0};
    Matrix m{};
    for (int r = 0; r < 4; ++r)
        for (int col = 0; col < 4; ++col)
            for (int k = 0; k < 4; ++k) m[r * 4 + col] += proj[r * 4 + k] * view[k * 4 + col];
    return m;
}
// What the pictures of `now` and `before` show at the 40 places: distances vary from place to place.
Evidence Pictures2(uint64_t frame, const View& now, const View& before, double shake = 0)
{
    View a = now, b = before;
    a.shift_x = a.shift_y = b.shift_x = b.shift_y = 0; // the pictures were compared with the shift taken out
    Matrix inv{};
    Invert(Camera(a), inv);
    const Matrix m = ComposeReprojectionRow(TransposeMatrix(inv), TransposeMatrix(Camera(b)));
    Evidence e{1, frame, frame - 1, kW, kH, {}};
    for (unsigned i = 0; i < e.sites.size(); ++i) {
        const double x = .94 * (2. * (i % 8 + .5) / 8 - 1), y = .86 * (1 - 2. * (i / 8 + .5) / 5);
        const double z = 0.1 / (6. + 3. * (i / 8) + i % 8);
        const auto at = [&](unsigned j) { return x * m[j] + y * m[4 + j] + z * m[8 + j] + m[12 + j]; };
        e.sites[i] = {float((at(0) / at(3) - x) * .5 * kW + shake * ((i * 7) % 3 - 1.)),
                      float((y - at(1) / at(3)) * .5 * kH), float(z), 0, 0, 0};
    }
    return e;
}
struct Run {
    Pictures pictures;
    Selector selector;
    uint64_t frame = 0;
    Decision last;
    bool swapped = false; // the second candidate has become the camera in use
    // `right`, `wrong`: this frame's and the last one's pose of the two candidates. The wrong one is the camera in use.
    void Step(const View& right, const View& right_before, const View& wrong, bool evidence = true)
    {
        ++frame;
        const Choice choices[2]{{{1, 0, 512, 0}, Camera(wrong), 100, !swapped}, {{2, 0, 512, 0}, Camera(right), 100, swapped}};
        last = selector.Pick(pictures, 1, frame, kW, kH, choices, 2);
        if (last.index == 1) swapped = true;
        if (evidence) pictures.Publish(Pictures2(frame, right, right_before));
    }
};
}

int main()
{
    return test::run({
        {"in a moving view the camera the pictures agree with is taken", [] {
            Run r;
            View v, before;
            for (int i = 0; i < 12; ++i) { before = v; v.yaw += .004; v.x += .02; r.Step(v, before, View{}); }
            CHECK(r.last.index == 1 && !r.last.withhold);
        }},
        {"one picture without a camera does not start the choice anew", [] {
            Run r;
            View v, before;
            unsigned taken = 0;
            for (int i = 0; i < 40; ++i) {
                before = v; v.yaw += .004;
                r.Step(v, before, View{});
                if (i % 8 == 7) ++r.frame; // a picture nobody chose a camera for
                r.swapped = false;
                taken += r.last.index == 1;
            }
            CHECK(taken >= 14);
        }},
        {"a wrong camera refuted in a still view stays out until the pictures agree with it", [] {
            Run r;
            View still, wrong;
            for (int i = 0; i < 12; ++i) { wrong.yaw += .01; r.Step(still, still, wrong); }
            CHECK(r.last.index == 0 && r.last.withhold);
            for (int i = 0; i < 100; ++i) { wrong.yaw += .01; r.Step(still, still, wrong, false); } // the pictures say nothing
            CHECK(r.last.index == 0 && r.last.withhold);
            // Now it is the right one, in motion: believed r.
            View v, before;
            for (int i = 0; i < 12; ++i) {
                before = v; v.yaw += .004;
                ++r.frame;
                const Choice one{{1, 0, 512, 0}, Camera(v), 100, true};
                r.last = r.selector.Pick(r.pictures, 1, r.frame, kW, kH, &one, 1);
                r.pictures.Publish(Pictures2(r.frame, v, before));
            }
            CHECK(r.last.index == 0 && !r.last.withhold);
        }},
        {"the right camera of a still view is not refuted by the game's own shift", [] {
            Pictures pictures;
            Selector selector;
            Decision last;
            const View still;
            for (uint64_t f = 1; f < 40; ++f) {
                View v = still;
                v.shift_x = (f * 5 % 8) / 8. - .5;
                v.shift_y = (f * 3 % 8) / 8. - .5;
                const Choice one{{1, 0, 512, 0}, Camera(v), 100, true};
                last = selector.Pick(pictures, 1, f, kW, kH, &one, 1);
                CHECK(!last.withhold);
                pictures.Publish(Pictures2(f, still, still));
            }
            CHECK(last.sites >= 20);
        }},
        {"the shift is taken out of a moving view too", [] {
            View a, b;
            a.yaw = .004; a.shift_x = .4; a.shift_y = -.3;
            b.shift_x = -.35; b.shift_y = .2;
            const auto e = Pictures2(10, a, b);
            const auto g = Compare(Camera(a), Camera(b), e, {});
            CHECK(g.seen == 40 && g.matched == 40);
            View far_off = a;
            far_off.yaw = .02;
            CHECK(Compare(Camera(far_off), Camera(b), e, {}).matched < 10);
        }},
        {"without a level the pictures are asked in turns, and always while a camera stands refuted", [] {
            unsigned asked = 0;
            for (uint64_t f = 0; f < 640; ++f) asked += LookNow(f, false);
            CHECK(asked == 120);
            CHECK(LookNow(40, true));
        }},
    });
}
