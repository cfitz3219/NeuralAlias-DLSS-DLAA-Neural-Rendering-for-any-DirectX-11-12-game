// Which draws are kept out of DLSS and laid over its result (core/late_overlay.hpp).
#include "test_support.hpp"
#include "core/late_overlay.hpp"
using namespace neural_alias;
namespace {
LateFacts Piece()
{
    LateFacts f;
    f.scene_colour = f.before_handover = f.one_target = f.scene_viewport = f.blended = true;
    f.src = kBlendSrcAlpha; f.dst = kBlendInvSrcAlpha; f.op = kBlendOpAdd;
    f.stencil_test = f.stencil_marks = true; f.stencil_func = 6;
    return f;
}
LateFacts Name() { auto f = Piece(); f.stencil_marks = false; return f; }
}
int main() { return test::run({
    {"a piece that marks is taken, what is laid over after it follows, and nothing before it", [] {
        CHECK(LateRule(Name(), false, 0) == LateAnswer::Ordinary);
        CHECK(LateRule(Piece(), false, 0) == LateAnswer::Take);
        CHECK(LateRule(Name(), true, 1) == LateAnswer::Follow);
        auto plain = Name(); plain.stencil_test = false;
        CHECK(LateRule(plain, true, 1) == LateAnswer::Follow);
    }},
    {"depth-tested draws, other pictures and what comes after the hand-over stay as they are", [] {
        auto f = Piece(); f.blended = false; f.depth_test = f.depth_writes = true; CHECK(LateRule(f, true, 1) == LateAnswer::Ordinary);
        f.blended = true; f.src = kBlendOne; f.dst = kBlendZero; CHECK(LateRule(f, true, 1) == LateAnswer::Ordinary); // it replaces what is there
        f = Name(); f.depth_test = f.depth_writes = true; f.colours = 0; CHECK(LateRule(f, true, 1) == LateAnswer::Ordinary);
        f = Name(); f.depth_test = true; CHECK(LateRule(f, false, 0) == LateAnswer::Ordinary);
        f = Piece(); f.scene_colour = false; CHECK(LateRule(f, true, 1) == LateAnswer::Ordinary);
        f = Piece(); f.before_handover = false; CHECK(LateRule(f, true, 1) == LateAnswer::Ordinary);
    }},
    {"an outline mask that always passes is no piece", [] {
        auto f = Piece(); f.stencil_func = kCompareAlways; CHECK(LateRule(f, false, 0) == LateAnswer::Ordinary);
    }},
    {"what cannot go into the layer says why", [] {
        auto f = Piece(); f.dst = kBlendZero; CHECK(LateRule(f, false, 0) == LateAnswer::OtherBlend);
        f = Piece(); f.src = kBlendOne; CHECK(LateRule(f, false, 0) == LateAnswer::Take);
        f = Name(); f.reads_scene = true; CHECK(LateRule(f, true, 1) == LateAnswer::ReadsScene);
        f = Piece(); f.one_target = false; CHECK(LateRule(f, false, 0) == LateAnswer::SeveralTargets);
        f = Piece(); f.scene_viewport = false; CHECK(LateRule(f, false, 0) == LateAnswer::OtherViewport);
        CHECK(LateRule(Piece(), true, kLateDraws) == LateAnswer::TooMany);
        CHECK(LateRefused(LateAnswer::TooMany) && !LateRefused(LateAnswer::Follow));
    }},
    {"a draw that leaves colours out: none and a mark is a mark, some cannot be laid on", [] {
        auto f = Piece(); f.colours = 0; CHECK(LateRule(f, true, 1) == LateAnswer::Mark); CHECK(LateRule(f, false, 0) == LateAnswer::Ordinary);
        f.blended = false; CHECK(LateRule(f, true, 1) == LateAnswer::Mark);
        f = Name(); f.colours = 0; CHECK(LateRule(f, true, 1) == LateAnswer::Ordinary);
        f = Piece(); f.colours = 5; CHECK(LateRule(f, true, 1) == LateAnswer::OtherBlend);
        CHECK(!LateRefused(LateAnswer::Mark));
    }},
    {"see-through draws that test the depth and write none keep their place over the piece", [] {
        auto f = Name(); f.stencil_test = false; f.depth_test = true; CHECK(LateRule(f, true, 1) == LateAnswer::Follow);
        f.dst = kBlendOne; CHECK(LateRule(f, true, 1) == LateAnswer::Follow);
        f.scene_depth = false; CHECK(LateRule(f, true, 1) == LateAnswer::DepthTested);
        CHECK(LateRefused(LateAnswer::DepthTested) && LateAnswerName(LateAnswer::DepthTested)[0] == 'd');
    }},
    {"an opaque draw that leaves no depth behind stays in the scene and covers the layer where it passes", [] {
        auto sky = Name(); sky.stencil_test = false; sky.blended = false; sky.depth_test = true; sky.depth_func = 4; // drawn last, at the far end
        CHECK(LateRule(sky, true, 1) == LateAnswer::Cover); CHECK(!LateRefused(LateAnswer::Cover)); CHECK(LateRule(sky, false, 0) == LateAnswer::Ordinary);
        auto flat = sky; flat.depth_test = false; CHECK(LateRule(flat, true, 1) == LateAnswer::Cover);
        flat.blended = true; flat.src = kBlendOne; flat.dst = kBlendZero; CHECK(LateRule(flat, true, 1) == LateAnswer::Cover); // the same by way of the blender
        auto f = sky; f.reads_scene = true; CHECK(LateRule(f, true, 1) == LateAnswer::ReadsScene);
        f = sky; f.colours = 5; CHECK(LateRule(f, true, 1) == LateAnswer::OtherBlend);
        f = sky; f.depth_func = kCompareEqual; CHECK(LateRule(f, true, 1) == LateAnswer::DepthTested);
        f = sky; f.scene_depth = false; CHECK(LateRule(f, true, 1) == LateAnswer::DepthTested);
        CHECK(LateRule(sky, true, kLateDraws) == LateAnswer::TooMany);
    }},
    {"a see-through draw that writes its depth goes into the layer; a test for the same depth cannot", [] {
        auto f = Name(); f.stencil_test = false; f.depth_test = f.depth_writes = true; f.depth_func = 4;
        CHECK(LateRule(f, true, 1) == LateAnswer::Follow); CHECK(LateRule(f, false, 0) == LateAnswer::Ordinary);
        f.dst = kBlendZero; CHECK(LateRule(f, true, 1) == LateAnswer::OtherBlend);
        f = Name(); f.depth_test = true; f.depth_func = kCompareEqual; CHECK(LateRule(f, true, 1) == LateAnswer::DepthTested);
        f = Piece(); f.scene_depth = false; CHECK(LateRule(f, false, 0) == LateAnswer::DepthTested);
    }},
    {"the layer waits for two whole frames and rests longer after each broken one", [] {
        LateWatch w;
        CHECK(!w.Open()); w.Frame(true); CHECK(!w.Open()); w.Frame(true); CHECK(w.Open());
        w.Broken(); const auto first = w.Rest(); CHECK(first > 0 && !w.Open());
        for (uint32_t i = 0; i < first; ++i) w.Frame(true);
        CHECK(!w.Open()); w.Frame(true); w.Frame(true); CHECK(w.Open());
        w.Broken(); CHECK(w.Rest() == first * 2);
    }},
    {"the averaged pictures stand evenly around the middle", [] {
        for (uint32_t n : {1u, 2u, 4u}) {
            float sx = 0, sy = 0;
            for (uint32_t i = 0; i < n; ++i) { float x, y; LateOffset(n, i, x, y); sx += x; sy += y; }
            CHECK(sx == 0.f && sy == 0.f);
        }
    }},
}); }
