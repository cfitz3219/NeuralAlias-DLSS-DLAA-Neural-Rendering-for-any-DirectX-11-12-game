#include "host_dx12/overlay/looking_glass.hpp"
#include <d3dcompiler.h>
#include <algorithm>

namespace na::looking_glass
{
namespace
{
constexpr char shader[] =
#include "looking_glass.hlsl.inc"
    ;
void Barrier(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {resource, 0, from, to};
    list->ResourceBarrier(1, &b);
}

bool Pipeline(ID3D12Device *device, Pair &p)
{
    D3D12_DESCRIPTOR_RANGE textures{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER args[2]{};
    args[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    args[0].DescriptorTable = {1, &textures};
    args[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    args[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    args[1].Constants = {0, 0, 6};
    D3D12_ROOT_SIGNATURE_DESC sig{2, args, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> root, vs, ps;
    if (FAILED(D3D12SerializeRootSignature(&sig, D3D_ROOT_SIGNATURE_VERSION_1, &root, nullptr)) ||
        FAILED(device->CreateRootSignature(0, root->GetBufferPointer(), root->GetBufferSize(), IID_PPV_ARGS(&p.root))) ||
        FAILED(D3DCompile(shader, sizeof(shader) - 1, "Looking Glass", nullptr, nullptr, "vs", "vs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, nullptr)) ||
        FAILED(D3DCompile(shader, sizeof(shader) - 1, "Looking Glass", nullptr, nullptr, "ps", "ps_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, nullptr)))
        return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = p.root.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    auto &blend = d.BlendState.RenderTarget[0];
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = p.format;
    d.SampleDesc.Count = 1;
    return SUCCEEDED(device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p.pipeline)));
}
} // namespace

bool Matches(const Pair &p, ID3D12CommandQueue *queue, UINT width, UINT height, DXGI_FORMAT format,
             na::color::Encoding encoding)
{
    return p.queue.Get() == queue && p.width == width && p.height == height && p.format == format && p.encoding == encoding;
}

std::shared_ptr<Pair> Pin(ID3D12GraphicsCommandList *list, ID3D12CommandQueue *queue, ID3D12Resource *image,
                          D3D12_RESOURCE_STATES state, DXGI_FORMAT target, na::color::Encoding encoding,
                          const std::shared_ptr<Pair> &before)
{
    if (!list || !queue || !image)
        return {};
    auto d = image->GetDesc();
    const auto format = na::color::ViewFormat(target);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
        na::color::ViewFormat(d.Format) != format ||
        (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM &&
         format != DXGI_FORMAT_R10G10B10A2_UNORM && format != DXGI_FORMAT_R16G16B16A16_FLOAT))
        return {};
    auto p = std::make_shared<Pair>();
    p->queue = queue;
    p->width = static_cast<UINT>(d.Width);
    p->height = d.Height;
    p->format = target;
    p->encoding = encoding;
    if (before && !Matches(*before, queue, p->width, p->height, target, encoding))
        return {};
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
        return {};
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    d.Alignment = 0;
    d.MipLevels = 1;
    d.Format = target;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto &pinned = before ? p->after : p->before;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&pinned))))
        return {};
    if (before)
    {
        p->before = before->before;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                      0};
        if (!Pipeline(device.Get(), *p) || FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p->views))))
            return {};
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = target;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        auto handle = p->views->GetCPUDescriptorHandleForHeapStart();
        device->CreateShaderResourceView(p->before.Get(), &srv, handle);
        handle.ptr += device->GetDescriptorHandleIncrementSize(hd.Type);
        device->CreateShaderResourceView(p->after.Get(), &srv, handle);
    }
    // COMMON is the shared DX11 backdrop, already ordered by the existing bridge.
    if (state != D3D12_RESOURCE_STATE_COMMON)
        Barrier(list, image, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = image;
    to.pResource = pinned.Get();
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    if (state != D3D12_RESOURCE_STATE_COMMON)
        Barrier(list, image, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    Barrier(list, pinned.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return p;
}

void Draw(ID3D12GraphicsCommandList *list, const Pair &p, View view)
{
    ID3D12DescriptorHeap *heaps[]{p.views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(p.root.Get());
    list->SetPipelineState(p.pipeline.Get());
    list->SetGraphicsRootDescriptorTable(0, p.views->GetGPUDescriptorHandleForHeapStart());
    // 203 nits in HDR10 (PQ) and scRGB. SDR uses reference white.
    const float white = p.encoding == color::Encoding::HDR10   ? .58069f
                        : p.encoding == color::Encoding::scRGB ? 203.f / 80.f
                                                               : 1.f;
    const float k[]{float(p.width), float(p.height), view.x, view.y, std::clamp(view.zoom, 2.f, 8.f), white};
    list->SetGraphicsRoot32BitConstants(1, 6, k, 0);
    D3D12_VIEWPORT viewport{0, 0, float(p.width), float(p.height), 0, 1};
    D3D12_RECT rect{0, 0, LONG(p.width), LONG(p.height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
}

std::shared_ptr<Export> RecordExport(ID3D12GraphicsCommandList *list, const Pair &p, ID3D12Resource *target)
{
    auto e = std::make_shared<Export>();
    e->width = p.width;
    e->height = p.height;
    e->format = p.format;
    e->encoding = p.encoding;
    ComPtr<ID3D12Device> device;
    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))))
        return {};
    UINT64 bytes{};
    const auto surface = target->GetDesc();
    device->GetCopyableFootprints(&surface, 0, 1, 0, &e->footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.MipLevels = 1;
    d.DepthOrArraySize = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&e->memory))))
        return {};
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = target;
    to.pResource = e->memory.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = e->footprint;
    Barrier(list, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(list, target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    return e;
}
} // namespace na::looking_glass
