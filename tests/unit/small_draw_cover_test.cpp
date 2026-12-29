// jitter/small-overlays-by-cover: a draw of two triangles or fewer that reads a picture of the frame is a full-screen
// pass only when it covers the screen. What a pipeline's draws covered is measured and kept in this ledger.
#include "test_support.hpp"
#include "core/small_draw_cover.hpp"
using namespace neural_alias;
int main() { return test::run({
    {"an arrow head that reads the shadow picture moves once its pipeline's draws were measured small on two frames", [] {
        SmallDrawCover c;
        const uint64_t scene = 3440ull * 1440, head = 0x1234;
        // Nothing measured: unknown, stays still, and every draw is to be counted.
        CHECK(c.Of(head) == Cover::Unknown && c.WantsMeasure(head, 10));
        CHECK(SmallDrawIs(true, c.Of(head)) == SmallDraw::StillUnmeasured && !SmallDrawMoves(SmallDrawIs(true, c.Of(head))));
        // Fourteen heads of one frame are one frame's proof, not fourteen.
        for (int i = 0; i < 14; ++i) c.Measured(head, 900, scene, 10);
        CHECK(c.Of(head) == Cover::Unknown && c.WantsMeasure(head, 11));
        c.Measured(head, 1200, scene, 11);
        CHECK(c.Of(head) == Cover::Small && c.SmallPipelines() == 1);
        CHECK(SmallDrawIs(true, c.Of(head)) == SmallDraw::MovesMeasured && SmallDrawMoves(SmallDrawIs(true, c.Of(head))));
        // Known small: measured again only now and then.
        CHECK(!c.WantsMeasure(head, 12) && !c.WantsMeasure(head, 11 + SmallDrawCover::kRecheckEvery - 1));
        CHECK(c.WantsMeasure(head, 11 + SmallDrawCover::kRecheckEvery));
    }},
    {"a pass that covers the screen stays a full-screen pass, shaded per pixel or in blocks", [] {
        SmallDrawCover c;
        const uint64_t scene = 3440ull * 1440, glow = 0x77, blocks = 0x78;
        c.Measured(glow, scene, scene, 5);
        CHECK(c.Of(glow) == Cover::Whole && !c.WantsMeasure(glow, 6) && c.WholePipelines() == 1);
        CHECK(SmallDrawIs(true, c.Of(glow)) == SmallDraw::StillWhole && !SmallDrawMoves(SmallDrawIs(true, c.Of(glow))));
        // In 2x2 blocks its shader runs on a quarter of the pixels; the host hands over the count times the block.
        CHECK(SmallDrawCover::CoversScreen(scene / 4, scene));
        c.Measured(blocks, (scene / 4) * 4, scene, 5);
        CHECK(c.Of(blocks) == Cover::Whole);
        // A big billboard under a quarter of the scene is still a small picture.
        CHECK(!SmallDrawCover::CoversScreen(scene / 5, scene));
    }},
    {"one shader for rectangles of every size: a draw that covered the screen keeps all of them still", [] {
        SmallDrawCover c;
        const uint64_t scene = 1920ull * 1080, both = 0x9;
        c.Measured(both, 400, scene, 1);
        c.Measured(both, 400, scene, 2);
        CHECK(c.Of(both) == Cover::Small && c.SmallPipelines() == 1);
        c.Measured(both, scene, scene, 18);
        CHECK(c.Of(both) == Cover::Whole && c.MixedPipelines() == 1 && c.SmallPipelines() == 0 && c.WholePipelines() == 0);
        c.Measured(both, 400, scene, 19); // small draws afterwards change nothing
        CHECK(c.Of(both) == Cover::Whole && !c.WantsMeasure(both, 40));
    }},
    {"a draw that shaded nothing says nothing; a draw that reads no picture of the frame needs no measurement", [] {
        SmallDrawCover c;
        c.Measured(0x5, 0, 1920ull * 1080, 1);
        c.Measured(0x5, 0, 1920ull * 1080, 2);
        CHECK(c.Of(0x5) == Cover::Unknown && c.WantsMeasure(0x5, 3));
        c.Measured(0, 100, 1920ull * 1080, 2); // no pipeline
        c.Measured(0x6, 100, 0, 2);           // no scene
        CHECK(c.Of(0x6) == Cover::Unknown);
        CHECK(SmallDrawIs(false, Cover::Unknown) == SmallDraw::Moves && SmallDrawIs(false, Cover::Whole) == SmallDraw::Moves);
    }},
    {"a draw that a scissor or a stencil test may cut stays still, whatever its pipeline was measured to cover", [] {
        CHECK(SmallDrawIs(true, Cover::Small, true) == SmallDraw::StillCut && !SmallDrawMoves(SmallDraw::StillCut));
        CHECK(SmallDrawIs(false, Cover::Unknown, true) == SmallDraw::Moves); // reads no picture of the frame: as before
        CHECK(!ScissorCuts(0, 0, 1920, 1080, 1920, 1080) && !ScissorCuts(-8, 0, 32767, 32767, 1920, 1080));
        CHECK(StencilCuts(true, false) && !StencilCuts(true, true) && !StencilCuts(false, false));
        CHECK(ScissorCuts(1, 0, 1920, 1080, 1920, 1080) && ScissorCuts(0, 0, 1920, 1079, 1920, 1080));
    }},
    {"a new scene forgets what was measured; a full ledger forgets the pipeline not seen for longest", [] {
        SmallDrawCover c;
        const uint64_t scene = 1920ull * 1080;
        c.Measured(1, 100, scene, 1);
        c.Measured(1, 100, scene, 2);
        CHECK(c.Of(1) == Cover::Small);
        for (uint64_t k = 2; k <= SmallDrawCover::kKeys; ++k) c.Measured(k, 100, scene, 3);
        c.Seen(1, 50);                  // still drawn
        c.Measured(1000, 100, scene, 51); // takes the place of one not seen since frame 3
        CHECK(c.Of(1) == Cover::Small);
        c.Reset();
        CHECK(c.Of(1) == Cover::Unknown && c.SmallPipelines() == 0);
    }},
}); }
