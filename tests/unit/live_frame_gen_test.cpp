// Live Frame Generation on Route B: menu choice, presenting thread, pacing, HUD sheet learning
// by shape and the HUD paste rule (core/live_frame_gen.hpp).
#include "test_support.hpp"
#include "core/live_frame_gen.hpp"
#include <cmath>
#include <cstring>
#include <vector>
using namespace na::fglive;

namespace {
struct Out { uint64_t id; uint32_t w, h, fmt = 87; };
struct Op {
    bool compute = false, transfer = false, blend = false, depth = false;
    std::vector<Out> out, in;
    uint64_t list = 1, recording = 1, pso = 1;
};
Op draw(uint64_t rt, uint32_t w, uint32_t h, bool blend, bool depth) { Op o; o.blend = blend; o.depth = depth; o.out.push_back({rt, w, h}); return o; }
Op copy(uint64_t dst, uint32_t w, uint32_t h) { Op o; o.transfer = true; o.out.push_back({dst, w, h}); return o; }
Op dispatch(uint64_t dst, uint32_t w, uint32_t h) { Op o; o.compute = true; o.out.push_back({dst, w, h}); return o; }
constexpr uint64_t kShown = 900, kSheet = 77, kScene = 5;
constexpr uint32_t W = 3440, H = 1440;
// A typical traced frame: scene, post, a long HUD run, the final draw.
std::vector<Op> typical(uint32_t hud_draws)
{
    std::vector<Op> ops;
    ops.push_back(draw(kScene, W, H, false, true));
    ops.push_back(dispatch(kScene, W, H));
    for (uint32_t i = 0; i < hud_draws; ++i) ops.push_back(draw(kSheet, W, H, true, false));
    ops.push_back(draw(kShown, W, H, false, false)); // tone map + HUD composite into the shown picture
    return ops;
}
}

namespace {
// The interface drawn straight onto the shown picture: scene, composite into the shown picture,
// interface draws (blended, depth-less) on it, with unrelated work in between.
std::vector<Op> on_screen(uint32_t hud_draws)
{
    std::vector<Op> ops;
    ops.push_back(draw(kScene, W, H, false, true));
    ops.push_back(draw(kShown, W, H, false, false)); // tone map into the shown picture
    for (uint32_t i = 0; i < hud_draws; ++i) {
        ops.push_back(draw(kShown, W, H, true, false));
        if (i == 2) ops.push_back(draw(4242, 256, 256, false, false)); // a text atlas between interface draws
    }
    return ops;
}
}

