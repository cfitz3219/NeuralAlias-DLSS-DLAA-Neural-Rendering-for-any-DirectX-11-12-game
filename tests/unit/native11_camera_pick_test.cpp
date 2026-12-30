// Who the DX11 camera is read from when a block with its inverse turns up for a picture (native11/camera_pick.hpp PairVisitor).
#include "test_support.hpp"
#include "host_dx12/native11/camera_pick.hpp"

using na::native11::CameraSource;
using na::native11::GoesOn;
using na::native11::HomePlace;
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
        {"a camera goes on in another buffer, and a lone one in a copy of another size", [] {
            using K = CameraSource::Kind;
            const CameraSource small{K::Lone, 0, 16, 0}, large{K::Lone, 2, 80, 0}, pair{K::Paired, 0, 16, 0};
            CHECK(GoesOn(small, small, true) && GoesOn(small, large, true) && GoesOn(large, small, true));
            CHECK(GoesOn(pair, pair, true));
            CHECK(!GoesOn(small, small, false) && !GoesOn(pair, pair, false)); // another scene
            CHECK(!GoesOn(pair, {K::Paired, 0, 16, 128}, true) && !GoesOn(pair, {K::Paired, 2, 16, 0}, true) &&
                  !GoesOn(pair, {K::Paired, 0, 80, 0}, true)); // another place may be another view
            CHECK(GoesOn(pair, small, true) && GoesOn(small, pair, true)); // the same place, with and without its inverse
            CHECK(!GoesOn(large, pair, true)); // a pair somewhere else may be another view
            CHECK(!GoesOn(small, pair, false) && !GoesOn({}, small, true) && !GoesOn({}, {}, true));
            CHECK(!GoesOn({K::Other, 0, 16, 0}, {K::Other, 0, 16, 0}, true)); // the packed layouts have a rule of their own
        }},
        {"an old block with an earlier picture's camera is taken only where no home is bound", [] {
            HomePlace h;
            const HomePlace::Place home{0, 16, 0}, other{2, 80, 160};
            const auto rank = [&](const HomePlace::Place& p) {
                std::vector<uint8_t> bytes(p.count * 16);
                const float vp[16] = {1, 0, 0, 0, 0, 1.8f, 0, 0, 0, 0, 1.001f, -.1f, 0, 0, 1, 0};
                std::memcpy(bytes.data() + p.offset, vp, sizeof vp);
                return h.Rank(p.slot, p.count, bytes.data(), bytes.size());
            };
            CHECK(rank(home) == HomePlace::kNone); // nothing is known yet: the most read block, as before
            for (uint32_t i = 0; i < 100; ++i) { h.Read(home); h.Judged(true); }
            CHECK(rank(home) == 0 && rank({0, 16, 160}) == HomePlace::kNone && rank(other) == HomePlace::kNone);
            CHECK(h.Shape(0, 16) && !h.Shape(2, 80));
            const std::vector<uint8_t> object(256); // a block of the home's shape without a camera in it
            CHECK(h.Rank(0, 16, object.data(), object.size()) == HomePlace::kNone);
            for (uint32_t i = 0; i < 1000; ++i) { // old blocks at one place, each told to be another picture's: never a home
                h.Read({0, 16, 160}); h.Judged(false);
                h.Read(home); h.Judged(true);
            }
            CHECK(rank(home) == 0 && rank({0, 16, 160}) == HomePlace::kNone);
            for (uint32_t i = 0; i < 40; ++i) { h.Read(other); h.Judged(true); }
            CHECK(rank(home) == 0 && rank(other) == 1); // drawn with two copies: both
            h.Read(home); h.Judged(false);
            CHECK(rank(home) == 0); // once says nothing against it
            h.Read(home); h.Judged(false);
            CHECK(rank(home) == HomePlace::kNone && rank(other) == 0); // twice: it holds an earlier picture's now
        }},
    });
}
