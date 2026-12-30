// Who the DX11 camera is read from when a block with its inverse turns up for a picture (native11/camera_pick.hpp PairVisitor).
#include "test_support.hpp"
#include "host_dx12/native11/camera_pick.hpp"

using na::native11::CameraPick;
using na::native11::PairVisitor;
using na::native11::RotationWatch;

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
// The provider's choice of what it keeps: every upload after a picture without the camera, the short list after one with it,
// and every upload for good once the watch says so. `short_list`: what the n-th picture in a row on the short list gives.
int PicturesWithoutCamera(int pictures, bool (*short_list)(int n), bool* kept_all = nullptr)
{
    RotationWatch watch;
    bool all = true, for_good = false;
    int lost = 0, n = 0;
    for (int i = 0; i < pictures; ++i) {
        const bool found = all || short_list(n);
        n = all ? 0 : n + 1;
        lost += !found;
        if (!for_good) for_good = watch.Note(all, found, !found);
        all = for_good || !found;
    }
    if (kept_all) *kept_all = for_good;
    return lost;
}
std::vector<uint8_t> BlockWith(const na::camera::Matrix& vp, size_t at, size_t size)
{
    std::vector<uint8_t> bytes(size, 0);
    na::camera::Matrix inverse{};
    CHECK(na::camera::Invert(vp, inverse));
    na::native11::StoreMatrix(bytes.data(), size, at, na::camera::Layout::RowMajor, vp);
    na::native11::StoreMatrix(bytes.data(), size, at + 64, na::camera::Layout::RowMajor, inverse);
    return bytes;
}
// Looks along -z from (x, 2, 5), reversed depth, no far plane.
na::camera::Matrix ViewFrom(double x) { return {1, 0, 0, -x, 0, 2, 0, -4, 0, 0, 0, .125, 0, 0, -1, 5}; }
} // namespace

int main()
{
    return test::run({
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
        {"buffers that change every picture: every upload is kept after two misses", [] {
            bool all = false;
            CHECK(PicturesWithoutCamera(1000, [](int) { return false; }, &all) == 2 && all);
        }},
        {"a copy of the camera that the short list holds now and then does not hide the misses", [] {
            bool all = false;
            CHECK(PicturesWithoutCamera(1000, [](int n) { return n < 1; }, &all) == 4 && all);
            CHECK(PicturesWithoutCamera(1000, [](int n) { return n < 5; }, &all) == 4 && all);
        }},
        {"a buffer that is made anew now and then keeps the short list", [] {
            bool all = true;
            PicturesWithoutCamera(10000, [](int n) { return n < 100; }, &all);
            CHECK(!all);
        }},
        {"the same camera at another offset and in a range of another size is told by its matrix", [] {
            const auto here = ViewFrom(3), other = ViewFrom(3.01);
            CameraPick last = na::native11::FindCamera(BlockWith(here, 0, 256), 1), now;
            CHECK(last.found && last.offset == 0);
            const auto found = na::native11::FindCamera(BlockWith(here, 160, 1280), 1);
            CHECK(found.found && found.offset == 160);
            CHECK(na::native11::SameCameraAt(BlockWith(here, 0, 256), last, found.vp, &now) && now.offset == 0 && now.vp == found.vp);
            CHECK(!na::native11::SameCameraAt(BlockWith(other, 0, 256), last, found.vp, &now)); // another view, or an older picture's
            last.derived_inverse = true;
            CHECK(!na::native11::SameCameraAt(BlockWith(here, 0, 256), last, found.vp, &now));
        }},
    });
}
