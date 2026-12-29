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
    });
}
