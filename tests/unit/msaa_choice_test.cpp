// The player's MSAA choice for a game (overlay/msaa_notice.hpp): a first try that brings no picture ends, a choice that
// worked and was saved is never taken away by a pause.
#include "check.hpp"
#include "host_dx12/overlay/msaa_notice.hpp"

using namespace na::overlay::msaa;

namespace {
struct Play {
    Guide guide;
    uint64_t now = 1000;
    bool saved = false, trial = false;
    int stops = 0, toasts = 0;
    bool loading = false; // DLSS is still loading beside the game
    void Run(uint64_t ms, bool delivered, bool restored = false, uint32_t samples = 4)
    {
        for (const uint64_t end = now + ms; now < end; now += 100) {
            const bool shown = guide.Toast(now) && guide.stage == Stage::Restored;
            const auto c = guide.Observe({now, samples, true, saved || trial, trial, true, restored, delivered, delivered, loading});
            if (c == Change::Remember) { saved = true; trial = false; }
            if (c == Change::Stop) { saved = trial = false; ++stops; }
            toasts += !shown && guide.Toast(now) && guide.stage == Stage::Restored;
        }
    }
};
} // namespace

int main()
{
    {
        Play p;
        p.trial = true;
        p.Run(12000, false);
        NA_CHECK("a first try without a picture ends", !p.trial && !p.saved && p.stops == 1);
        NA_CHECK("and nothing is saved from it", !p.saved);
    }
    {
        Play p;
        p.trial = p.loading = true;
        p.Run(15000, false); // NVIDIA loads a model with none of the driver's shaders saved
        NA_CHECK("a first try does not end while DLSS is still loading", p.trial && p.stops == 0 && p.toasts == 0);
        p.loading = false;
        p.Run(3000, true);
        NA_CHECK("and is saved with the first pictures after it", p.saved && !p.trial);
        Play q;
        q.trial = q.loading = true;
        q.Run(15000, false);
        q.loading = false;
        q.Run(12000, false);
        NA_CHECK("loaded and still no picture: the try ends as before", !q.trial && !q.saved && q.stops == 1);
    }
    {
        Play p;
        p.trial = true;
        p.Run(3000, true);
        NA_CHECK("a try that delivers is saved", p.saved && !p.trial);
        p.Run(60000, false); // a long loading screen, or DLSS starting again
        NA_CHECK("a minute without a picture does not delete the saved choice", p.saved && p.stops == 0);
        NA_CHECK("the player is told once, not all the time", p.toasts == 1 && !p.guide.Toast(p.now));
        p.Run(3000, true);
        NA_CHECK("it is active again with the next pictures", p.saved && p.guide.stage == Stage::Active);
        p.Run(5000, false, true);
        NA_CHECK("the guard giving the game its MSAA back does not delete it either", p.saved && p.stops == 0);
    }
    return na::test::summary("msaa_choice");
}
