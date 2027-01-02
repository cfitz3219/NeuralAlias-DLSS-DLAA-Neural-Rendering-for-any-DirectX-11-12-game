// Who the DX11 camera is read from when a block with its inverse turns up for a picture (native11/camera_pick.hpp PairVisitor).
#include "test_support.hpp"
#include "host_dx12/native11/camera_pick.hpp"

using na::native11::PairVisitor;

namespace {
// A game whose own camera has no inverse beside it, or stops being there. Counts how often the camera changed its place.
struct Game {
    PairVisitor rule;
    bool lone = true; // where the last camera was read
    int changes = 0;
    void Show(bool pair, bool own_place = true)
    {
        bool now = true;
        if (pair) {
            now = rule.AskOwnPlace(lone) && own_place;
            if (now) rule.Stayed(); else rule.Gone();
        } else rule.Gone();
        changes += now != lone;
        lone = now;
    }
};
using na::camera::Matrix;
std::vector<uint8_t> Bytes(std::initializer_list<Matrix> matrices)
{
    std::vector<uint8_t> out;
    for (const auto& m : matrices)
        for (double v : m) { const float f = static_cast<float>(v); const auto* b = reinterpret_cast<const uint8_t*>(&f); out.insert(out.end(), b, b + 4); }
    return out;
}
Matrix Inverse(const Matrix& m) { Matrix i{}; CHECK(na::camera::Invert(m, i)); return i; }
const Matrix kLens{0.8977,0,0,0, 0,-2.1445,0,0, 0,0,-5e-5,0.1, 0,0,1,0};
Matrix Camera(double x)
{
    const Matrix v{0.8,0,0.6,x, 0,1,0,3, -0.6,0,0.8,-20, 0,0,0,1};
    Matrix vp{};
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) for (int k = 0; k < 4; ++k) vp[r*4+c] += kLens[r*4+k] * v[k*4+c];
    return vp;
}
} // namespace

int main()
{
    return test::run({
        {"a game that shows only its lens keeps it, picture after picture", [] {
            const auto block = Bytes({kLens, Inverse(kLens)});
            auto pick = na::native11::FindCamera(block, 1, 3440, 1440);
            CHECK(pick.found && pick.lens && pick.offset == 0);
            for (int i = 0; i < 10; ++i) CHECK(na::native11::CheckLearned(block, pick, &pick) && pick.lens);
        }},
        {"the camera is taken before the lens in front of it, and from a lens learned earlier", [] {
            const auto lens_only = Bytes({kLens, Matrix{}, Inverse(kLens), Matrix{}});
            const auto both = Bytes({kLens, Camera(-12), Inverse(kLens), Inverse(Camera(-12))});
            auto pick = na::native11::FindCamera(both, 1, 3440, 1440);
            CHECK(pick.found && !pick.lens && pick.offset == 64 && pick.inverse_delta == 128);
            CHECK(!na::native11::FindCamera(both, 1, 3440, 1440, 64).found); // no second camera beside it
            auto learned = na::native11::FindCamera(lens_only, 1, 3440, 1440);
            CHECK(learned.found && learned.lens);
            CHECK(!na::native11::CheckLearned(both, learned, &learned)); // its block shows the camera now
        }},
        {"a learned camera that comes to rest on the axes is still the camera", [] {
            auto pick = na::native11::FindCamera(Bytes({Camera(-12), Inverse(Camera(-12))}), 1, 3440, 1440);
            CHECK(pick.found && !pick.lens);
            CHECK(na::native11::CheckLearned(Bytes({kLens, Inverse(kLens)}), pick, &pick) && !pick.lens);
        }},
        {"a block with the inverse that is there for one picture does not move the camera", [] {
            Game g;
            for (int i = 0; i < 1000; ++i) g.Show(i % 7 == 0);
            CHECK(g.changes == 0);
        }},
        {"one that stays takes over once, and keeps the camera", [] {
            Game g;
            for (int i = 0; i < 1000; ++i) g.Show(true);
            CHECK(g.changes == 1 && !g.lone);
        }},
        {"where the camera's own place no longer continues it, the pair is taken at once", [] {
            Game g;
            g.Show(false);
            g.Show(true, false);
            CHECK(g.changes == 1 && !g.lone);
        }},
    });
}
