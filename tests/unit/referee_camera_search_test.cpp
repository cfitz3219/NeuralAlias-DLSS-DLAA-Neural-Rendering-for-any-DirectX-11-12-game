// When an optional camera search rests, and how long it looks again (core/referee_camera_search.hpp). Synthetic data only.
#include "test_support.hpp"
#include "core/referee_camera_search.hpp"
#include "providers/camera/camera_admission.hpp"

using na::referee::CameraSearchRest;
using Step = CameraSearchRest::Step;

namespace {
// Pictures drawn, handed over and delivered on measured motion.
CameraSearchRest::Picture Shown(bool found, bool proving = false) { return {true, true, true, found, proving}; }
// A camera without an inverse: found once it has been looked at on enough pictures in a row.
struct Game {
    CameraSearchRest rest;
    uint32_t in_a_row = 0, looked = 0;
    Step Show(bool there)
    {
        bool found = false, proving = false;
        if (rest.Resting() || !there) in_a_row = 0;
        else {
            found = ++in_a_row >= na::camera::StartWithoutInverse::kFrames;
            proving = !found;
        }
        looked += rest.Resting() ? 0 : 1;
        return rest.Note(Shown(found, proving));
    }
};
} // namespace

int main()
{
    return test::run({
        {"a stopped search may start again when the player changes the camera setting, and only then", [] {
            auto& state = na::referee::g_camera_search;
            CHECK(na::referee::EffectiveCamera(1) == 1);
            state.stopped = true;
            for (int i = 0; i < 10; ++i) CHECK(na::referee::EffectiveCamera(1) == 0);
            CHECK(na::referee::EffectiveCamera(0) == 0);
            CHECK(na::referee::EffectiveCamera(1) == 1);
            CHECK(!state.stopped);
        }},
        {"a camera without an inverse comes back after the search has rested", [] {
            Game game;
            for (int i = 0; i < 30; ++i) CHECK(game.Show(true) == Step::Nothing);
            CHECK(game.rest.Misses() == 0);
            for (uint32_t i = 1; i < CameraSearchRest::kMisses; ++i) CHECK(game.Show(false) == Step::Nothing);
            CHECK(game.Show(false) == Step::Rest);
            uint32_t pictures = 0;
            Step step = Step::Nothing;
            while (step != Step::Back && pictures < 1000) { step = game.Show(true); ++pictures; }
            CHECK(step == Step::Back);
            CHECK(pictures == CameraSearchRest::kRest + na::camera::StartWithoutInverse::kFrames);
            CHECK(game.rest.Looks() == 1);
            for (int i = 0; i < 300; ++i) CHECK(game.Show(true) == Step::Nothing);
        }},
        {"a look that shows no camera is one picture", [] {
            Game game;
            for (int i = 0; i < 2000; ++i) game.Show(false);
            CHECK(game.looked <= CameraSearchRest::kMisses + 2000 / CameraSearchRest::kRest + 1);
        }},
        {"something that never becomes a camera does not keep the search awake", [] {
            CameraSearchRest rest;
            uint32_t looked = 0;
            for (int i = 0; i < 12600; ++i) {
                looked += rest.Resting() ? 0 : 1;
                rest.Note(Shown(false, true));
            }
            const uint32_t looks = 12600 / CameraSearchRest::kRest + 1;
            CHECK(looked <= CameraSearchRest::kMisses + CameraSearchRest::kProving + looks * (1 + CameraSearchRest::kProving));
        }},
        {"menus without a scene do not use up the rest, and a scene that waits for its camera ends it", [] {
            CameraSearchRest rest;
            while (rest.Note(Shown(false)) != Step::Rest) {}
            for (int i = 0; i < 1000; ++i) CHECK(rest.Note({}) == Step::Nothing);
            CHECK(rest.Resting());
            CHECK(rest.Note({true, true, false, false, false}) == Step::Look);
            CHECK(!rest.Resting());
        }},
        {"a camera found by its inverse is back after one picture", [] {
            CameraSearchRest rest;
            while (rest.Note(Shown(false)) != Step::Rest) {}
            uint32_t pictures = 1;
            while (rest.Note(Shown(false)) != Step::Look) ++pictures;
            CHECK(pictures == CameraSearchRest::kRest);
            CHECK(rest.Note(Shown(true)) == Step::Back);
            CHECK(rest.Misses() == 0);
        }},
    });
}
