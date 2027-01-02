#include "core/picture_handover.hpp"
#include "test_support.hpp"

using namespace na::handover;
using na::referee::RestartWhy;

namespace {
struct Place { const int* list = nullptr; uint64_t order = 0; };
}

int main() { return test::run({
    {"the pictures on both sides of a skipped one are not taken for neighbours", [] {
        CHECK(GoesOn(kNoPicture, 7) && GoesOn(7, 7) && GoesOn(7, 8));
        CHECK(!GoesOn(7, 9)); // one was skipped at a level switch
        CHECK(!GoesOn(7, 3)); // the count began again
    }},
    {"the first picture of a new history is shown as the game drew it", [] {
        CHECK(ShowsGenerated(false, false, true, false));
        CHECK(!ShowsGenerated(true, false, false, false) && !ShowsGenerated(false, true, false, false) && !ShowsGenerated(false, false, true, true));
        CHECK(ShowsGenerated(false, false, false, true)); // a camera that is not there says nothing
    }},
    {"a camera's jump ends the history once, and one that keeps jumping is not listened to", [] {
        CameraJumps cuts;
        int counted = 0;
        for (int i = 0; i < 100; ++i) counted += cuts.Counts(1000 + i * 1500ull, i * 90ull); // a film: a cut every 1.5 s
        CHECK(counted == 100);
        CameraJumps map;
        counted = 0;
        for (int i = 0; i < 600; ++i) counted += map.Counts(1000 + i * 167ull, i * 10ull); // a map being panned: six a second
        CHECK(counted == 1);
        CHECK(map.Counts(1000 + 599 * 167ull + CameraJumps::kQuietMs, 6100)); // quiet again
        CameraJumps glance; // another view for one picture: both cuts count, and nothing after them until it is quiet
        CHECK(glance.Counts(1000, 50) && glance.Counts(1016, 51) && !glance.Counts(1032, 52) && !glance.Counts(1048, 53));
        CameraJumps every; // a camera that jumps on every picture costs two pictures, not all of them
        counted = 0;
        for (int i = 0; i < 600; ++i) counted += every.Counts(1000 + i * 16ull, i);
        CHECK(counted == 2);
        CHECK(CameraJumpSpeaks(true, false, false) && !CameraJumpSpeaks(true, true, false) && !CameraJumpSpeaks(true, false, true) && !CameraJumpSpeaks(false, false, false));
    }},
    {"lists a game throws away never use up the places for the ones it submits", [] {
        Place places[4];
        int lists[40]{};
        bool forgets = false;
        uint64_t order = 0;
        for (int i = 0; i < 40; ++i) { // recorded, never submitted
            Place* p = PlaceFor(places, &lists[i], forgets);
            CHECK(p != nullptr);
            if (!p) return;
            CHECK(forgets == (i >= 4) && (i < 4 || p->list == &lists[i - 4])); // the oldest goes
            *p = {&lists[i], ++order};
        }
        Place* again = PlaceFor(places, &lists[38], forgets);
        CHECK(!forgets && again && again->list == &lists[38]); // recorded once more: its own place
        places[1] = {};
        CHECK(PlaceFor(places, &lists[0], forgets) == &places[1] && !forgets);
    }},
    {"a picture is enlarged with its own depth and motion when the next one was recorded first", [] {
        // Picture 10 is shown (the counter says 11); 11's inputs have arrived already.
        CHECK(InputsOf(11, true, 10, false, 0, 0) == Inputs::Newest);
        CHECK(InputsOf(11, true, 11, true, 10, 10) == Inputs::Before);
        CHECK(InputsOf(11, true, 11, true, 10, 11) == Inputs::TooLate); // 11's list runs already and has written over them
        CHECK(InputsOf(11, true, 11, true, 8, 10) == Inputs::None && InputsOf(11, false, 10, false, 10, 10) == Inputs::None);
    }},
    {"the draw replay takes the draws of the picture asked for, not of the newest", [] {
        CHECK(DrawsOf(10, 11) == 10 && DrawsOf(0, 11) == 11 && DrawsOf(10, 0) == 0);
    }},
    {"the draw replay starts over at a cut the pictures show and at a pair's first picture", [] {
        CHECK(!ReplayStartsOver(false, false, false) && ReplayStartsOver(true, false, false));
        CHECK(ReplayStartsOver(false, true, false) && ReplayStartsOver(false, false, true));
    }},
    {"a refused picture does not cost the next one its camera", [] {
        CHECK(!ComesBack(20, 20, 20)); // delivered: goes on from there
        CHECK(ComesBack(21, 20, 20));  // 21 read its camera and was refused
        CHECK(!ComesBack(21, 20, 18) && !ComesBack(1, 0, 0)); // nothing kept of the last delivered one
    }},
    {"a restart in the smaller window has its reason", [] {
        CHECK(WhyOf({}) == RestartWhy::Feature); // DLSS did it by itself
        CHECK(WhyOf({true, true, RestartWhy::SceneCut, true, true, true}) == RestartWhy::SceneCut); // it came with the inputs
        CHECK(WhyOf({true, true, RestartWhy::Unsaid}) == RestartWhy::Feature); // never "not said"
        CHECK(WhyOf({true, false, RestartWhy::SceneCut, true}) == RestartWhy::Feature);
        CHECK(WhyOf({true, false, RestartWhy::Unsaid, false, true, true}) == RestartWhy::Size);
        CHECK(WhyOf({true, false, RestartWhy::Unsaid, false, false, true}) == RestartWhy::Gap);
        CHECK(WhyOf({true}) == RestartWhy::JitterChange);
    }},
    {"a game that waits on the screen's queue without setting its length gets room for generated pictures", [] {
        CHECK(QueueLength(0, 1, true, 1, 0) == 2 && QueueLength(0, 0, true, 2, 0) == 3);
        CHECK(QueueLength(0, 1, false, 1, 0) == 0); // it does not wait on it: left alone
        CHECK(QueueLength(0, 1, true, 0, 0) == 0);  // nothing generated
        CHECK(QueueLength(2, 0, true, 1, 0) == 3 && QueueLength(16, 0, true, 2, 0) == 16);
        CHECK(QueueLength(2, 0, true, 0, 3) == 0);  // never lowered
    }},
    {"the time held for the screen stays in the interval the generated pictures are spaced across", [] {
        NEAR(OwnWait(5.f, 0.f), 5.f, 1e-6);
        NEAR(OwnWait(5.f, 3.f), 2.f, 1e-6);
        NEAR(OwnWait(3.f, 3.1f), 0.f, 1e-6);
    }},
}); }
