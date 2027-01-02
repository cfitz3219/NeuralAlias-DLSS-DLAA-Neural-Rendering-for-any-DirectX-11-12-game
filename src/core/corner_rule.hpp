#pragma once
// Drawing fewer pixels without telling the game. The game keeps its full-size pictures; before the DLSS hand-over
// the viewport is made smaller, so the world fills only a corner of those same pictures. Nothing is made anew and a
// change of level is a change of one number.
//
// A shader must then find what the game wrote in the corner. The rule that makes this work for any shader: INSIDE the
// shader every pixel number keeps its FULL-size meaning, and only the moment of reading is moved into the corner:
//  - the pixel's own position is divided by the scale, so a position times the game's own "one over the screen size",
//    a tile number or an inverse projection come out right with the game's constants left alone;
//  - a texel read at p is read at floor((p + 0.5) * scale), a 0..1 position is multiplied by the scale and held
//    inside the corner;
//  - what is not held in a corner (materials, shadows, noise, tables) is read as before.
// One exception, "near": a shader that looks at its own pixel's direct neighbours (edge finding, a normal made from
// depth, a small blur) means the next pixel there is, not the next full-size one, which is often the same pixel again.
// Within two texels of the pixel's own place the distance is therefore kept in drawn pixels.
// And one help, "turns": at half size a drawn pixel stands for two full ones, so its full-size number would be odd for
// every pixel, and a fade or a noise made from odd and even pixels would see only one of the two. Where a shader makes
// its position a whole number, or multiplies it by a number of its own (a pattern, never the screen's size), the drawn
// pixels therefore take turns in standing for the first and the second.
// Where nothing but the last few bits of such a whole number is ever used (a fade or a noise that repeats every 2, 4, 8
// pixels) it is a pattern for certain, and the shader gets the number of the drawn pixel: every step of the pattern
// comes up as often as it should, at every scale.
//
// Here is what both rewriters are told (core/corner_dxbc.hpp for DX11's shaders and older DX12 ones,
// core/corner_dxil.hpp for DX12's newer ones). Pure logic, no graphics calls.
#include <cmath>
#include <cstdint>
#include <vector>

namespace na::corner {

// A picture the shader reads whose content is held in its corner.
struct Read {
    uint32_t space = 0, slot = 0;     // t<slot>, space<space>
    uint32_t width = 0, height = 0;   // the picture's own (full) size
    float sx = 1.0f, sy = 1.0f;       // which part of it is filled
    uint32_t near_x = 0, near_y = 0;  // how many of its texels lie across one pixel of the target (1, 2, 4); 0: no near rule
};

// What one drawing needs of its shader.
struct Plan {
    float sx = 1.0f, sy = 1.0f;       // the target's own scale; 1 when the drawing fills its target (or is a compute pass)
    std::vector<Read> reads;
    const Read* Find(uint32_t space, uint32_t slot) const
    {
        for (const Read& r : reads) if (r.space == space && r.slot == slot) return &r;
        return nullptr;
    }
    bool Empty() const { return sx == 1.0f && sy == 1.0f && reads.empty(); }
};

enum class Result : uint8_t {
    Changed,    // *out holds the shader for this plan
    Unchanged,  // the shader needs no change for this plan
    Unknown,    // not a compiled shader this reader understands
    Dynamic,    // it picks a picture while running, or reads the position in a way that cannot be followed
};

// An edge of a shrunken viewport. A product that misses a whole pixel by a hair (967.99994) costs a whole row on some
// cards, so it is put onto that pixel.
inline float Edge(float full, float scale)
{
    const float at = full * scale, whole = std::floor(at + 0.5f);
    return std::fabs(at - whole) < 1.0f / 256.0f ? whole : at;
}
// Texels of a side that are drawn for certain: a last pixel that is only partly inside does not count, because cards
// do not agree on it.
inline int32_t Filled(uint32_t side, float scale) { return static_cast<int32_t>(Edge(static_cast<float>(side), scale)); }
// The largest texel number (and a half, before it is made whole) and the largest 0..1 position whose read stays inside
// the corner. `offset`: texels the instruction itself adds afterwards.
inline float LastTexel(uint32_t side, float scale, int offset)
{
    return static_cast<float>(Filled(side, scale) - (offset > 0 ? offset : 0)) - 0.5f;
}
inline float LastPlace(uint32_t side, float scale, int offset)
{
    return LastTexel(side, scale, offset) / static_cast<float>(side);
}

constexpr float kTurns = 0.6f;     // scales below this take turns
constexpr float kNear = 2.0f;      // texels within which neighbours are drawn pixels
constexpr float kNearLoad = 2.5f;  // the same, between whole texels
constexpr float kFar = 8.0f;       // texels by which a 0..1 read is back at the plain rule
// Between the two the help fades: saturate(distance squared * kFadeScale + kFadeAdd).
constexpr float kFadeScale = -1.0f / (kFar * kFar - kNear * kNear), kFadeAdd = -kFar * kFar * kFadeScale;

} // namespace na::corner
