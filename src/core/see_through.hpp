#pragma once
// VARIANT: fg/world-moves-behind-glass. How much of the world shows through an interface pixel, from the two pictures
// there are of it: with the interface (`drawn`) and without (`below`).
//
// An interface laid over the world leaves drawn = a * F + (1 - a) * below. Over a few pixels F is nearly one colour, so
// the world's own detail comes back in `drawn` weakened by 1 - a: that is the slope of drawn against below. A generated
// picture has another world below (`moved`), and what the player should see there is drawn + (1 - a) * (moved - below).
// A letter's edge has detail of its own, which does not follow the world's: the fit is poor. There, and where the world
// has no detail to go by, only a pixel that hardly changed counts as see-through; every other is solid.
//
// fg/hud_paste.cpp and fg/hud_move.cpp run this as HLSL (kSeeThroughHlsl below, the same numbers in the same order).
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace na::see_through {

constexpr int kReach = 2;             // a 5x5 neighbourhood
constexpr float kFaint = 0.03f, kStrong = 0.12f; // without proof: a change (display terms) that is hardly there; one that is solid
constexpr float kFlat = 0.00004f;     // variance of a world without detail: nothing to see moving, and nothing to prove by
constexpr float kOwnFrom = 0.10f, kOwnTo = 0.40f; // the interface's own detail against the world's: the slope holds; it does not

inline float Smooth(float a, float b, float x)
{
    const float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

// `drawn`, `below`: n brightnesses in display terms, around the pixel. `change`: the largest channel's change at it.
inline float Share(const float* drawn, const float* below, int n, float change)
{
    float sd = 0, sb = 0, dd = 0, bb = 0, db = 0;
    for (int i = 0; i < n; ++i) {
        sd += drawn[i]; sb += below[i];
        dd += drawn[i] * drawn[i]; bb += below[i] * below[i]; db += drawn[i] * below[i];
    }
    const float k = 1.f / float(n);
    const float vd = std::max(dd * k - sd * k * sd * k, 0.f), vb = std::max(bb * k - sb * k * sb * k, 0.f), c = db * k - sd * k * sb * k;
    const float unproven = 1.f - Smooth(kFaint, kStrong, change);
    if (vb <= kFlat) return unproven;
    const float slope = std::clamp(c / vb, 0.f, 1.f), sure = 1.f - Smooth(kOwnFrom, kOwnTo, (vd - c * c / vb) / vb);
    return unproven + (slope - unproven) * sure;
}

// `NA_DRAWN(p)`, `NA_BELOW(p)`: float3 as stored, clamped inside the picture by the caller; display() as the passes have it.
inline constexpr char kSeeThroughHlsl[] = R"(
float see_through(int2 p, int2 size, float change)
{
    float sd = 0, sb = 0, dd = 0, bb = 0, db = 0;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x) {
            const int2 q = clamp(p + int2(x, y), int2(0, 0), size - 1);
            const float d = dot(display(NA_DRAWN(q)), float3(0.299, 0.587, 0.114)), b = dot(display(NA_BELOW(q)), float3(0.299, 0.587, 0.114));
            sd += d; sb += b; dd += d * d; bb += b * b; db += d * b;
        }
    const float k = 1.0 / 25.0;
    const float vd = max(dd * k - sd * k * sd * k, 0.0), vb = max(bb * k - sb * k * sb * k, 0.0), c = db * k - sd * k * sb * k;
    const float unproven = 1.0 - smoothstep(0.03, 0.12, change);
    if (vb <= 0.00004) return unproven;
    return lerp(unproven, saturate(c / vb), 1.0 - smoothstep(0.10, 0.40, (vd - c * c / vb) / vb));
}
// The interface at p over the world as the generated picture has it.
float3 laid_over(int2 p, int2 size, float3 moved)
{
    const float3 drawn = NA_DRAWN(p), below = NA_BELOW(p);
    const float3 d = abs(display(drawn) - display(below));
    return max(drawn + see_through(p, size, max(d.r, max(d.g, d.b))) * (moved - below), 0.0);
}
)";

} // namespace na::see_through
