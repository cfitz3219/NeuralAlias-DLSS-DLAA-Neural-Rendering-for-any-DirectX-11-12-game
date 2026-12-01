// Pictures the glass menu draws that are made by the program instead of shipped as files.
// "na-dot" is a smooth-edged white disc (slider thumb, switch knob).
// "na-soft" is one soft-edged white rounded square. The menu stretches it as a nine-patch and
// tints it: black for the shadow under a panel, sage for the glow under the level highlight.
// Premultiplied RGBA, the form RmlUi's renderers take.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace na::glass {

constexpr int kSoftSize = 160;      // whole image, px
constexpr int kSoftInner = 72;      // the nine-patch's inner sprite starts this far in
constexpr float kSoftReach = 40.0f; // the fall-off outside the solid shape
constexpr float kSoftRadius = 32.0f; // corner radius of the solid shape

// Coverage of a rounded square with a Gaussian-like fall-off outside it, 0..1.
inline float SoftCoverage(float x, float y)
{
    const float half = kSoftSize * 0.5f;
    const float box = half - kSoftReach; // half-size of the solid rounded square
    const float qx = std::fabs(x - half) - (box - kSoftRadius);
    const float qy = std::fabs(y - half) - (box - kSoftRadius);
    const float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    const float inside = (qx > qy ? qx : qy) < 0 ? (qx > qy ? qx : qy) : 0;
    const float d = std::sqrt(ox * ox + oy * oy) + inside - kSoftRadius; // signed distance to the edge
    if (d <= 0) return 1.0f;
    if (d >= kSoftReach) return 0.0f;
    const float t = 1.0f - d / kSoftReach;
    return t * t * std::sqrt(t); // a long soft tail that reaches exactly zero
}

constexpr int kDotSize = 64; // "na-dot": a smooth-edged white disc, for round knobs

// Returns false for a name this file does not make.
inline bool GenerateImage(const char* name, std::vector<uint8_t>& rgba, int& width, int& height)
{
    if (!name) return false;
    const bool soft = std::strstr(name, "na-soft") != nullptr;
    const bool dot = std::strstr(name, "na-dot") != nullptr;
    if (!soft && !dot) return false;
    const int size = soft ? kSoftSize : kDotSize;
    width = height = size;
    rgba.resize(static_cast<size_t>(size) * size * 4);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            float a;
            if (soft) {
                a = SoftCoverage(x + 0.5f, y + 0.5f);
            } else {
                // Coverage falls from 1 to 0 across two texels at the rim, so the disc's edge is smooth
                // at any size it is drawn (a shape cut from triangles has a stair-stepped edge).
                const float half = size * 0.5f, dx = x + 0.5f - half, dy = y + 0.5f - half;
                const float d = (half - 1.0f) - std::sqrt(dx * dx + dy * dy); // texels inside the rim
                a = d >= 1.0f ? 1.0f : d <= -1.0f ? 0.0f : 0.5f + 0.5f * d;
            }
            const uint8_t v = static_cast<uint8_t>(a * 255.0f + 0.5f);
            uint8_t* p = &rgba[(static_cast<size_t>(y) * size + x) * 4];
            p[0] = p[1] = p[2] = p[3] = v; // white, premultiplied
        }
    return true;
}

} // namespace na::glass
