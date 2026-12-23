#pragma once
// VARIANT: referee/centred-samples, the Direct3D 11 side (host_dx12/game_msaa.hpp says what it is for).
//
// Direct3D 11 has no call that places samples; NVIDIA's driver interface has one, as part of the rasterizer state
// (Maxwell and newer). Measured on an RTX 5070 Ti, 2, 4 and 8 samples: colour and depth come out equal in every
// sample and equal to the plain picture. Two rules of that interface:
//  - the state's sample count is the bound target's;
//  - a depth picture drawn this way is packed for those positions, so it is unpacked (Unpack) before anything
//    reads or copies it. Read without that, its samples differ on three pixels in four.
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::native11 { struct SceneFrame; }
namespace na::native11::centred {

// The game's rasterizer state (null: the default one) with all samples at the pixel centre. Null when this card or
// driver cannot, and for a state that asks for its own sample count: the game's own state is used then.
ID3D11RasterizerState* StateFor(ID3D11DeviceContext* c, ID3D11RasterizerState* game, uint32_t samples);
// `depth` was drawn with `samples` centred samples: make it readable. Leaves the context's state as it was.
void Unpack(ID3D11DeviceContext* c, ID3D11DepthStencilView* depth, uint32_t samples);

// One hand-over of a multisampled scene: the evaluator gets plain copies, the result goes back into every sample.
class PlainScene {
public:
    // Fills `plain` from `frame`. Returns null, or why it could not.
    const char* Make(ID3D11DeviceContext* c, const SceneFrame& frame, SceneFrame& plain);
    void PutBack(ID3D11DeviceContext* c, const SceneFrame& frame); // the picture the evaluator left
    void Release();
private:
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    bool Programs(ID3D11Device* device);
    bool Draw(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ShaderResourceView* from, ID3D11RenderTargetView* color,
              ID3D11DepthStencilView* depth, UINT w, UINT h);
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11VertexShader> vs_;
    Ptr<ID3D11PixelShader> color_ps_, depth_ps_;
    Ptr<ID3D11RasterizerState> raster_;
    Ptr<ID3D11DepthStencilState> depth_on_, depth_off_;
    Ptr<ID3D11DeviceContext> record_;
    Ptr<ID3D11Texture2D> color_, several_depth_, depth_;
    Ptr<ID3D11ShaderResourceView> color_view_, several_depth_view_;
    Ptr<ID3D11DepthStencilView> depth_target_;
    D3D11_TEXTURE2D_DESC color_from_{}, depth_from_{}; // the game's textures these were made for
};

} // namespace na::native11::centred
