// When an optional camera search rests, and how long it looks again (core/referee_camera_search.hpp). Synthetic data only.
#include "test_support.hpp"
#include "core/referee_camera_search.hpp"
#include "providers/camera/camera_admission.hpp"

using na::referee::CameraBufferRing;
using na::referee::CameraSearchRest;
using na::referee::CameraSearchTrial;
using na::referee::g_camera_search;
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
// A game that writes its camera into `buffer` on a picture, seen through the rule: on a narrow picture only the buffers
// the ring knows are kept.
struct Turns {
    CameraBufferRing ring;
    bool narrow = false;
    uint32_t missed = 0, wide = 0;
    void Show(uint64_t buffer, uint64_t place = 1)
    {
        bool kept = !narrow;
        ring.Each([&](uint64_t b) { kept = kept || b == buffer; });
        wide += narrow ? 0 : 1;
        missed += kept ? 0 : 1;
        narrow = ring.Note({kept, narrow && !kept, place, &buffer, 1});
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
            CHECK(pictures == CameraSearchRest::kFirstRest + na::camera::StartWithoutInverse::kFrames);
            CHECK(game.rest.Looks() == 1);
            for (int i = 0; i < 300; ++i) CHECK(game.Show(true) == Step::Nothing);
        }},
        {"the rests grow while the camera stays away, and start short again once it was back", [] {
            Game game;
            uint32_t rests[8] = {}, n = 0;
            for (int i = 0; i < 700 && n < 8; ++i) if (game.Show(false) == Step::Rest) rests[n++] = game.rest.Left();
            CHECK(rests[0] == 8 && rests[1] == 16 && rests[2] == 32 && rests[3] == 64 && rests[4] == 120 && rests[5] == 120);
            for (int i = 0; i < 300; ++i) game.Show(true);
            while (game.Show(false) != Step::Rest) {}
            CHECK(game.rest.Left() == 8);
        }},
        {"a look that shows no camera is one picture", [] {
            Game game;
            for (int i = 0; i < 2000; ++i) game.Show(false);
            CHECK(game.looked <= CameraSearchRest::kMisses + 2000 / CameraSearchRest::kRest + 5);
        }},
        {"something that never becomes a camera does not keep the search awake", [] {
            CameraSearchRest rest;
            uint32_t looked = 0;
            for (int i = 0; i < 12600; ++i) {
                looked += rest.Resting() ? 0 : 1;
                rest.Note(Shown(false, true));
            }
            const uint32_t looks = 12600 / CameraSearchRest::kRest + 5;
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
            CHECK(pictures == CameraSearchRest::kFirstRest);
            CHECK(rest.Note(Shown(true)) == Step::Back);
            CHECK(rest.Misses() == 0);
        }},
        {"a camera written into a few buffers in turns needs only theirs after a proof", [] {
            Turns game;
            for (int i = 0; i < 1000; ++i) game.Show(uint64_t(100 + i % 3));
            CHECK(game.missed == 0);
            CHECK(game.wide <= CameraBufferRing::kProof + 3);
        }},
        {"the camera is never put away for its cost once its buffers are known", [] {
            Turns game;
            CameraSearchTrial trial;
            g_camera_search.stopped = false;
            uint64_t ticks = 0;
            for (uint64_t i = 1; i <= 1500; ++i) {
                const bool searching = !game.narrow;
                ticks += searching ? 3 : 1;
                game.Show(100 + i % 3);
                CHECK(trial.Note(1, searching, {ticks, i, 1.0}) != CameraSearchTrial::Verdict::Stopped);
            }
            CHECK(!g_camera_search.stopped);
        }},
        {"new buffers all the time: everything stays kept and the camera is never missed", [] {
            Turns game;
            for (int i = 0; i < 1000; ++i) game.Show(uint64_t(100 + i));
            CHECK(game.missed == 0 && game.wide == 1000);
            Turns many;
            for (int i = 0; i < 1000; ++i) many.Show(uint64_t(100 + i % int(CameraBufferRing::kKeep + 1)));
            CHECK(many.missed == 0 && many.wide == 1000);
        }},
        {"a buffer not met before costs one picture, and misses that go on get rarer", [] {
            Turns game;
            for (int i = 0; i < 100; ++i) game.Show(uint64_t(100 + i % 3));
            CHECK(game.narrow);
            for (int i = 0; i < 100; ++i) game.Show(uint64_t(200 + i % 3)); // the game made its buffers anew
            CHECK(game.missed == 1 && game.narrow);
            Turns restless; // a set of buffers lives for 60 pictures
            for (int i = 0; i < 60000; ++i) restless.Show(uint64_t(1000 + i / 60 * 3 + i % 3));
            CHECK(restless.missed <= 3);
        }},
        {"another place, or a camera that had to be looked for, starts the proof again", [] {
            Turns game;
            for (int i = 0; i < 100; ++i) game.Show(uint64_t(100 + i % 3));
            game.Show(100, 7);
            CHECK(!game.narrow);
            for (int i = 0; i < 100; ++i) game.Show(uint64_t(100 + i % 3), 7);
            CHECK(game.narrow);
            game.ring.Note({});
            CHECK(!game.ring.Settled());
        }},
        {"a camera gone for a few seconds does not end the search, one that never settles does", [] {
            using V = CameraSearchTrial::Verdict;
            const auto stopped_at = [](auto searching) {
                g_camera_search.stopped = false;
                CameraSearchTrial trial;
                for (uint64_t i = 1; i <= 3000; ++i)
                    if (trial.Note(1, searching(i), {i * 3, i, 1.0}) == V::Stopped) return i;
                return uint64_t(0);
            };
            for (uint64_t from = 1; from < 900; from += 7) CHECK(stopped_at([&](uint64_t i) { return i >= from && i < from + 340; }) == 0);
            const uint64_t at = stopped_at([](uint64_t) { return true; });
            CHECK(at > 2 * CameraSearchTrial::kWindow && at <= CameraSearchTrial::kDear * CameraSearchTrial::kWindow + CameraSearchTrial::kAsideMost);
            g_camera_search.stopped = false;
        }},
    });
}