int main() { return test::run({
    {"a damage hold revokes already queued generated pictures", [] {
        constexpr uint64_t ordinary = 1, resumed = 2, revoked = 3, decision = 28;
        CHECK(MayPresentGenerated(ordinary, ordinary, false, 0, 0));
        CHECK(!MayPresentGenerated(ordinary, resumed, true, 0, 0));
        CHECK(MayPresentGenerated(resumed, resumed, true, decision, decision));
        CHECK(!MayPresentGenerated(resumed, resumed, true, decision, 0));
        // The first generated picture finished its trial. A new hold still
        // revokes the second picture of that job even with the decision cleared.
        CHECK(MayPresentGenerated(resumed, resumed, false, 0, 0));
        CHECK(!MayPresentGenerated(resumed, revoked, true, 0, 0));
        CHECK(!MayPresentGenerated(resumed, revoked, false, 0, 0));
        CHECK(NextOwner(false, Owner::PresenterThread, 1) == Owner::PresenterThread);
    }},
    {"interface on the shown picture: the copy point is the draw after the composite", [] {
        const auto ops = on_screen(20);
        const Snapshot s = LearnSnapshot(ops, kShown);
        CHECK(s.verdict == SnapshotVerdict::Found);
        CHECK(s.run == 20 && s.first_hud_op == 2 && s.draws_before == 1);
        Sheet sheet;
        Snapshot snap;
        CHECK(ChooseHudVariant(ops, kShown, W, H, &sheet, &snap) == HudVariant::Snapshot);
        CHECK(sheet.verdict != SheetVerdict::Found);
        // A separate sheet wins when the frame has one.
        CHECK(ChooseHudVariant(typical(85), kShown, W, H, &sheet, &snap) == HudVariant::SheetRedraw);
        CHECK(LearnSnapshot(typical(85), kShown).verdict == SnapshotVerdict::NoRun); // its last write is the opaque composite
    }},
    {"interface on the shown picture: refusals", [] {
        CHECK(LearnSnapshot(on_screen(3), kShown).verdict == SnapshotVerdict::ShortRun);
        CHECK(LearnSnapshot(on_screen(20), 31337).verdict == SnapshotVerdict::NoShownWrite);
        {   // only interface-like draws: no HUD-free point
            std::vector<Op> ops;
            for (int i = 0; i < 10; ++i) ops.push_back(draw(kShown, W, H, true, false));
            CHECK(LearnSnapshot(ops, kShown).verdict == SnapshotVerdict::NoScene);
            CHECK(ChooseHudVariant(ops, kShown, W, H, nullptr, nullptr) == HudVariant::None);
        }
        {   // finished by a copy
            auto ops = on_screen(20);
            ops.push_back(copy(kShown, W, H));
            CHECK(LearnSnapshot(ops, kShown).verdict == SnapshotVerdict::ShownNotDrawn);
        }
        {   // composite and interface from different recordings: the k-th draw is not provable
            auto ops = on_screen(20);
            for (size_t i = 2; i < ops.size(); ++i) ops[i].recording = 2;
            CHECK(LearnSnapshot(ops, kShown).verdict == SnapshotVerdict::SplitRecording);
        }
        {   // a depth-tested draw last: not interface-like
            auto ops = on_screen(20);
            ops.push_back(draw(kShown, W, H, true, true));
            CHECK(LearnSnapshot(ops, kShown).verdict == SnapshotVerdict::NoRun);
        }
        CHECK(std::strstr(HudVariantName(HudVariant::Snapshot), "hudfree/snapshot-before-interface") != nullptr);
    }},
    {"the menu choice is stored as the shown multiplier and clamped to this build", [] {
        CHECK(GeneratedFromStored(0) == 0 && GeneratedFromStored(1) == 0);
        CHECK(GeneratedFromStored(2) == 1);
        CHECK(GeneratedFromStored(3) == 2);       // x3 is offered and read back
        CHECK(GeneratedFromStored(3, 1) == 1);    // a build limited to x2 shows x2
        CHECK(GeneratedFromStored(4) == 2);       // x4 saved by a later build: this build offers x3 at most
        CHECK(StoredFromGenerated(0) == 0 && StoredFromGenerated(1) == 2 && StoredFromGenerated(2) == 3);
        for (uint32_t g = 0; g <= kMaxGeneratedThisBuild; ++g) CHECK(GeneratedFromStored(StoredFromGenerated(g)) == g);
        CHECK(!std::strcmp(ChoiceLabel(0), "Off") && !std::strcmp(ChoiceLabel(1), "x2") && !std::strcmp(ChoiceLabel(2), "x3"));
        CHECK(kChoices == 3);
    }},
    {"x3 is offered unless the card's own maximum rules it out", [] {
        CHECK(ChoiceOffered(0, 0) && ChoiceOffered(1, 0) && ChoiceOffered(2, 0)); // maximum not known yet: accepted, applied when known
        CHECK(ChoiceOffered(1, 1) && !ChoiceOffered(2, 1));                       // a card that generates one picture: x2 only
        CHECK(ChoiceOffered(2, 2) && ChoiceOffered(2, 3));
        CHECK(ChoiceOffered(0, 1) && !ChoiceOffered(3, 5));                       // Off always; x4 is not in this build
    }},
    {"x3 shows three pictures a third of the frame apart, and its textures follow the chosen count", [] {
        const Plan p = PlanPictures(30.0, 2);
        CHECK(p.pictures == 3);
        CHECK(std::fabs(p.offset_ms[0]) < 1e-9 && std::fabs(p.offset_ms[1] - 10.0) < 1e-9 && std::fabs(p.offset_ms[2] - 20.0) < 1e-9);
        CHECK(!TexturesNeedRemake(1, 0) && !TexturesNeedRemake(2, 0)); // nothing held yet: the ordinary first preparation
        CHECK(!TexturesNeedRemake(1, 1) && !TexturesNeedRemake(2, 2));
        CHECK(TexturesNeedRemake(2, 1));  // growing an x2 allocation still needs a safe rebuild
        CHECK(!TexturesNeedRemake(1, 2)); // x2 can use the first output of an x3 allocation
    }},
    {"presentation goes back to the game's thread only once the presenter thread is idle", [] {
        CHECK(NextOwner(false, Owner::GameThread, 0) == Owner::GameThread);
        CHECK(NextOwner(true, Owner::GameThread, 0) == Owner::PresenterThread);
        CHECK(NextOwner(true, Owner::PresenterThread, 3) == Owner::PresenterThread);
        CHECK(NextOwner(false, Owner::PresenterThread, 2) == Owner::PresenterThread); // still showing queued frames
        CHECK(NextOwner(false, Owner::PresenterThread, 0) == Owner::GameThread);      // drained: Off is today's path again
    }},
    {"pacing: x2 shows the generated picture at the anchor and the real one half a frame later", [] {
        const Plan off = PlanPictures(16.0, 0);
        CHECK(off.pictures == 1 && off.offset_ms[0] == 0.0);
        const Plan x2 = PlanPictures(16.0, 1);
        CHECK(x2.pictures == 2 && x2.offset_ms[0] == 0.0 && std::fabs(x2.offset_ms[1] - 8.0) < 1e-9);
        const Plan x3 = PlanPictures(15.0, 2);
        CHECK(x3.pictures == 3 && std::fabs(x3.offset_ms[1] - 5.0) < 1e-9 && std::fabs(x3.offset_ms[2] - 10.0) < 1e-9);
        // Even spacing over consecutive frames at a steady rate: 0, 8, 16, 24 ...
        double last = -8.0;
        for (int frame = 0; frame < 4; ++frame)
            for (uint32_t i = 0; i < x2.pictures; ++i) {
                const double t = frame * 16.0 + x2.offset_ms[i];
                CHECK(std::fabs(t - last - 8.0) < 1e-9);
                last = t;
            }
        CHECK(PlanPictures(-1.0, 1).offset_ms[1] == 0.0); // unknown interval: no invented delay
        CHECK(!GeneratedTooLate(3.0, 8.0) && GeneratedTooLate(9.0, 8.0));
        CHECK(!GeneratedTooLate(3.5, 2.0) && GeneratedTooLate(4.5, 2.0)); // 4 ms floor
    }},
    {"HUD sheet: found by shape in a typical frame", [] {
        const auto ops = typical(85);
        const Sheet s = LearnSheet(ops, kShown, W, H);
        CHECK(s.verdict == SheetVerdict::Found);
        CHECK(s.sheet == kSheet && s.run == 85 && s.other == 0 && s.final_op == ops.size() - 1);
    }},
    {"HUD sheet: refusals say why", [] {
        CHECK(LearnSheet(typical(85), 12345, W, H).verdict == SheetVerdict::NoShownWrite);
        CHECK(LearnSheet(typical(3), kShown, W, H).verdict == SheetVerdict::ShortRun);
        {   // the shown picture is filled by a copy
            auto ops = typical(85); ops.back() = copy(kShown, W, H);
            CHECK(LearnSheet(ops, kShown, W, H).verdict == SheetVerdict::ShownNotDrawn);
        }
        {   // the HUD is drawn straight into the shown picture: no separate sheet
            std::vector<Op> ops{draw(kScene, W, H, false, true), draw(kShown, W, H, false, false)};
            for (int i = 0; i < 20; ++i) ops.push_back(draw(kShown, W, H, true, false));
            const Sheet s = LearnSheet(ops, kShown, W, H);
            CHECK(s.verdict == SheetVerdict::NoRun);
        }
        {   // a smaller target before the final draw is not a screen-size sheet
            auto ops = typical(0);
            ops.insert(ops.end() - 1, 10, draw(kSheet, W / 2, H / 2, true, false));
            CHECK(LearnSheet(ops, kShown, W, H).verdict == SheetVerdict::NoRun);
        }
        {   // a depth-tested run is scene work, not a HUD
            auto ops = typical(0);
            ops.insert(ops.end() - 1, 10, draw(kSheet, W, H, true, true));
            CHECK(LearnSheet(ops, kShown, W, H).verdict == SheetVerdict::NoRun);
        }
        {   // the sheet is also written by an opaque pass earlier in the frame
            auto ops = typical(40);
            ops.insert(ops.begin() + 1, draw(kSheet, W, H, false, false));
            const Sheet s = LearnSheet(ops, kShown, W, H);
            CHECK(s.verdict == SheetVerdict::OtherWrites && s.other == 1);
        }
        {   // compute and copies between the HUD draws do not break the run
            auto ops = typical(10);
            ops.insert(ops.end() - 3, dispatch(9, 64, 64));
            CHECK(LearnSheet(ops, kShown, W, H).verdict == SheetVerdict::Found);
        }
        for (auto v : {SheetVerdict::Found, SheetVerdict::NoShownWrite, SheetVerdict::ShownNotDrawn, SheetVerdict::NoRun,
                       SheetVerdict::ShortRun, SheetVerdict::OtherWrites})
            CHECK(std::strlen(SheetWhy(v)) > 10);
    }},
    {"interface over the scene in one picture: the third variant, its copy point and its refusals", [] {
        // The scene is finished into the picture, the interface drawn over it there, one draw to the shown picture.
        auto over_scene = [](uint32_t hud) {
            std::vector<Op> ops;
            ops.push_back(draw(kScene, W, H, false, true));
            ops.push_back(draw(kSheet, W, H, false, false)); // the scene's finishing pass into the picture
            for (uint32_t i = 0; i < hud; ++i) ops.push_back(draw(kSheet, W, H, true, false));
            ops.push_back(draw(kShown, W, H, false, false));
            return ops;
        };
        Sheet sheet; Snapshot snap;
        auto ops = over_scene(30);
        CHECK(ChooseHudVariant(ops, kShown, W, H, &sheet, &snap) == HudVariant::SheetAfterScene);
        CHECK(sheet.verdict == SheetVerdict::OtherWrites && sheet.run == 30 && sheet.run_start == 2 && sheet.other_after == 0 && sheet.edge_visible);
        CHECK(sheet.final_op == ops.size() - 1);
        CHECK(std::strstr(HudVariantName(HudVariant::SheetAfterScene), "hudfree/sheet-after-scene") != nullptr);
        CHECK(std::strstr(SheetAfterSceneWhy(sheet), "copied where the interface starts") != nullptr);
        // The two older variants keep winning on their own shapes.
        CHECK(ChooseHudVariant(typical(85), kShown, W, H, &sheet, &snap) == HudVariant::SheetRedraw);
        CHECK(ChooseHudVariant(on_screen(20), kShown, W, H, &sheet, &snap) == HudVariant::Snapshot);
        // Earlier interface-like draws (a blended effect before the scene's last pass) do not matter: the run is the last one.
        ops = over_scene(30);
        ops.insert(ops.begin() + 1, 3, draw(kSheet, W, H, true, false));
        CHECK(ChooseHudVariant(ops, kShown, W, H, &sheet, &snap) == HudVariant::SheetAfterScene);
        CHECK(sheet.run == 30 && sheet.run_start == 5);
        // A copy into the picture in the middle of the interface run: the copy point would miss it.
        ops = over_scene(30);
        ops.insert(ops.begin() + 10, copy(kSheet, W, H));
        CHECK(ChooseHudVariant(ops, kShown, W, H, &sheet, &snap) == HudVariant::None);
        CHECK(sheet.other_after == 1 && std::strstr(SheetAfterSceneWhy(sheet), "in the middle") != nullptr);
        // Too few interface draws.
        CHECK(ChooseHudVariant(over_scene(3), kShown, W, H, &sheet, &snap) == HudVariant::None);
        // The scene arrives by a copy, which the live hooks do not see: fine unless the last draw before it was interface-like.
        ops = over_scene(30);
        ops[1] = copy(kSheet, W, H);
        CHECK(ChooseHudVariant(ops, kShown, W, H, &sheet, &snap) == HudVariant::SheetAfterScene && sheet.edge_visible);
        ops.insert(ops.begin() + 1, draw(4242, 256, 256, false, false));  // some other picture in between
        ops.insert(ops.begin() + 1, draw(kSheet, W, H, true, false));     // an interface-like draw, another picture, the copy, the run
        CHECK(ChooseHudVariant(ops, kShown, W, H, &sheet, &snap) == HudVariant::SheetAfterScene && !sheet.edge_visible);
        ops[1].recording = 7; // drawn from another recording: the run's own recording starts clean
        CHECK(LearnSheet(ops, kShown, W, H).edge_visible);
    }},
    {"the start of an interface run, draw by draw", [] {
        RunEdge e;
        CHECK(e.Draw(true));              // the first draw seen is interface-like: a start
        CHECK(!e.Draw(true) && !e.Draw(true));
        CHECK(!e.Draw(false));            // the scene writes again
        CHECK(e.Draw(true) && !e.Draw(true));
        e.Other();                        // a copy into the picture
        CHECK(e.Draw(true));
        e.Reset();
        CHECK(!e.Draw(false) && e.Draw(true));
    }},
    {"judged on the picture: a layer over most of the screen is not an interface", [] {
        const uint64_t px = uint64_t(W) * H;
        CoverJudge j;
        for (int i = 0; i < 500; ++i) CHECK(!j.Feed(px / 10, px, 1)); // an interface: a tenth of the screen
        CHECK(j.dropped == 0 && j.last_share < 0.11f);
        for (uint32_t i = 0; i + 1 < j.need; ++i) CHECK(!j.Feed(px * 9 / 10, px, 1));
        CHECK(!j.Feed(px / 10, px, 1));   // one normal frame starts the count again (a map screen that closed)
        for (uint32_t i = 0; i + 1 < j.need; ++i) CHECK(!j.Feed(px * 9 / 10, px, 1));
        CHECK(j.Feed(px * 9 / 10, px, 1));
        CHECK(j.dropped == 1 && j.over == 0);
        CHECK(!j.Feed(0, 0, 0));
        // several frames judged at once
        CoverJudge k;
        CHECK(!k.Feed(px * 8 * 40 / 10, px * 40, 40) && !k.Feed(px * 8 * 40 / 10, px * 40, 40) && k.Feed(px * 8 * 40 / 10, px * 40, 40));
    }},
    {"the limit on an interface's share follows what the screen itself shows (games with big panels)", [] {
        // Not measured, or a small interface: the fixed limits stand.
        CHECK(CoverLimit(.5f, -1.f) == .5f && CoverLimit(.25f, -1.f) == .25f);
        CHECK(CoverLimit(.5f, .10f) == .5f && CoverLimit(.25f, .05f) == .25f);
        // Panels that stay put over 55% of the screen while the map under them moves: 70% may be separated.
        CHECK(std::fabs(CoverLimit(.5f, .55f) - .70f) < 1e-5f && std::fabs(CoverLimit(.25f, .55f) - .70f) < 1e-5f);
        CHECK(CoverLimit(.5f, .99f) == .90f); // never the whole screen
        const uint64_t px = uint64_t(W) * H;
        // The fixed limit drops such a game's interface; the limit read from the screen keeps it.
        CoverJudge fixed, read;
        read.limit = CoverLimit(.5f, .55f);
        bool fixed_dropped = false;
        for (uint32_t i = 0; i < 400; ++i) { fixed_dropped |= fixed.Feed(px * 62 / 100, px, 1); CHECK(!read.Feed(px * 62 / 100, px, 1)); }
        CHECK(fixed_dropped && read.dropped == 0);
        // A layer over the whole screen that is not an interface is still refused there.
        bool dropped = false;
        for (uint32_t i = 0; i < read.need; ++i) dropped |= read.Feed(px, px, 1);
        CHECK(dropped);
        // The copy point: a run whose real interface covers 40% settles with the raised mark and fails with the fixed one.
        auto share_at = [](uint32_t skip) { return skip < 2 ? 0.95 : 0.40; };
        for (const bool raised : {false, true}) {
            SplitSearch s;
            s.Start(20, 0, raised ? CoverLimit(.25f, .35f) : .25f);
            for (int i = 0; i < 4000 && s.state == SplitSearch::State::Trying; ++i) s.Feed(uint64_t(share_at(s.skip) * double(px)), px, 1);
            CHECK(raised ? s.state == SplitSearch::State::Settled && s.skip == 2 : s.state == SplitSearch::State::Failed);
        }
    }},
    {"a settled HUD split holds immediately when moving scenery leaks through", [] {
        CoverJudge judge;
        CHECK(!judge.RecheckSplit(3, 1000, 1) && !judge.clean_needed);
        CHECK(!judge.RecheckSplit(623, 1000, 1) && judge.clean_needed);
        CHECK(!judge.RecheckSplit(0, 0, 0) && judge.clean_needed);
        CHECK(!judge.RecheckSplit(3, 1000, 1) && judge.clean_needed);
        CHECK(!judge.RecheckSplit(3, 1000, 1) && !judge.clean_needed);
        for (int i = 0; i < 5; ++i)
            CHECK(!judge.RecheckSplit(608, 1000, 1) && judge.clean_needed);
        CHECK(judge.RecheckSplit(634, 1000, 1) && judge.clean_needed);

        SplitSearch split;
        split.Start(47, 1);
        CHECK(split.HasOtherCopy());
        split.RestartAfterLeak(.25f);
        CHECK(split.skip == 2 && split.lo == 2); // since d7eab3e8 the draws next to the rejected one are tried first
        while (split.state == SplitSearch::State::Trying) {
            CHECK(split.skip > 1);
            split.Feed(split.skip < 19 ? 608 : 3, 1000, 1);
        }
        CHECK(split.state == SplitSearch::State::Settled && split.skip == 19);
        split.Start(47, 46);
        CHECK(split.HasOtherCopy());
        split.RestartAfterLeak(.25f);
        CHECK(split.skip == 0 && split.Feed(0, 0, 0) == SplitSearch::Step::Hold);
        judge.Reset();
        judge.limit = CoverLimit(.5f, .55f);
        CHECK(!judge.RecheckSplit(623, 1000, 1) && !judge.clean_needed);
    }},
    {"a blur that drew the world anew behind a menu: another copy point is looked for at once, even from a proven one", [] {
        CoverJudge judge;
        judge.limit = .25f;
        for (int i = 0; i < 24; ++i) CHECK(!judge.RecheckSplit(5, 1000, 1));
        CHECK(judge.proven);
        CHECK(!judge.RecheckSplit(1000, 1000, 1));       // a flash: waited out
        CHECK(judge.RecheckSplit(1000, 1000, 1, true));   // the world drawn anew: searched at the first measurement
        judge.Reset();
        for (int i = 0; i < 24; ++i) CHECK(!judge.RecheckSplit(5, 1000, 1));
        CHECK(!judge.RecheckSplit(5, 1000, 1, true));     // within its limit: nothing to look for
    }},
    {"after a pause's blur the copy point of play comes back once the menu over it has gone", [] {
        PointAfterBlur blur;
        CHECK(!blur.Back(1, .003f));             // nothing searched: play's point stays
        blur.Searching(1);                       // the blur at point 1 (play's)
        blur.Settled(2);                         // the menu over it is separated from point 2
        CHECK(!blur.Back(2, .083f));             // settled: the menu's share is noted
        for (int i = 0; i < 100; ++i) CHECK(!blur.Back(2, .08f)); // the pause goes on
        CHECK(!blur.Back(2, .002f));             // the menu has gone: once is not enough
        CHECK(blur.Back(2, .002f) && blur.play == 1);
        CHECK(!blur.active && !blur.Back(2, .001f));
        // A search that ends at play's point or before it leaves nothing to come back to.
        blur.Searching(3); blur.Settled(3);
        CHECK(!blur.active);
        // A second search while away keeps play's point.
        blur.Searching(1); blur.Settled(2); blur.Searching(2); blur.Settled(4);
        CHECK(blur.play == 1 && !blur.Back(4, .1f) && !blur.Back(4, .01f) && blur.Back(4, .01f) && blur.play == 1);
        // The next pause: its point is used again at once, never one at or before play's.
        CHECK(blur.Again(1) == 4 && blur.Again(4) == UINT32_MAX);
        blur.Searching(1);
        CHECK(blur.Again(1) == UINT32_MAX); // only between pauses
    }},
    {"a search because of a blur never tries a point before it first", [] {
        SplitSearch split;
        split.Start(21, 0);
        split.state = SplitSearch::State::Settled;
        split.last_verified = 0; split.skip = 1;
        split.RestartAfterLeak(.25f, true, true);
        CHECK(split.skip == 2);
        split.state = SplitSearch::State::Settled;
        split.last_verified = 0; split.skip = 1;
        split.RestartAfterLeak(.25f, true);
        CHECK(split.skip == 0); // an ordinary leak still tries the point verified before first
    }},
    {"a search because of a blur is over within a few measurements and stops right behind it", [] {
        const auto run = [](uint32_t blur_at, uint32_t draws, int* measurements) {
            SplitSearch split;
            split.Start(draws, 0);
            split.state = SplitSearch::State::Settled;
            split.RestartAfterLeak(.25f, true, true);
            while (split.state == SplitSearch::State::Trying && *measurements < 1000) {
                ++*measurements;
                split.Feed(split.skip <= blur_at ? 1000 : 80, 1000, 1, nullptr, true); // the menu over it: 8%
            }
            return split.state == SplitSearch::State::Settled ? split.skip : UINT32_MAX;
        };
        int n = 0;
        CHECK(run(0, 21, &n) == 1 && n <= 3); // the blur is the first draw
        n = 0;
        CHECK(run(3, 21, &n) == 4 && n <= 9); // three more layers before it: every point in turn, none behind the menu
        n = 0;
        CHECK(run(17, 60, &n) == 18 && n <= 40); // far into the run: the halving finds it as before
        // An ordinary leak is still averaged over many pictures.
        SplitSearch split;
        split.Start(21, 0);
        split.state = SplitSearch::State::Settled;
        split.RestartAfterLeak(.25f, true);
        CHECK(split.settle == 12 && split.sample == 24);
    }},
    {"a flash over the screen does not cost a proven copy point its place", [] {
        SplitSearch split;
        split.Start(10, 0);
        for (int i = 0; i < 4000 && split.state == SplitSearch::State::Trying; ++i) split.Feed(100, 1000, 1, nullptr, true);
        CHECK(split.state == SplitSearch::State::Settled && split.skip == 0);
        CoverJudge judge;
        judge.limit = .25f;
        for (int i = 0; i < 24; ++i) CHECK(!judge.RecheckSplit(100, 1000, 1));
        CHECK(judge.proven);
        // Two seconds of a tint drawn last: held, never searched; clean again two measurements after it.
        for (int i = 0; i < 300; ++i) CHECK(!judge.RecheckSplit(1000, 1000, 1) && judge.clean_needed);
        CHECK(!judge.RecheckSplit(100, 1000, 1) && !judge.RecheckSplit(100, 1000, 1) && !judge.clean_needed);
        // One that stays: searched once, nothing is better, back at the proven point and clean as soon as it ends.
        int leaks = 0;
        while (!judge.RecheckSplit(1000, 1000, 1)) ++leaks;
        CHECK(leaks == int(CoverJudge::kProven) - 1);
        split.RestartAfterLeak(.25f, judge.proven);
        SplitSearch::Step step = SplitSearch::Step::Hold;
        for (int i = 0; i < 4000 && step == SplitSearch::Step::Hold; ++i) step = split.Feed(1000, 1000, 1, nullptr, true);
        CHECK(step == SplitSearch::Step::Fail && split.ReturnToProven());
        CHECK(split.state == SplitSearch::State::Settled && split.skip == 0);
        judge.KeepWatching();
        for (int i = 0; i < 1000; ++i) CHECK(!judge.RecheckSplit(1000, 1000, 1) && judge.clean_needed);
        CHECK(!judge.RecheckSplit(100, 1000, 1) && !judge.RecheckSplit(100, 1000, 1) && !judge.clean_needed);
        // A point that never was right is given up as before.
        SplitSearch fresh;
        fresh.Start(10, 0);
        fresh.RestartAfterLeak(.25f);
        for (int i = 0; i < 4000 && fresh.state == SplitSearch::State::Trying; ++i) fresh.Feed(1000, 1000, 1, nullptr, true);
        CHECK(fresh.state == SplitSearch::State::Failed && !fresh.ReturnToProven());
    }},
    {"play, a pause menu and back: each shape of frame starts at its own copy point", [] {
        SplitMemory known;
        CHECK(!known.Find(30));
        known.Note(30, 1, false); known.Note(30, 1, true);
        known.Note(60, 2, false); // the pause menu
        CHECK(known.Find(31) && known.Find(31)->skip == 1 && known.Find(31)->proven);
        CHECK(known.Find(60)->skip == 2 && !known.Find(60)->proven && !known.Find(45));
        // Back to play while a tint lies over the screen: every point fails, and the search ends at the proven one.
        SplitSearch split;
        const auto* before = known.Find(31);
        split.Start(31, before->skip, .25f, before->proven);
        auto step = SplitSearch::Step::Hold;
        for (int i = 0; i < 8000 && step == SplitSearch::Step::Hold; ++i) step = split.Feed(1000, 1000, 1, nullptr, true);
        CHECK(step == SplitSearch::Step::Fail && split.ScreenCovered() && split.ReturnToProven() && split.skip == 1);
        // Right only for a moment, then covered: back there too. With half the screen separated everywhere it is refuted.
        for (const uint64_t px : {uint64_t(1000), uint64_t(600)}) {
            SplitSearch once;
            once.Start(11, 8, .25f, false, true);
            step = SplitSearch::Step::Hold;
            for (int i = 0; i < 8000 && step == SplitSearch::Step::Hold; ++i) step = once.Feed(px, 1000, 1, nullptr, true);
            CHECK(step == SplitSearch::Step::Fail && once.ReturnToProven() == (px == 1000));
            CHECK(px != 1000 || (once.skip == 8 && once.state == SplitSearch::State::Settled));
        }
        // Never seen before: given up, but known to say nothing about the interface. Real panels do.
        SplitSearch fresh; fresh.Start(12);
        for (int i = 0; i < 8000 && fresh.state == SplitSearch::State::Trying; ++i) fresh.Feed(1000, 1000, 1, nullptr, true);
        CHECK(fresh.ScreenCovered() && !fresh.ReturnToProven());
        fresh.Start(12);
        for (int i = 0; i < 8000 && fresh.state == SplitSearch::State::Trying; ++i) fresh.Feed(600, 1000, 1, nullptr, true);
        CHECK(fresh.state == SplitSearch::State::Failed && !fresh.ScreenCovered());
        // Another point in the same frame loses the old one's proof; the fifth shape pushes the oldest out.
        known.Note(30, 4, false);
        CHECK(known.Find(30)->skip == 4 && !known.Find(30)->proven);
        known.Note(100, 0, true); known.Note(200, 0, true); known.Note(300, 0, true);
        CHECK(!known.Find(60) && known.Find(30) && known.Find(300));
    }},
    {"after a level switch the proven copy point is used at once, and doubted at once when it is wrong", [] {
        SplitSearch split;
        split.Start(30, 1, .25f, true, true);
        CHECK(split.SettleAtProven() && split.state == SplitSearch::State::Settled && split.skip == 1);
        CoverJudge judge; judge.limit = .25f; judge.StartAgain();
        CHECK(judge.clean_needed == 2 && !judge.RecheckSplit(5, 1000, 1) && !judge.RecheckSplit(5, 1000, 1) && !judge.clean_needed);
        // Another screen with as many draws: searched again after a few measured pictures.
        judge.StartAgain();
        int leaks = 0;
        while (!judge.RecheckSplit(900, 1000, 1)) ++leaks;
        CHECK(leaks == int(CoverJudge::kUnproven) - 1);
        // Right only once, or never seen: tried out as before.
        split.Start(30, 1, .25f, false, true);
        CHECK(!split.SettleAtProven() && split.state == SplitSearch::State::Trying);
        split.Start(30);
        CHECK(!split.SettleAtProven());
    }},
    {"pictures made anew are looked at soon, a menu or a loading screen is not", [] {
        RemadeWatch w;
        w.Size(3440, 1440, 1000);
        for (int i = 0; i < 100; ++i) CHECK(!w.Missed(false)); // nothing was made anew: the long wait stays
        w.Size(2294, 960, 1016);
        CHECK(!w.Missed(false) && !w.Missed(false) && w.Missed(false));
        for (uint32_t i = 0; i < RemadeWatch::kFound; ++i) CHECK(!w.Missed(true));
        for (int i = 0; i < 100; ++i) CHECK(!w.Missed(false)); // found for a while since: over
        w.Size(2294, 960, 1032);
        CHECK(!w.Missed(false) && !w.Missed(false) && !w.Missed(false));
        w.Size(2294, 960, 4032); // DLAA for a while, then the same size again
        int learned = 0;
        for (int i = 0; i < 100; ++i) learned += w.Missed(false);
        CHECK(learned == int(RemadeWatch::kTries));
        w.Unwatched();
        CHECK(!w.Missed(false) && !w.Missed(true) && !w.Missed(false) && !w.Missed(false)); // the last picture of the size before
        CHECK(w.Missed(false));
    }},
    {"the copy point inside the interface run is found on the picture", [] {
        const uint64_t px = uint64_t(W) * H;
        // A game whose run starts with `layers` full-screen draws (60% of the screen) and ends with the real HUD (5%).
        auto share_at = [](uint32_t skip, uint32_t layers) { return skip < layers ? 0.60 : 0.05; };
        auto run_search = [&](uint32_t run, uint32_t layers, uint32_t* frames_held) {
            SplitSearch s;
            s.Start(run);
            uint32_t held = 0;
            for (int i = 0; i < 4000; ++i) {
                const auto step = s.Feed(uint64_t(share_at(s.skip, layers) * double(px)), px, 1);
                if (step != SplitSearch::Step::Hold) break;
                ++held;
            }
            if (frames_held) *frames_held = held;
            return s;
        };
        uint32_t held = 0;
        SplitSearch s = run_search(30, 3, &held);
        CHECK(s.state == SplitSearch::State::Settled && s.skip == 3);
        CHECK(s.trials <= 6 && held < 6 * (s.settle + s.sample));
        s = run_search(30, 0, &held);                 // an ordinary HUD: settled at the run's start after one trial
        CHECK(s.state == SplitSearch::State::Settled && s.skip == 0 && s.trials == 1);
        s = run_search(30, 29, nullptr);
        CHECK(s.state == SplitSearch::State::Settled && s.skip == 29);
        s = run_search(30, 30, nullptr);              // the whole run is full-screen layers: not an interface
        CHECK(s.state == SplitSearch::State::Failed && s.skip == 30);
        s = run_search(4, 1, nullptr);
        CHECK(s.state == SplitSearch::State::Settled && s.skip == 1);
        // Once settled it shows; a remembered skip is tried first.
        CHECK(s.Feed(px, px, 1) == SplitSearch::Step::Show);
        SplitSearch r; r.Start(30, 3);
        CHECK(r.skip == 3);
        for (int i = 0; i < 4000 && r.state == SplitSearch::State::Trying; ++i) r.Feed(uint64_t(share_at(r.skip, 3) * double(px)), px, 1);
        CHECK(r.state == SplitSearch::State::Settled && r.skip == 3);
        // The copy inside a streak.
        StreakCopy c; c.Begin();
        CHECK(!c.Draw(2) && !c.Draw(2) && c.Draw(2) && !c.Draw(2));
        c.Begin();
        CHECK(c.Draw(0) && !c.Draw(0));
    }},
    {"HUD search checks skipped points and resumes after missing measurements", [] {
        const auto find = [](SplitSearch& split, uint32_t valid) {
            for (unsigned frame = 0; frame < 2000 && split.state == SplitSearch::State::Trying; ++frame)
                split.Feed(split.skip == valid ? 1u : 100u, 100, 1);
            CHECK(split.state == SplitSearch::State::Settled && split.skip == valid);
        };
        SplitSearch isolated;
        isolated.Start(6);
        find(isolated, 1);
        SplitSearch reordered;
        reordered.Start(6, 3);
        reordered.RestartAfterLeak(.25f);
        find(reordered, 1);
        reordered.RestartAfterLeak(.25f);
        CHECK(reordered.skip == 3);
        find(reordered, 3);
        CHECK(reordered.trials == 1);
        using Measurement = SplitSearch::Measurement;
        CHECK(reordered.ObserveMeasurement(100, true) == Measurement::Current);
        CHECK(reordered.ObserveMeasurement(219, false) == Measurement::Current);
        CHECK(reordered.ObserveMeasurement(220, false) == Measurement::Lost);
        CHECK(reordered.ObserveMeasurement(221, false) == Measurement::Missing);
        CHECK(reordered.ObserveMeasurement(222, true) == Measurement::Resumed);
        CHECK(reordered.skip == 3 && reordered.state == SplitSearch::State::Settled);
    }},
    {"sheet state at the final draw: only states proven inside this recording, all agreeing", [] {
        constexpr uint32_t PSR = 0x80, NPSR_PSR = 0xC0, RT = 0x4;
        const StateSource known_psr{Lookup::Known, PSR}, absent{Lookup::Absent, 0}, unavailable{Lookup::Unavailable, 0};
        // (a) the game moves subresource 0 only: the whole-resource lookup has nothing, the
        // subresource-0 lookup and the tracker know it (the tester's 2026-11-26 run refused this case).
        SheetStateInputs a{true, absent, known_psr, known_psr};
        SheetState s = ResolveSheetState(a);
        CHECK(s.known && s.state == PSR && !std::strcmp(s.source, "subresource-0 transition"));
        // whole-resource transition known, others agree
        SheetStateInputs w{true, {Lookup::Known, NPSR_PSR}, {Lookup::Known, NPSR_PSR}, {Lookup::Known, NPSR_PSR}};
        CHECK(ResolveSheetState(w).known && ResolveSheetState(w).state == NPSR_PSR);
        // only the independent tracker saw it (the main record was incomplete)
        SheetStateInputs t{true, unavailable, unavailable, known_psr};
        CHECK(ResolveSheetState(t).known && !std::strcmp(ResolveSheetState(t).source, "barrier tracker"));
        // (b) the HUD drawn in another list than the final draw: never resolved at recording time
        SheetStateInputs b{false, known_psr, known_psr, known_psr};
        s = ResolveSheetState(b);
        CHECK(!s.known && std::strstr(s.why, "another command list"));
        // disagreement is refused
        SheetStateInputs d{true, {Lookup::Known, PSR}, {Lookup::Known, NPSR_PSR}, absent};
        CHECK(!ResolveSheetState(d).known && std::strstr(ResolveSheetState(d).why, "disagree"));
        // nothing seen at all although drawn and read in this list: an unobserved barrier method
        SheetStateInputs n{true, absent, absent, absent};
        CHECK(!ResolveSheetState(n).known && std::strstr(ResolveSheetState(n).why, "not observed"));
        // incomplete records
        SheetStateInputs u{true, unavailable, absent, unavailable};
        CHECK(!ResolveSheetState(u).known && std::strstr(ResolveSheetState(u).why, "incomplete"));
        // COMMON and render-target states are never used
        SheetStateInputs c{true, {Lookup::Known, 0}, absent, absent};
        CHECK(!ResolveSheetState(c).known && std::strstr(ResolveSheetState(c).why, "COMMON"));
        SheetStateInputs r{true, {Lookup::Known, RT}, absent, absent};
        CHECK(!ResolveSheetState(r).known && std::strstr(ResolveSheetState(r).why, "render target"));
    }},
    {"HUD paste: real pixels within one pixel of a HUD difference replace the generated picture", [] {
        const uint32_t w = 7, h = 5;
        std::vector<float> real(w * h * 3, 0.2f), hf(w * h * 3, 0.2f), gen(w * h * 3, 0.5f);
        // one HUD pixel at (3, 2), and a sub-threshold difference at (0, 0)
        real[(2 * w + 3) * 3 + 1] = 0.9f;
        real[0] = 0.2f + 0.001f;
        PasteHud(real.data(), hf.data(), gen.data(), w, h);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const bool inside = x >= 2 && x <= 4 && y >= 1 && y <= 3;
                const float g = gen[(y * w + x) * 3 + 2];
                CHECK(inside ? g == 0.2f : g == 0.5f);
            }
        // display terms: HDR values above 1.0 clip, so two bright values do not count as HUD
        const float a[3] = {4.f, 4.f, 4.f}, b[3] = {6.f, 6.f, 6.f};
        CHECK(!HudPixel(a, b));
        const float c[3] = {0.f, 0.f, 0.f}, d[3] = {-0.5f, 0.f, 0.f}; // negative scRGB clips at 0
        CHECK(!HudPixel(c, d));
        // the threshold is 4/255 in display terms
        const float e[3] = {0.5f, 0.5f, 0.5f};
        float f[3] = {0.5f, 0.5f, 0.5f};
        f[0] = std::pow(DisplayValue(0.5f) + 3.f / 255.f, 2.2f);
        CHECK(!HudPixel(e, f));
        f[0] = std::pow(DisplayValue(0.5f) + 5.f / 255.f, 2.2f);
        CHECK(HudPixel(e, f));
    }},
    {"HUD paste on SDR and PQ pictures: the HUD test is in display terms of the stored values", [] {
        // SDR (8-bit): stored values are display-encoded, so the 4/255 threshold is on them directly.
        const float dark[3] = {10.f / 255, 10.f / 255, 10.f / 255}, dark2[3] = {12.f / 255, 12.f / 255, 12.f / 255};
        CHECK(!HudPixel(dark, dark2, kPictureSdr));   // 2 codes in a shadow: not HUD
        CHECK(HudPixel(dark, dark2, kPictureLinear)); // (the linear rule called it HUD)
        const float hi[3] = {240.f / 255, 240.f / 255, 240.f / 255}, hi7[3] = {247.f / 255, 247.f / 255, 247.f / 255};
        CHECK(HudPixel(hi, hi7, kPictureSdr));        // 7 codes in a highlight: HUD
        CHECK(!HudPixel(hi, hi7, kPictureLinear));    // (the linear rule missed it)
        const float x3[3] = {0.5f, 0.5f, 0.5f}, y3[3] = {0.5f + 3.f / 255, 0.5f, 0.5f}, y5[3] = {0.5f + 5.f / 255, 0.5f, 0.5f};
        CHECK(!HudPixel(x3, y3, kPictureSdr));
        CHECK(HudPixel(x3, y5, kPictureSdr));
        // PQ: decoded to the linear scale of FP16 (1.0 = 80 nits), then the linear rule.
        CHECK(std::fabs(PqToLinear80(0.f)) < 1e-6f);
        CHECK(std::fabs(PqToLinear80(1.f) - 125.f) < 1e-2f);                // 10000 nits
        CHECK(std::fabs(PqToLinear80(0.5080784f) * 80.f - 100.f) < 0.1f);   // PQ 0.508 = 100 nits
        const float p1[3] = {0.40f, 0.40f, 0.40f}, p2[3] = {0.41f, 0.40f, 0.40f};
        CHECK(HudPixel(p1, p2, kPicturePq) ==
              (std::fabs(DisplayValue(PqToLinear80(0.40f)) - DisplayValue(PqToLinear80(0.41f))) > kHudThreshold));
        const float b1[3] = {0.80f, 0.80f, 0.80f}, b2[3] = {0.90f, 0.90f, 0.90f};
        CHECK(!HudPixel(b1, b2, kPicturePq)); // both above 80 nits: clipped in display terms, as FP16
        // The default stays the proven linear FP16 rule.
        CHECK(HudPixel(dark, dark2) == HudPixel(dark, dark2, kPictureLinear));
    }},
    {"turning Frame Generation on selects Fast when no model was chosen for the game", [] {
        using namespace na::fglive;
        CHECK(ModelToAskWhenTurnedOn(1, kModelNotChosen, true) == kModelFast); // x2
        CHECK(ModelToAskWhenTurnedOn(2, kModelNotChosen, true) == kModelFast); // x3
        CHECK(ModelToAskWhenTurnedOn(1, 7, true) == kModelFast);               // an unknown stored value counts as not chosen
        CHECK(ModelToAskWhenTurnedOn(1, kModelQuality, true) == kModelNotChosen); // the player's choice stays
        CHECK(ModelToAskWhenTurnedOn(2, kModelFast, true) == kModelNotChosen);    // nothing to ask again
        CHECK(ModelToAskWhenTurnedOn(0, kModelNotChosen, true) == kModelNotChosen); // Off asks nothing
        CHECK(ModelToAskWhenTurnedOn(1, kModelNotChosen, false) == kModelNotChosen); // FSR 3.1 has no NVIDIA model
    }},
    {"a stored model request is not called applied before the replacement generates a picture", [] {
        using namespace na::fglive;
        // Frame Generation on: stored, not applied.
        CHECK(ModelStateOnceStored(true) == kModelStateStored);
        CHECK(NextModelState(kModelStateStored, true, 500, 500) == kModelStateStored); // being made, or the menu is open: nothing new yet
        CHECK(NextModelState(kModelStateStored, true, 501, 500) == kModelStateApplied); // its first picture
        // Off: nothing is waiting to be made; the next start uses the request.
        CHECK(ModelStateOnceStored(false) == kModelStateApplied);
        CHECK(NextModelState(kModelStateStored, false, 500, 500) == kModelStateApplied); // turned off while it was made
        // Every other state is left alone, whatever was generated.
        for (uint32_t st : {kModelStateNone, kModelStateChanging, kModelStateApplied, kModelStateRefused})
            CHECK(NextModelState(st, true, 900, 500) == st);
    }},
    {"an interface of one to three draws is found and marked unsure; longer ones are found as before", [] {
        using namespace na::fglive;
        for (uint32_t n : {1u, 3u, 40u}) {
            const auto found = FindInterface(typical(n), kShown, W, H, true);
            CHECK(found.variant == HudVariant::SheetRedraw && found.sheet.sheet == kSheet && found.sheet.run == n && found.target == kShown);
            CHECK(found.unsure == (n < 4));
        }
        CHECK(FindInterface(typical(2), kShown, W, H, false).variant == HudVariant::None); // refused by the picture not long ago
        // A crosshair straight on the shown picture.
        std::vector<Op> ops{draw(kScene, W, H, false, true), draw(kShown, W, H, false, false), draw(kShown, W, H, true, false)};
        const auto direct = FindInterface(ops, kShown, W, H, true);
        CHECK(direct.variant == HudVariant::Snapshot && direct.unsure && direct.snap.draws_before == 1 && direct.snap.run_here == 1);
        for (int i = 0; i < 9; ++i) ops.push_back(draw(kShown, W, H, true, false));
        const auto sure = FindInterface(ops, kShown, W, H, false);
        CHECK(sure.variant == HudVariant::Snapshot && !sure.unsure && sure.snap.run_here == 10);
    }},
    {"a picture that a whole copy brings to the screen is looked at in the place of the shown one", [] {
        using namespace na::fglive;
        constexpr uint64_t kOwn = 44;
        std::vector<Op> ops{draw(kScene, W, H, false, true), draw(kOwn, W, H, false, false)};
        for (int i = 0; i < 8; ++i) ops.push_back(draw(kOwn, W, H, true, false));
        ops.push_back(copy(kShown, W, H));
        CHECK(FindInterface(ops, kShown, W, H, true).target == kShown); // where the copy comes from is not known
        ops.back().in = {{kOwn, W, H}};
        const auto found = FindInterface(ops, kShown, W, H, true);
        CHECK(found.target == kOwn && found.variant == HudVariant::Snapshot && !found.unsure && found.snap.draws_before == 1);
        ops.back().in = {{kOwn, W / 2, H / 2}};
        CHECK(FindInterface(ops, kShown, W, H, true).target == kShown); // not a whole copy
    }},
    {"a compute step that lays an interface layer over the scene is found, an anti-aliasing step is not", [] {
        using namespace na::fglive;
        std::vector<Op> ops{draw(kScene, W, H, false, true), draw(kSheet, W, H, true, false), draw(kSheet, W, H, true, false), dispatch(kShown, W, H)};
        ops.back().in = {{kScene, W, H}, {kSheet, W, H}};
        ops.back().pso = 31;
        const auto found = FindInterface(ops, kShown, W, H, true);
        CHECK(found.variant == HudVariant::BeforePass && found.unsure && found.pass.pso == 31 && found.pass.ordinal == 0);
        CHECK(found.pass.count == 1 && found.pass.sources[0] == kScene);
        CHECK(FindInterface(ops, kShown, W, H, false).variant == HudVariant::None);
        // Scene picture alone: anti-aliasing or sharpening.
        ops.back().in = {{kScene, W, H}};
        CHECK(FindInterface(ops, kShown, W, H, true).variant == HudVariant::None);
        // Drawn by compute over a picture that is already there, the second step with that shader.
        std::vector<Op> over{draw(kScene, W, H, false, true), dispatch(9, 64, 64), draw(kShown, W, H, false, false), dispatch(kShown, W, H)};
        over[1].pso = over[3].pso = 32;
        over[3].in = {{70, 1024, 1024}};
        const auto place = FindInterface(over, kShown, W, H, true);
        CHECK(place.variant == HudVariant::BeforePass && place.pass.count == 1 && place.pass.sources[0] == 0 && place.pass.ordinal == 1);
    }},
    {"a pause counted in presents is never longer than it is at 60 pictures a second", [] {
        PresentPause p;
        CHECK(p.Over(0, 1000)); // nothing set: no pause
        p.Set(100, 1800, 50000);
        CHECK(!p.Over(101, 50001));
        CHECK(p.Over(1900, 50001));          // the count ended it (a fast game)
        CHECK(!p.Over(100 + 1199, 50000 + 29999)); // 40 a second: just under 30 s, 1,199 presents
        CHECK(p.Over(100 + 1200, 50000 + 30000));  // 40 a second: the time ended it at 30 s, not at 45
        p.Clear(700);
        CHECK(!p.Over(699, 999999) && p.Over(700, 0)); // "at once from this present" keeps its meaning
    }},
    {"pictures that lie outside the card are made again, seldom and never in a loop", [] {
        constexpr uint64_t bytes = uint64_t(3440) * 1440 * 8;
        const auto feed = [](OffCard& o, float ms, uint64_t size, int n, uint64_t& now) { int asks = 0; for (int i = 0; i < n; ++i) { now += 70; asks += o.See(ms, size, now); } return asks; };
        uint64_t now = 1000;
        OffCard quick;
        CHECK(feed(quick, 0.1f, bytes, 5000, now) == 0);
        OffCard sniper; // the copy times of 2027-01-02
        CHECK(feed(sniper, 6.2f, bytes, 29, now) == 0);
        CHECK(feed(sniper, 4.4f, bytes, 1, now) == 1);
        CHECK(feed(sniper, 0.1f, bytes, 10, now) == 0);      // it helped
        CHECK(feed(sniper, 6.2f, bytes, 200, now) == 0);     // 14 s later: too soon
        now += 60000;
        CHECK(feed(sniper, 6.2f, bytes, 30, now) == 1);
        OffCard useless; // it does not help (a card that is this slow by itself): once, then never again
        CHECK(feed(useless, 6.2f, bytes, 100000, now) == 1);
        OffCard often; // it helps each time and comes back: three times in a run
        int asks = 0;
        for (int i = 0; i < 20; ++i) { asks += feed(often, 6.2f, bytes, 1000, now); feed(often, 0.1f, bytes, 5, now); }
        CHECK(asks == int(OffCard::kMost));
        OffCard hitches; // single slow copies
        for (int i = 0; i < 300; ++i) { CHECK(feed(hitches, 20.f, bytes, 5, now) == 0); feed(hitches, 0.1f, bytes, 1, now); }
        OffCard small; // a small picture's copy is too short to judge
        CHECK(feed(small, 0.3f, 640 * 360 * 4, 1000, now) == 0);
    }},}); }
