// VARIANT: hudpaste/screen-fixed (see fg/hud_move.hpp for hudpaste/moves-with-scene, the default)
// The HUD of a generated picture, exact by the T2 method (offline 2026-11-25): Frame Generation is
// given the HUD-free picture as its back buffer, so it never warps the HUD; afterwards every pixel
// of the generated picture within one pixel of the newer real frame's HUD is replaced by that real
// frame's pixel. A pixel is HUD where, in display terms, the real frame differs from its HUD-free
// picture by more than 4/255 in any channel (CPU reference: core/live_frame_gen.hpp PasteHud).
// "Display terms" follow how the picture stores its values (na::color::ForStoredPicture): linear
// FP16 is raised to 1/2.2 (the proven rule, unchanged), SDR is already display-encoded, and PQ is
// decoded to the same linear scale first.
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>

namespace na::fg {

class HudPaste {
public:
    // The pass's pipelines are made once per device and shared. Prepared starts that on a thread of its own (called when
    // DLSS starts, so no level switch waits for it) and says whether it is over; it never waits. Forget: the device is let go.
    static bool Prepared(ID3D12Device* device);
    static void Forget();
    // Waits for the pipelines when they are not there yet: on a game's thread only after Prepared.
    bool Init(ID3D12Device* device, bool measure_coverage = false);
    bool Ready() const { return made_ != nullptr; }
    // Records the paste on `list`. `generated` is in UNORDERED_ACCESS state and stays there; `real`
    // and `hudfree` are in NON_PIXEL_SHADER_RESOURCE and stay there. All three are w x h, the same
    // format family. `slot` picks a descriptor page (< kPages) not used by work still in flight.
    // `encoding` is na::color::ShaderMode(na::color::ForStoredPicture(format, hdr)): 0 SDR, 1 PQ,
    // 2 linear FP16. false when that encoding's variant is not available.
    static constexpr uint32_t kPages = 16;
    static constexpr uint32_t kEncodings = 3, kLinear = 2;
    // In a picture whose layer drew the world anew (the card counts it itself, core/see_through.hpp RemakesTheWorld: a pause's
    // blur before the copy point past it is known), or changed most of the screen and much of it strongly (that blur while it
    // fades in), nothing is taken apart; `layer` says what `generated` becomes there:
    //   Interface: the drawn picture, whole.        Every other picture: the interface laid on, as above.
    //   Whole:     the drawn picture, whole.        Every other picture: untouched.
    //   Processed: stays as it is.                  Every other picture: the interface laid on, as above.
    //   Without:   the picture without the layer.   Every other picture: untouched.
    // Needs Init with measure_coverage; without it Whole and Without do nothing.
    enum class Layer : uint32_t { Interface, Whole, Processed, Without };
    bool Record(ID3D12GraphicsCommandList* list, ID3D12Resource* generated, ID3D12Resource* real, ID3D12Resource* hudfree,
                uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t slot, uint32_t encoding = kLinear, Layer layer = Layer::Interface);
    // The smaller window: `output` (UNORDERED_ACCESS, stays) is DLSS's ow x oh picture made from `hudfree`; `real` and
    // `hudfree` (NON_PIXEL_SHADER_RESOURCE, stay) are the drawn w x h pair. Where they differ by the rule above (widened
    // by one pixel), `real`'s interface is scaled up (Catmull-Rom clamped to its nearest pixels) and laid over `output`.
    // `drawn` and `keep` (NON_PIXEL_SHADER_RESOURCE, stay; both or neither): the same interface drawn at ow x oh and what
    // it leaves visible (native11/full_hud.hpp), used instead of the enlarged one wherever it agrees with the small one.
    bool RecordScaled(ID3D12GraphicsCommandList* list, ID3D12Resource* output, ID3D12Resource* real, ID3D12Resource* hudfree,
                      uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, DXGI_FORMAT format, uint32_t slot, uint32_t encoding = kLinear,
                      ID3D12Resource* drawn = nullptr, ID3D12Resource* keep = nullptr, float jitter_x = 0.f, float jitter_y = 0.f);
    // `jitter_x`, `jitter_y`: this picture's shift as DLSS is told it (drawn pixels). Used only in a picture where the card
    // itself finds that the layer drew the world anew (core/see_through.hpp RemakesTheWorld): a pause's blur before the copy
    // point past it is known. Its smooth background is then laid on without the shift, so it stands still from the first
    // picture on; text and edges are laid on as drawn. Every other picture is made exactly as without them.
    bool ScaledReady(uint32_t encoding) const;
    // Compare the two original pictures using the paste shader's HUD threshold. One sample may be in
    // flight. The caller owns the submission fence and must retire it before reading or recording again.
    static constexpr uint32_t kCoverageSamples = 32 * 32;
    bool MeasureCoverage(ID3D12GraphicsCommandList* list, ID3D12Resource* real, ID3D12Resource* hudfree,
                         uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t encoding);
    // `strong`: of them, those changed much (a tint or a faint shade is not). `there`: those with detail of the world under
    // them, `lost`: of those, where the drawn picture has lost it (core/see_through.hpp RemakesTheWorld).
    bool ReadCoverage(uint32_t& hits, uint32_t* strong = nullptr, uint32_t* there = nullptr, uint32_t* lost = nullptr) const;

    struct Pipelines;

private:
    static std::shared_ptr<Pipelines> For(ID3D12Device* device, bool* fresh);
    void Bind(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, ID3D12Resource* real, ID3D12Resource* hudfree,
              uint32_t w, uint32_t h, DXGI_FORMAT view, uint32_t page, ID3D12Resource* output,
              const D3D12_UNORDERED_ACCESS_VIEW_DESC& uav, uint32_t ow = 0, uint32_t oh = 0,
              ID3D12Resource* drawn = nullptr, ID3D12Resource* keep = nullptr, bool counted = false, float jitter_x = 0.f, float jitter_y = 0.f,
              Layer layer = Layer::Interface);
    void Count(ID3D12GraphicsCommandList* list, ID3D12Resource* real, ID3D12Resource* hudfree, uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t encoding, uint32_t page);
    static constexpr uint32_t kViews = 6; // descriptors a page
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::shared_ptr<Pipelines> made_; // set by an Init that succeeded
    DXGI_FORMAT asked_format_ = DXGI_FORMAT_UNKNOWN;
    bool reads_back_ = false; // the card can read pictures of asked_format_ through the view that writes them
    Microsoft::WRL::ComPtr<ID3D12Resource> coverage_, coverage_readback_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    uint32_t inc_ = 0;
};

} // namespace na::fg
