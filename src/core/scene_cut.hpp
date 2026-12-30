// VARIANT: motion/cut-confirmed-by-places. CPU reference of the `cut_parts` and `cut_confirm` programs (host_dx12/j2/flow_shaders.hpp);
// kept in step by hand: same samples, same decision, same constants.
//
// The scene-change test (AMD's, run beside every engine) compares how often each brightness occurs in the two pictures, not where. A
// picture made of few brightnesses, a plain sky behind thin branches, has a few narrow peaks. The jitter alone moves those peaks from
// one brightness to the next, most of all where its cycle starts over, and a picture standing still was taken for a new scene once
// every cycle: DLSS forgot what it had gathered and the bare picture was shown until it had begun again (branches jumping by a pixel,
// four pictures in every 32, in our test game on 2026-12-29).
//
// So a scene change found that way has to be seen in the picture as well. It is cut into parts, and each part's mean brightness is
// compared. The jitter hardly changes a part's mean; another scene changes many of them. Only the test's yes is asked, never its no:
// nothing becomes a cut here.
#pragma once
#include <algorithm>
#include <cmath>

namespace na::motion::cut {

constexpr int kPartsX = 40, kPartsY = 24;
constexpr int kLanes = 8, kTaps = 4;     // per axis: lanes of a part, and samples of a lane
constexpr float kLeast = .02f;           // of full brightness, and
constexpr float kShare = .125f;          // of the lighter mean: a part that changed by more is another picture
constexpr int kOneIn = 4;                // one part in this many has to have changed

inline bool PartChanged(float now, float before)
{
    return std::fabs(now - before) > kLeast + kShare * (std::max)(now, before);
}
// `now(u, v)`, `before(u, v)`: the pictures' brightness, 0..1, at a place given as shares of the width and height.
template <class Now, class Before>
inline int ChangedParts(Now&& now, Before&& before)
{
    int changed = 0;
    constexpr int side = kLanes * kTaps;
    for (int py = 0; py < kPartsY; ++py)
        for (int px = 0; px < kPartsX; ++px) {
            float a = 0, b = 0;
            for (int y = 0; y < side; ++y)
                for (int x = 0; x < side; ++x) {
                    const float u = (float(px) + (float(x) + .5f) / float(side)) / float(kPartsX);
                    const float v = (float(py) + (float(y) + .5f) / float(side)) / float(kPartsY);
                    a += now(u, v);
                    b += before(u, v);
                }
            changed += PartChanged(a / float(side * side), b / float(side * side));
        }
    return changed;
}
inline bool Confirmed(int changed) { return changed * kOneIn >= kPartsX * kPartsY; }

} // namespace na::motion::cut
