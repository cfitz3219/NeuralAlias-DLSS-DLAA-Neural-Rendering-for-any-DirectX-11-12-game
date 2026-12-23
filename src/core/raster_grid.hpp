#pragma once

#include <cstdint>

// VARIANT: jitter/mixed-grids-delivered
// The grid one frame's scene was drawn on: the jitter offset its viewports carried and the border they were widened
// by. Most frames have one grid. Some do not: a list recorded across a Present keeps the earlier offset, a list the
// game submits again keeps the one it was recorded with, and an inset view keeps its own viewport.
// Such a frame is still handed over, told the grid most of the scene used. What cannot be trusted there is the
// camera's motion, so the pictures measure it. Both DirectX routes use this rule.
namespace neural_alias {

// Whether the camera's motion for this frame would carry an offset the scene did not make.
// Two offsets in one frame: always. Two borders: only when the border told moved since the last frame handed over.
// A border kept from frame to frame scales both frames alike and leaves no motion of its own.
constexpr bool CameraGridUnsure(bool offsets_differ, bool borders_differ, float border, float previous_border)
{
    return offsets_differ || (borders_differ && border != previous_border);
}

// One frame's scene draws in submission order.
struct SceneGrid {
    struct Part {
        uint64_t sample = 0;
        float border = 0.f;
        uint64_t vertices = 0;
    };
    static constexpr uint32_t kParts = 4;
    static constexpr uint64_t kIndirectVertices = 1024; // an indirect draw's count stays on the card: taken as one mesh
    Part parts[kParts]{};
    uint32_t count = 0, main = 0;
    bool offsets_differ = false, borders_differ = false;

    void Add(uint64_t sample, float border, uint64_t vertices)
    {
        uint32_t i = 0;
        while (i < count && (parts[i].sample != sample || parts[i].border != border)) ++i;
        if (i == count) {
            if (count) {
                offsets_differ |= parts[0].sample != sample;
                borders_differ |= parts[0].border != border;
            }
            if (count == kParts) return; // still mixed; the four grids met first decide which is told
            parts[count++] = {sample, border, 0};
        }
        parts[i].vertices += vertices ? vertices : kIndirectVertices;
        if (parts[i].vertices > parts[main].vertices) main = i;
    }
    bool Seen() const { return count != 0; }
    bool Mixed() const { return offsets_differ || borders_differ; }
    // The offset most of the scene's geometry was drawn with, and the widest border it had: only a viewport that
    // covers the whole picture is widened, so an inset view never speaks for the scene.
    uint64_t Sample() const { return parts[main].sample; }
    float Border() const
    {
        float widest = 0.f;
        for (uint32_t i = 0; i < count; ++i)
            if (parts[i].sample == parts[main].sample && parts[i].border > widest) widest = parts[i].border;
        return widest;
    }
};

} // namespace neural_alias
