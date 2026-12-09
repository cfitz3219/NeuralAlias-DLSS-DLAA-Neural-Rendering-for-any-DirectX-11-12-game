#pragma once

#include "host_dx12/color/color_space.hpp"
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

namespace na::looking_glass
{
using Microsoft::WRL::ComPtr;

// Each overlay frame holds its own shared_ptr until its submission fence retires.
struct Pair
{
    ComPtr<ID3D12Resource> before, after;
    ComPtr<ID3D12Resource> labels, labels_upload; // the two captions (Poise), kept with the pair
    ComPtr<ID3D12DescriptorHeap> views;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12CommandQueue> queue;
    DXGI_FORMAT format{};
    na::color::Encoding encoding{};
    UINT width{}, height{};
};
// Loupe: two rectangles magnify the same spot, the game's own picture beside NeuralAlias's.
// Split: the whole screen, the game's own picture left of the middle and NeuralAlias's right of it.
enum class Mode { Loupe, Split };
struct View
{
    float x = .5f, y = .5f, zoom = 4.f;
    Mode mode = Mode::Loupe;
    float accent[3] = {.718f, .812f, .592f}; // sRGB-coded; the NeuralAlias border, the split line and the spot marker
};
// Where the two Loupe rectangles sit, in whole target pixels (the picture areas; their borders lie outside).
struct Panels
{
    float before_x, before_y, after_x, after_y, width, height, rim_before, rim_after;
};
inline Panels PanelLayout(UINT w, UINT h)
{
    const float pw = std::floor((std::min)(w * .19f, h * .46f)), ph = std::floor(pw * .94f);
    const float rim_after = (std::max)(3.f, std::round(pw * .014f)), rim_before = (std::max)(2.f, std::round(pw * .005f));
    const float gap = (std::max)(6.f, std::round(pw * .035f)) + rim_after + rim_before;
    const float y = std::floor(h * .05f) + rim_after, ax = float(w) - std::floor(w * .012f) - rim_after - 2.f - pw;
    return {ax - gap - pw, y, ax, y, pw, ph, rim_before, rim_after};
}
struct Export
{
    ComPtr<ID3D12Resource> memory;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT width{}, height{};
    DXGI_FORMAT format{};
    na::color::Encoding encoding{};
};

// Copy the clean game picture before Home is drawn. A separate DX11 menu canvas supplies its backdrop.
// Compiles the comparison's shader programs ahead of the first use, on a thread of its own. Safe to call more than once.
void Warm();
std::shared_ptr<Pair> Pin(ID3D12GraphicsCommandList *list, ID3D12CommandQueue *queue, ID3D12Resource *image,
                          D3D12_RESOURCE_STATES state, DXGI_FORMAT target, na::color::Encoding encoding,
                          const std::shared_ptr<Pair> &before = {});
bool Matches(const Pair &p, ID3D12CommandQueue *queue, UINT width, UINT height, DXGI_FORMAT format,
             na::color::Encoding encoding);
void Draw(ID3D12GraphicsCommandList *list, const Pair &pair, View view);
// Copy the finished composition before returning the render target to Present.
std::shared_ptr<Export> RecordExport(ID3D12GraphicsCommandList *list, const Pair &pair, ID3D12Resource *target);
bool WritePng(const Export &photo, const wchar_t *path); // on the writer after its fence, or an offline test
std::wstring SaveInPictures(const Export &photo);
} // namespace na::looking_glass
