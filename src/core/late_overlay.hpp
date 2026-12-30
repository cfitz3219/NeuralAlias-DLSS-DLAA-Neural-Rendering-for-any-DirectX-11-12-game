#pragma once
// VARIANT: overlays/drawn-after-dlss. Pieces a game lays over its finished scene (route arrows, selections, trails) slide
// over ground that stands still. One pixel can only be given one motion, so DLSS tears them. Here such pieces are kept out
// of what DLSS is given: they are drawn into a layer of their own, and that layer is laid over DLSS's result.
//
// Which draws: no depth test, blended "over" or added, and a stencil test that also marks what passes (each pixel is painted
// once). After the first of them, every later draw laid over the same picture goes into the layer too, in order: "over" can
// be grouped freely, and adding is "over" that covers nothing, so the picture is the same as if all had been laid on one by
// one. That holds for see-through draws that test the depth (smoke, glass, water): they go into the layer with their test,
// and depth they write counts in the layer as in the scene. An opaque draw stays in the scene and hides the layer: one
// that writes its depth where it came nearer, one that writes none (a sky drawn last, a flat backdrop) wherever it passes,
// which is found by issuing it once more into the layer with a blend that takes away what is there.
// The numbers of blend factors, operations and comparisons are the same in D3D11 and D3D12.
#include <cstdint>

namespace neural_alias {

enum class LateAnswer : uint8_t {
    Ordinary,       // not such a draw: it stays in the scene
    Take,           // a piece that marks: into the layer
    Follow,         // laid over after such a piece: into the layer too
    Mark,           // paints nothing and marks the stencil after such a piece: the layer gets the mark as well
    Cover,          // opaque and leaves no depth behind, after such a piece: it stays in the scene and clears the layer where it passes
    // From here on: such a draw, or one laid over after one, that cannot go into the layer.
    SeveralTargets, OtherViewport, WritesElsewhere, OtherBlend, ReadsScene, TooMany, Indirect,
    DepthTested,    // its depth test cannot be repeated in the layer, or nothing would tell that it lies over the piece
    Count
};
inline const char* LateAnswerName(LateAnswer a)
{
    static constexpr const char* names[] = {"ordinary", "taken", "followed", "marked", "covered", "several_targets", "other_viewport", "writes_elsewhere",
        "other_blend", "reads_scene", "too_many", "indirect", "depth_tested"};
    return a < LateAnswer::Count ? names[unsigned(a)] : "?";
}
inline bool LateRefused(LateAnswer a) { return a > LateAnswer::Cover; }

struct LateFacts {
    bool scene_colour = false, before_handover = false, depth_test = false, depth_writes = false;
    bool scene_depth = true;                                // the depth and stencil it tests are the scene's
    uint8_t depth_func = 0;                                 // 1 never .. 8 always
    bool one_target = false, scene_viewport = false, writes_elsewhere = false, reads_scene = false, indirect = false;
    bool blended = false;
    uint8_t src = 0, dst = 0, op = 0;                       // first target's colour blend
    uint8_t colours = 7;                                    // of red, green and blue, those it writes (one bit each)
    bool stencil_test = false, stencil_marks = false;       // marks: a passing pixel changes the stencil
    uint8_t stencil_func = 0;                               // 1 never .. 8 always
};

constexpr uint32_t kLateDraws = 512;                        // pieces and followers in one frame: about 1.2 ms of the processor on DX11, 2.6 on DX12 (measured 2026-12-28)
constexpr uint8_t kBlendZero = 1, kBlendOne = 2, kBlendSrcAlpha = 5, kBlendInvSrcAlpha = 6, kBlendOpAdd = 1, kCompareEqual = 3, kCompareAlways = 8;

// Whether what is under a draw shows through it. Replacing what is there by way of the blender is as opaque as no blending.
inline bool LateSeeThrough(bool blended, uint8_t src, uint8_t dst, uint8_t op) { return blended && !(src == kBlendOne && dst == kBlendZero && op == kBlendOpAdd); }

// `open`: a piece was taken in this frame already.
inline LateAnswer LateRule(const LateFacts& f, bool open, uint32_t taken)
{
    if (!f.scene_colour || !f.before_handover || (f.depth_test && !open)) return LateAnswer::Ordinary;
    const bool blended = LateSeeThrough(f.blended, f.src, f.dst, f.op);
    if (f.depth_test && f.depth_writes && !(blended && f.colours)) return LateAnswer::Ordinary;
    const bool over = blended && (f.src == kBlendSrcAlpha || f.src == kBlendOne) && (f.dst == kBlendInvSrcAlpha || f.dst == kBlendOne) && f.op == kBlendOpAdd;
    if (!f.colours && !(open && f.stencil_test && f.stencil_marks)) return LateAnswer::Ordinary;
    const bool piece = blended && f.colours && !f.depth_test && f.stencil_test && f.stencil_marks && f.stencil_func != kCompareAlways;
    if (!open && !piece) return LateAnswer::Ordinary;
    if (f.indirect) return LateAnswer::Indirect;
    if (!f.one_target) return LateAnswer::SeveralTargets;
    if (f.writes_elsewhere) return LateAnswer::WritesElsewhere;
    if (!f.scene_viewport) return LateAnswer::OtherViewport;
    // Equal to a depth drawn before: the layer has no shift, the scene has one, and hardly a pixel would be equal.
    if (((f.depth_test || f.stencil_test) && !f.scene_depth) || (f.depth_test && f.depth_func == kCompareEqual)) return LateAnswer::DepthTested;
    if (taken >= kLateDraws) return LateAnswer::TooMany;
    if (!f.colours) return LateAnswer::Mark;
    if (f.colours != 7 || (blended && !over)) return LateAnswer::OtherBlend;
    if (f.reads_scene) return LateAnswer::ReadsScene;
    if (!blended) return LateAnswer::Cover;
    return piece ? LateAnswer::Take : LateAnswer::Follow;
}

// When the layer is used. A frame whose pieces were taken must also reach the hand-over, or they would be missing from it:
// two such frames in a row are asked for first, and a frame that did not keep to it stops the layer for a while, twice as
// long each time (a game that never keeps to it is asked about once an hour at the end).
class LateWatch {
public:
    bool Open() const { return good_ >= kGood && !rest_; }
    void Frame(bool handed_over)
    {
        if (rest_) { --rest_; good_ = 0; return; }
        good_ = handed_over ? (good_ < 1000000 ? good_ + 1 : good_) : 0;
        if (good_ == 36000) next_ = kRest; // long quiet: forgiven
    }
    void Broken() { rest_ = next_; next_ = next_ >= kMost / 2 ? kMost : next_ * 2; good_ = 0; }
    uint32_t Rest() const { return rest_; }
    void Reset() { *this = LateWatch{}; }
private:
    static constexpr uint32_t kGood = 2, kRest = 120, kMost = 216000;
    uint32_t good_ = 0, rest_ = 0, next_ = kRest;
};

// Places of the pictures the layer is averaged from, in pixels around the middle. n = 1, 2 or 4.
inline void LateOffset(uint32_t n, uint32_t i, float& x, float& y)
{
    constexpr float two[2][2] = {{-.25f, -.25f}, {.25f, .25f}};
    constexpr float four[4][2] = {{-.125f, -.375f}, {.375f, -.125f}, {-.375f, .125f}, {.125f, .375f}};
    x = n == 4 ? four[i & 3][0] : n == 2 ? two[i & 1][0] : 0.f;
    y = n == 4 ? four[i & 3][1] : n == 2 ? two[i & 1][1] : 0.f;
}

} // namespace neural_alias
