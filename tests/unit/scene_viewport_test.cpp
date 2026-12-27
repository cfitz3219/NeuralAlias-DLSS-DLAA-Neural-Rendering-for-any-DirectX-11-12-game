// Which jitter sample a frame was drawn with. A guard refused every frame whose scene draws did not all carry the same one, so
// a game with one odd pass got DLSS on every second frame and flickered. Since 5e839eaf the frame is kept: the sample
// most draws used wins, and the frame is marked as mixed so its motion is measured instead of trusted.
#include "test_support.hpp"
#include "core/scene_viewport.hpp"
using na::viewport::Rect;
using na::viewport::Sample;
using na::viewport::SceneArea;
using na::viewport::SceneVotes;
using na::viewport::Unstable;

int main() { return test::run({
    {"one odd pass among the scene's draws does not take the frame's sample away (5e839eaf)", [] {
        for (bool odd_first : {true, false}) {
            SceneVotes<false> votes;
            if (odd_first) votes.Include({0, 0.f, false, false, 1}); // drawn on the game's own grid
            for (int i = 0; i < 40; ++i) votes.Include({77, .5f, false, false, 1});
            if (!odd_first) votes.Include({0, 0.f, false, false, 1});
            CHECK(votes.Result().packed == 77 && votes.Result().border == .5f);
            CHECK(votes.Result().mixed_translation && votes.Result().mixed_border);
        }
    }},
    {"a scene drawn with one sample is not called mixed", [] {
        SceneVotes<false> votes;
        for (int i = 0; i < 40; ++i) votes.Include({77, .5f, false, false, 1});
        CHECK(votes.Result().packed == 77 && !votes.Result().mixed_translation && !votes.Result().mixed_border);
        votes.Clear();
        CHECK(!votes.Result().draws && !votes.Result().packed);
    }},
    {"on DX12 the same sample recorded in another frame is the same sample", [] {
        SceneVotes<true> votes;
        votes.Include({(uint64_t(9) << 32) | 77, .5f, false, false, 10});
        votes.Include({(uint64_t(10) << 32) | 77, .5f, false, false, 10});
        CHECK(!votes.Result().mixed_translation && votes.Result().draws == 20);
    }},
    {"a small view drawn last does not speak for the scene", [] {
        const Rect scene{0, 0, 1920, 1080}, inset{1152, 86, 691, 324};
        SceneArea area;
        CHECK(area.Result() == Rect{});
        area.Include(scene, 300);
        area.Include(inset, 100);
        CHECK(area.Result() == scene);
        area.Clear();
        area.Include(inset, 900); // drawn first and more often, and still a smaller part of the picture
        area.Include(scene, 300);
        CHECK(area.Result() == scene);
    }},
    {"dynamic resolution: what most of the scene is drawn with, not one full-size pass", [] {
        const Rect whole{0, 0, 1920, 1080}, part{0, 0, 1440, 810};
        SceneArea area;
        area.Include(whole, 1);
        area.Include(part, 60);
        area.Include(whole, 2);
        CHECK(area.Result() == part);
    }},
    {"views side by side are one picture, a stray view beside them is not", [] {
        const Rect left{0, 0, 960, 1080}, right{960, 0, 960, 1080};
        SceneArea area;
        area.Include(left, 200);
        CHECK(area.Result() == left);
        area.Include(right, 80);
        CHECK((area.Result() == Rect{0, 0, 1920, 1080}));
        area.Clear();
        area.Include(left, 200);
        area.Include({960, 0, 64, 64}, 3);
        CHECK(area.Result() == left);
    }},
    {"a viewport moved by a part of a pixel keeps its fraction, an empty one says nothing, and many views do not overflow", [] {
        SceneArea area;
        area.Include({.25f, -.125f, 1920, 1080}, 50);
        area.Include({0, 0, 0, 0}, 5);
        CHECK((area.Result() == Rect{.25f, -.125f, 1920, 1080}));
        for (int i = 0; i < 40; ++i) area.Include({float(i * 8), 0, 8, 8}, 1);
        CHECK((area.Result() == Rect{.25f, -.125f, 1920, 1080}));
    }},
    {"a border is compared only with a frame that was delivered", [] {
        CHECK(Unstable(true, .5f, 0, .5f));
        CHECK(!Unstable(false, .5f, 0, 1.5f)); // nothing delivered yet: nothing to differ from
        CHECK(Unstable(false, .5f, 3, 1.5f) && !Unstable(false, .5f, 3, .5f));
    }},
}); }
