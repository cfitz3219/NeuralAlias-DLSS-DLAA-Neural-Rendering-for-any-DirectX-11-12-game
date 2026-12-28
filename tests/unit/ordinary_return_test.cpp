// Where DirectX 11 hands the scene to DLSS (native11/ordinary_return.hpp): before the game's first read of its finished
// picture, at every level, so that a glow made from that picture is made from DLSS's. The reader proven on the screen
// stands in only while that point is gone.
#include "check.hpp"
#include "host_dx12/native11/ordinary_return.hpp"

using na::native11::OrdinaryReturn;
using na::native11::WantsScaledReader;
using Step = OrdinaryReturn::Step;

namespace {

constexpr uint32_t kScene = 900;

// Frames with a reader holding, the ordinary point coming by after `reached` draws. How many until it takes over (0: never).
uint32_t FramesToReturn(OrdinaryReturn& r, uint32_t reached, uint32_t most, uint32_t scene = kScene)
{
    for (uint32_t i = 1; i <= most; ++i) {
        if (reached) r.Reached(reached);
        if (r.EndFrame(scene, true, false) == Step::ToOrdinary) return i;
    }
    return 0;
}

} // namespace

int main()
{
    NA_CHECK("Quality and Performance do not look for another place to hand over while the world is not drawn small",
             !WantsScaledReader(true, 1, false) && !WantsScaledReader(true, 2, false));
    NA_CHECK("the world drawn small still gets the reader it needs", WantsScaledReader(true, 2, true));
    NA_CHECK("DLAA, and NeuralAlias switched off, never look for it",
             !WantsScaledReader(true, 0, true) && !WantsScaledReader(false, 2, true));

    {
        OrdinaryReturn r;
        NA_CHECK("a game whose first read is back gets its hand-over back there",
                 FramesToReturn(r, kScene, 100) == OrdinaryReturn::kRun);
        bool stayed = true;
        for (int i = 0; i < 10000; ++i) stayed = stayed && r.EndFrame(kScene, false, true) == Step::Stay;
        NA_CHECK("and keeps it there while it delivers", stayed && !r.OnTrial());
        NA_CHECK("after the trial a missed frame no longer calls the old reader back",
                 r.EndFrame(kScene, false, false) == Step::Stay && r.EndFrame(kScene, false, false) == Step::Stay);
    }
    {
        OrdinaryReturn r;
        NA_CHECK("a read in the middle of the scene never takes the hand-over", FramesToReturn(r, kScene - 1, 5000) == 0);
        NA_CHECK("a game that never reads its picture there keeps the proven reader", FramesToReturn(r, 0, 5000) == 0);
    }
    {
        OrdinaryReturn r;
        bool back = false;
        for (uint32_t i = 0; i < 5000; ++i) { // every tenth frame the scene goes on after the read
            r.Reached(i % 10 ? kScene : kScene - 3);
            back = back || r.EndFrame(kScene, true, false) == Step::ToOrdinary;
        }
        NA_CHECK("a point that is too early now and then does not take the hand-over", !back);
    }
    {
        OrdinaryReturn r;
        for (uint32_t i = 0; i + 1 < OrdinaryReturn::kRun; ++i) { r.Reached(kScene); r.EndFrame(kScene, true, false); }
        const bool idle = r.EndFrame(0, true, false) == Step::Stay;
        r.Reached(kScene);
        NA_CHECK("a frame without a scene neither counts nor starts the run again",
                 idle && r.EndFrame(kScene, true, false) == Step::ToOrdinary);
    }
    {
        OrdinaryReturn r;
        FramesToReturn(r, kScene, 100);
        const bool one = r.EndFrame(kScene, false, false) == Step::Stay;
        NA_CHECK("a point that comes by but does not deliver gives the reader back after two frames",
                 one && r.EndFrame(kScene, false, false) == Step::BackToReader);
        uint32_t swaps = 1, last = FramesToReturn(r, kScene, 100000);
        NA_CHECK("and has to show itself longer the next time", last == 2 * OrdinaryReturn::kRun);
        for (uint32_t frame = 0; frame < 100000;) {
            r.EndFrame(kScene, false, false);
            r.EndFrame(kScene, false, false);
            frame += 2 + FramesToReturn(r, kScene, 100000);
            ++swaps;
        }
        NA_CHECK("so the two do not take turns (under 40 changes in 100,000 frames)", swaps < 40);
        NA_CHECK("the wait has an end", r.Needed() == OrdinaryReturn::kLongestRun);
    }
    return na::test::summary("ordinary_return");
}
