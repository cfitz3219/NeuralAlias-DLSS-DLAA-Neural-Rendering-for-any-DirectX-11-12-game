// VARIANT: dlss/see-through-mask
// The see-through mask: which pixels of the scene the game painted over with something see-through
// (smoke, fire, sparks, glass, water), told to DLSS as its "trust this frame's colour" input and to
// FSR 3.1 as its reactive input (both read EvalDesc::bias_current_color).
//
// Why: such draws test the depth but do not write it, so the motion DLSS is given at those pixels is
// the wall's behind them. A puff that drifts is then blended with the wall's own history and leaves a
// trail. The game says which draws these are (their blend state), which a tool that only sees the
// finished screen cannot know.
//
// How: the scene colour is copied once per frame, right before the first such draw (Snapshot), and
// when DLSS runs the finished colour is compared with that copy (Mask). A pixel nothing see-through
// touched is bit for bit the same in both, so its mask is exactly 0 and DLSS treats it as before.
//
// One frame's draws may be recorded on several command lists at once, in any order, so "the first" is
// decided where the graphics card runs them, in order: each list records the copy under a predicate
// that the first copy to run switches off, and the mask pass switches on again for the next frame.
//
// The same pass serves the native DX11 route (its copies are made on the DX11 side in draw order).
#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <vector>

