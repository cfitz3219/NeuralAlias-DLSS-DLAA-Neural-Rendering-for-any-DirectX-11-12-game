// When DLSS keeps its history over a gap: the rule both DirectX routes ask (diagnostics::ContinuousScene).
// A short gap in the same scene keeps it: a restart on every skipped frame would be seen as shimmer.
#include "test_support.hpp"
#include "core/frame_history.hpp"
using namespace diagnostics;
int main() { return test::run({
    {"retain history only for matching inputs within the gap limit", [] {
        CHECK(ContinuousScene(8, 9, true) && ContinuousScene(8, 12, true));
        CHECK(!ContinuousScene(8, 13, true) && !ContinuousScene(8, 9, false));
        CHECK(!ContinuousScene(0, 1, true) && !ContinuousScene(8, 8, true) && !ContinuousScene(8, 7, true));
    }},
    {"both routes ask for a longer limit while the same scene stays selected", [] {
        CHECK(ContinuousScene(100, 132, true, kSameSceneGap) && !ContinuousScene(100, 133, true, kSameSceneGap));
        CHECK(!ContinuousScene(100, 101, false, kSameSceneGap));
    }},
}); }
