#pragma once
#include <cstdint>

namespace na::native11 {
struct PresentationWindow {
    uint64_t area = 0;
    bool visible = false;
    bool foreground = false;
};

// Different devices can present concurrently. Prefer a visible game over a
// probe, retain the owner on ties, and allow a replacement after a quiet gap.
inline bool PreferPresentation(PresentationWindow active, PresentationWindow next, uint64_t quiet_ms)
{
    if (quiet_ms >= 2000) return true;
    if (next.visible != active.visible) return next.visible;
    if (next.foreground != active.foreground) return next.foreground;
    return next.area > active.area + active.area / 4;
}
}
