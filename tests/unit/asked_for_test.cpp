#include "core/asked_for.hpp"
#include "test_support.hpp"

using namespace na::asked;

int main() { return test::run({
    {"a click on the power switch in the first seconds is not overwritten by the saved settings", [] {
        PowerSwitch s;
        CHECK(s.SavedSettingsMaySetIt());
        s.ByPlayer();
        CHECK(!s.SavedSettingsMaySetIt());
    }},
    {"a part that stopped after a failure can be chosen again", [] {
        CHECK(CanChoose(true, false, true, true));
        CHECK(CanChoose(true, true, false, true)); // what is on can be switched off
        CHECK(!CanChoose(true, false, false, false) && !CanChoose(false, true, true, false));
    }},
    {"from Performance back to DLAA no picture is made at Quality", [] {
        ShownLevel s;
        CHECK(s.Of(0, false) == 0);
        CHECK(s.Of(2, true) == 2);
        CHECK(s.Of(0, true) == 2); // DLAA is asked for, the last smaller pictures are still shown
        CHECK(s.Of(0, false) == 0);
        CHECK(s.Of(1, true) == 1 && s.Of(0, true) == 1);
    }},
    {"the costs of DLAA and of the smaller window's levels are kept apart", [] {
        CHECK(CostOf(0, 0) == 1 && CostOf(1, 0) == 2 && CostOf(2, 0) == 3);
        CHECK(CostOf(0, 2) == 3); // the Fold's level
    }},
    {"the Referee's repair trials run in ordinary play and stop for a smear test", [] {
        CHECK(RepairsMayRun(true, -1) && !RepairsMayRun(false, -1));
        for (int test = 0; test < 6; ++test) CHECK(!RepairsMayRun(true, test));
    }},
    {"several cameras are compared at DLAA too", [] {
        for (uint32_t level = 0; level < 4; ++level) CHECK(ComparesCameras(true, level) && !ComparesCameras(false, level));
    }},
    {"fog drawn without the scene's depth is put before the Referee", [] {
        SmallDraw fog{true, false, false, true, true, false, 3};
        CHECK(AsksUnbound(fog));
        fog.one_target = false;
        CHECK(!AsksUnbound(fog));
        fog.into_scene_picture = true;
        CHECK(AsksUnbound(fog));
        SmallDraw mesh = fog;
        mesh.scene_depth_bound = true;
        CHECK(!AsksUnbound(mesh));
        mesh = fog; mesh.state_known = true;
        CHECK(!AsksUnbound(mesh));
        mesh = fog; mesh.scene_shifted = false;
        CHECK(!AsksUnbound(mesh));
        CHECK(TwoTriangles(3, 6) && TwoTriangles(6, 6) && !TwoTriangles(7, 6) && !TwoTriangles(0, 6)); // 0: not known
    }},
    {"the search for the game's TAA works with the size the game draws at", [] {
        const Size above = SearchSize({3840, 1608}, {2560, 1072}), unknown = SearchSize({}, {2560, 1072});
        CHECK(above.w == 3840 && above.h == 1608 && unknown.w == 2560 && unknown.h == 1072);
    }},
    {"a sample chosen for another way beside the game's TAA is left out once", [] {
        constexpr uint32_t none = 0, stand_in = 1, cover = 2;
        CHECK(SampleIsLeftOut(none, cover, none, true));
        CHECK(SampleIsLeftOut(cover, cover | 0x100, none, true)); // another part of it is ours now
        CHECK(!SampleIsLeftOut(cover, cover, none, true) && !SampleIsLeftOut(cover, none, none, true) && !SampleIsLeftOut(none, stand_in, none, false));
        CHECK(!SampleIsLeftOut(cover, cover | 0x400, none, true)); // the rest of the word is not about the sample
    }},
}); }
