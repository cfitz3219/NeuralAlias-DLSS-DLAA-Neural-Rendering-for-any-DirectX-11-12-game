#pragma once
// VARIANT: referee/centred-samples, the Direct3D 11 side (host_dx12/game_msaa.hpp says what it is for).
//
// Direct3D 11 has no call that places samples; NVIDIA's driver interface has one, as part of the rasterizer state
// (Maxwell and newer). Measured on an RTX 5070 Ti, 2, 4 and 8 samples: colour and depth come out equal in every
// sample and equal to the plain picture. Two rules of that interface:
//  - the state's sample count is the bound target's;
//  - a depth picture drawn this way is packed for those positions, so it is unpacked (Unpack) before anything
//    reads or copies it. Read without that, its samples differ on three pixels in four.
// Cards without that interface, and levels shaded in blocks: OneSample, below.
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::native11 { struct SceneFrame; }
namespace na::native11::centred {

// This card and driver place samples (and no test setting asks for the other way, below).
bool CanPlace();
// Placing is not used while a level shades the scene in blocks: placed samples and NVIDIA's block shading together
// lost the graphics device each time (RTX 5070 Ti, driver 621.47, 4 samples, Quality). One sample is drawn then.
// The provider says which way the scene is drawn now; PlainScene reads its depth accordingly.
void Placing(bool now);

// The game's rasterizer state (null: the default one) with all samples at the pixel centre. Null when this card or
// driver cannot, and for a state that asks for its own sample count: the game's own state is used then.
ID3D11RasterizerState* StateFor(ID3D11DeviceContext* c, ID3D11RasterizerState* game, uint32_t samples);
// `depth` was drawn with `samples` centred samples: make it readable. Leaves the context's state as it was.
void Unpack(ID3D11DeviceContext* c, ID3D11DepthStencilView* depth, uint32_t samples);

// VARIANT: referee/one-sample: every card that cannot place samples in Direct3D 11 (AMD, Intel, older NVIDIA).
// Plain Direct3D 11 does have a mask that says which samples a draw may write. While the scene is drawn it lets
// through the first sample alone, so the pixel is tested and shaded for one place, as in a plain picture; before
// anything reads the picture, that sample is copied into the others, and any resolve returns it.
// Against centred samples: the first sample sits up to 0.4 pixel from the centre, always the same way, so outlines
// lie that far from where a plain picture has them (steady, so nothing shimmers), and a picture the game reads costs
// two full-screen passes. The scene handed to the evaluator does not: its first sample is read as it is. [diagnostics] game_msaa_one_sample=1 chooses it on any card, for tests.
class OneSample {
public:
    // The first sample of `r` into its others. `view`: the format the game draws it through. Leaves the context's
    // state as it was. False: not possible for this picture.
    // `stencil`: a depth's stencil was written on its first sample too, and goes into the others as well.
    bool Spread(ID3D11DeviceContext* c, ID3D11Resource* r, DXGI_FORMAT view, bool depth, bool stencil);
    // The mask to draw with, for the mask the game asked for.
    static UINT Mask(UINT game, UINT samples);
private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> record_;
};

// During a hand-over: every sample of `color` now holds the finished picture, so its samples need no copying before
// the game resolves it. The provider asks once, after the hand-over, on the same thread.
void Whole(const ID3D11Resource* color);
// The samples that this thread's passes of ours (Spread, PlainScene) passed since the last call. A count of visible
// samples the game has open counted them with its own draws.
uint64_t TakeCounted();
bool TakeWhole(const ID3D11Resource* color);

// One hand-over of a multisampled scene: the evaluator gets plain copies, the result goes back into every sample.
class PlainScene {
public:
    // Fills `plain` from `frame`. Returns null, or why it could not.
    const char* Make(ID3D11DeviceContext* c, const SceneFrame& frame, SceneFrame& plain);
    bool PutBack(ID3D11DeviceContext* c, const SceneFrame& frame); // the picture the evaluator left
    void Release();
private:
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    bool Programs(ID3D11Device* device);
    bool Draw(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ShaderResourceView* from, ID3D11RenderTargetView* color,
              ID3D11DepthStencilView* depth, UINT w, UINT h, UINT samples = 1);
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11VertexShader> vs_;
    Ptr<ID3D11PixelShader> color_ps_, first_ps_, depth_ps_;
    Ptr<ID3D11RasterizerState> raster_;
    Ptr<ID3D11DepthStencilState> depth_on_, depth_off_;
    Ptr<ID3D11DeviceContext> record_;
    Ptr<ID3D11Texture2D> color_, depth_;
    Ptr<ID3D11Texture2D> several_color_, several_depth_; // only for a game texture that no shader may read
    Ptr<ID3D11ShaderResourceView> color_view_, several_color_view_, several_depth_view_;
    Ptr<ID3D11RenderTargetView> color_target_;
    Ptr<ID3D11DepthStencilView> depth_target_;
    D3D11_TEXTURE2D_DESC color_from_{}, depth_from_{}; // the game's textures these were made for
    DXGI_FORMAT color_stored_ = DXGI_FORMAT_UNKNOWN;   // ... and the format its colour is read and written through
};

} // namespace na::native11::centred
