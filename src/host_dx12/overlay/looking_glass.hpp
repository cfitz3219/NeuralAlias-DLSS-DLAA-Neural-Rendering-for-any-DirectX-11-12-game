#pragma once

#include "host_dx12/color/color_space.hpp"
#include <d3d12.h>
#include <wrl/client.h>
#include <memory>
#include <string>

namespace na::looking_glass
{
using Microsoft::WRL::ComPtr;

// Each overlay frame holds its own shared_ptr until its submission fence retires.
struct Pair
{
    ComPtr<ID3D12Resource> before, after;
    ComPtr<ID3D12DescriptorHeap> views;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12CommandQueue> queue;
    DXGI_FORMAT format{};
    na::color::Encoding encoding{};
    UINT width{}, height{};
};
struct View
{
    float x = .5f, y = .5f, zoom = 4.f;
};
struct Export
{
    ComPtr<ID3D12Resource> memory;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT width{}, height{};
    DXGI_FORMAT format{};
    na::color::Encoding encoding{};
};

// Copy the clean game picture before Home is drawn. A separate DX11 menu canvas supplies its backdrop.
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