namespace na::j2::see_through {

// How a change in colour becomes a mask value: relative change x kGain, never above kCeiling (a pixel
// keeps a little of its history, so one that flickers on and off does not show raw aliasing).
constexpr float kGain = 3.0f, kCeiling = 0.9f;

// A shader may draw both a lighting pass and particles, so a verdict holds only for what is bound now.
// "Scene shading" needs one picture as its reason (IsSceneShading): while that very picture is still bound for
// the same scene the verdict stands, whatever else changed (each light's own shadow map). That is the draw which
// repeats, hundreds of times a frame in a deferred game. "See-through" needs the complete set of reads, and ends
// the frame's (DX12: the recording's) questions.
// The ids track lifetimes. No view or back buffer is kept alive here.
struct BoundReads {
    uint64_t scene = 0;
    uint32_t width = 0, height = 0;
    std::vector<uint64_t> reads;
    bool shading = false;
    uint64_t reason = 0;        // shading: the read that made it so (0: not known)
    uint32_t reason_slot = 0;   // DX11: where it was bound
    uint64_t unknown_frame = ~uint64_t{0}; // DX12: the frame its reads could not be listed in full
    bool StillShading(uint64_t colour, uint32_t w, uint32_t h) const {
        return shading && reason && colour && colour == scene && width == w && height == h;
    }
    bool Matches(uint64_t colour, uint32_t w, uint32_t h, const uint64_t* ids, uint32_t n) const {
        if (!colour || colour != scene || width != w || height != h || reads.size() != n) return false;
        for (uint32_t i = 0; i < n; ++i) if (reads[i] != ids[i]) return false;
        return true;
    }
    void Remember(uint64_t colour, uint32_t w, uint32_t h, const uint64_t* ids, uint32_t n, bool result,
                  uint64_t because = 0, uint32_t slot = 0) {
        scene = colour; width = w; height = h;
        reads.assign(ids, ids + n);
        shading = result;
        reason = result ? because : 0; reason_slot = slot;
        unknown_frame = ~uint64_t{0};
    }
};

// What a blended draw is, judged from its current inputs: a draw that reads a
// picture of the scene's own size that the game can draw into (lighting laid over the scene from its
// material layers, shadows-in-corners or reflections laid over it) is part of the solid scene's own
// shading and moves with it. Anything else that blends over the scene is see-through.
struct ReadPicture { bool drawable = false, scene_size = false, is_scene_colour = false; };
constexpr bool IsSceneShading(const ReadPicture& p) { return p.drawable && p.scene_size && !p.is_scene_colour; }
static_assert(IsSceneShading({true, true, false}));
static_assert(!IsSceneShading({false, true, false}));  // a sprite sheet or a shadow map view: not drawable
static_assert(!IsSceneShading({true, false, false}));  // a small picture
static_assert(!IsSceneShading({true, true, true}));

// A blend that lays a draw over what is already there (alpha, additive, multiply): the result is
// A + M * destination. Blending that replaces the destination, takes the smaller or larger, or reads
// the destination's alpha is not this. The numbers are D3D11_BLEND / D3D12_BLEND and their blend
// operations, which are the same on both (the DX12 route asks the observer's blend class 2 instead,
// which is this rule).
constexpr bool BlendsOver(bool enabled, int source, int destination, int operation)
{
    constexpr int kZero = 1, kDestAlpha = 7, kInvDestAlpha = 8, kDestColour = 9, kInvDestColour = 10, kSrcAlphaSat = 11, kMin = 4, kMax = 5;
    if (!enabled || operation == kMin || operation == kMax) return false;
    const bool src_dest_colour = source == kDestColour || source == kInvDestColour;
    if (source == kDestAlpha || source == kInvDestAlpha || source == kSrcAlphaSat) return false;
    if (destination == kDestAlpha || destination == kInvDestAlpha || destination == kSrcAlphaSat) return false;
    if (destination == kDestColour || destination == kInvDestColour) return false;
    return !(destination == kZero && !src_dest_colour);
}
static_assert(BlendsOver(true, 5, 6, 1));   // alpha: SRC_ALPHA, INV_SRC_ALPHA
static_assert(BlendsOver(true, 2, 2, 1));   // additive: ONE, ONE
static_assert(BlendsOver(true, 9, 1, 1));   // multiply: DEST_COLOR, ZERO
static_assert(!BlendsOver(true, 2, 1, 1));  // ONE, ZERO replaces
static_assert(!BlendsOver(false, 5, 6, 1));
static_assert(!BlendsOver(true, 2, 2, 5));  // MAX

// Everything one scene picture needs. Made on the frame's thread; recordings keep it alive.
struct Targets {
    Microsoft::WRL::ComPtr<ID3D12Resource> scene;    // the game's scene colour these were made for (identity only)
    Microsoft::WRL::ComPtr<ID3D12Resource> below;    // the scene before the first see-through draw; rests in COPY_DEST
    Microsoft::WRL::ComPtr<ID3D12Resource> stamp;    // 1x1 R8: 1 = `below` was copied since the last mask; rests in COPY_DEST
    Microsoft::WRL::ComPtr<ID3D12Resource> armed;    // 8 bytes, the predicate: 0 = already copied this frame
    Microsoft::WRL::ComPtr<ID3D12Resource> values;   // upload: the constants the copies above take their values from
    Microsoft::WRL::ComPtr<ID3D12Resource> mask;     // R8, the scene's size
    uint32_t width = 0, height = 0;
    bool mask_readable = false; // the mask's state: NON_PIXEL_SHADER_RESOURCE (true) or UNORDERED_ACCESS
    // Whether these fit `scene` as it is now.
    bool Fits(ID3D12Resource* scene_now) const;
};
// New targets for `scene` (single-sample, one slice; its first subresource is copied), or false.
// `with_latch` = false leaves out everything Snapshot needs (the native DX11 route copies by itself).
bool Make(ID3D12Device* device, ID3D12Resource* scene, bool with_latch, Targets& out);

// On the game's recording, as host work: `scene` is in RENDER_TARGET here and is left so. The game's
// own predicate must be off (the caller checks). Leaves no predicate set.
void Snapshot(ID3D12GraphicsCommandList* list, const Targets& t);

struct Pass {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride = 0;
    uint32_t slots = 0;
    bool tried = false, ok = false;
};
// Records the mask: `finished` (the scene colour DLSS is given, NON_PIXEL_SHADER_RESOURCE, the targets' size,
// viewed as `finished_format`) against `below` (viewed as `below_format`; pass `below_override` in
// NON_PIXEL_SHADER_RESOURCE for a copy made elsewhere, with `copied` saying whether it is this frame's).
// Afterwards the mask is in NON_PIXEL_SHADER_RESOURCE (stays so until the next call), and with a latch
// the next frame's first copy is switched on again. Changes the list's compute state and descriptor heaps.
bool Mask(Pass& pass, ID3D12GraphicsCommandList* list, Targets& t, ID3D12Resource* finished, DXGI_FORMAT finished_format,
          DXGI_FORMAT below_format, uint32_t slot, uint32_t slots, ID3D12Resource* below_override = nullptr, bool copied = true);

} // namespace na::j2::see_through
