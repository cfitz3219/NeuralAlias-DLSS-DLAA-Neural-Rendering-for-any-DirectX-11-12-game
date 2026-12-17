#include "host_dx12/overlay/looking_glass.hpp"
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>

namespace na::looking_glass
{
namespace
{
constexpr char shader[] =
#include "looking_glass.hlsl.inc"
    ;
#include "looking_glass_labels.inc"
void Barrier(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {resource, 0, from, to};
    list->ResourceBarrier(1, &b);
}

constexpr UINT kLensConstants = 28;

// The two captions as one small picture, uploaded with the pair that shows them.
bool Captions(ID3D12Device *device, ID3D12GraphicsCommandList *list, Pair &p)
{
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = kLabelAtlasWidth;
    d.Height = kLabelAtlasHeight;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8_UNORM;
    d.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes{};
    device->GetCopyableFootprints(&d, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&p.labels))))
        return false;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = bytes;
    b.Height = 1;
    b.MipLevels = 1;
    b.DepthOrArraySize = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    BYTE *memory = nullptr;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&p.labels_upload))) ||
        FAILED(p.labels_upload->Map(0, nullptr, reinterpret_cast<void **>(&memory))))
        return false;
    UINT texel = 0;
    for (size_t i = 0; i + 1 < sizeof(kLabelRuns); i += 2)
        for (UINT n = kLabelRuns[i]; n && texel < kLabelAtlasWidth * kLabelAtlasHeight; --n, ++texel)
            memory[footprint.Offset + size_t(texel / kLabelAtlasWidth) * footprint.Footprint.RowPitch + texel % kLabelAtlasWidth] =
                kLabelRuns[i + 1];
    p.labels_upload->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = p.labels_upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    to.pResource = p.labels.Get();
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Barrier(list, p.labels.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

// An sRGB-coded colour as this target stores it: as it is in SDR, 203-nit reference white in scRGB and HDR10 (PQ).
void Encoded(const float in[3], color::Encoding encoding, float out[3])
{
    for (int i = 0; i < 3; ++i) {
        const float v = std::clamp(in[i], 0.f, 1.f);
        if (encoding == color::Encoding::SDR) { out[i] = v; continue; }
        const float linear = v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f);
        if (encoding == color::Encoding::scRGB) { out[i] = linear * 203.f / 80.f; continue; }
        const float y = std::pow(linear * 203.f / 10000.f, .1593017578125f);
        out[i] = std::pow((.8359375f + 18.8515625f * y) / (1.f + 18.6875f * y), 78.84375f);
    }
}

// The two shader programs, compiled once for the whole run. Warm() does it on a thread of its own
// soon after the menu exists, so the first Loupe or Split no longer compiles inside the game's Present.
struct Compiled
{
    ComPtr<ID3DBlob> vs, ps;
    bool ok = false;
};
const Compiled &CompiledShaders()
{
    static std::once_flag once;
    static Compiled c;
    std::call_once(once, [] {
        c.ok = SUCCEEDED(::na::shader_cache::Compile(shader, sizeof(shader) - 1, "Looking Glass", nullptr, nullptr, "vs", "vs_5_0",
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &c.vs, nullptr)) &&
               SUCCEEDED(::na::shader_cache::Compile(shader, sizeof(shader) - 1, "Looking Glass", nullptr, nullptr, "ps", "ps_5_0",
                                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &c.ps, nullptr));
    });
    return c;
}

bool Pipeline(ID3D12Device *device, Pair &p)
{
    D3D12_DESCRIPTOR_RANGE textures{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    D3D12_ROOT_PARAMETER args[2]{};
    args[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    args[0].DescriptorTable = {1, &textures};
    args[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    args[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    args[1].Constants = {0, 0, kLensConstants};
    D3D12_STATIC_SAMPLER_DESC smooth{};
    smooth.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smooth.AddressU = smooth.AddressV = smooth.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smooth.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    smooth.MaxLOD = D3D12_FLOAT32_MAX;
    smooth.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC sig{2, args, 1, &smooth, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> root;
    const Compiled &compiled = CompiledShaders();
    if (!compiled.ok || FAILED(D3D12SerializeRootSignature(&sig, D3D_ROOT_SIGNATURE_VERSION_1, &root, nullptr)) ||
        FAILED(device->CreateRootSignature(0, root->GetBufferPointer(), root->GetBufferSize(), IID_PPV_ARGS(&p.root))))
        return false;
    ID3DBlob *vs = compiled.vs.Get(), *ps = compiled.ps.Get();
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

void Warm()
{
    static std::once_flag started;
    std::call_once(started, [] { std::thread([] { CompiledShaders(); }).detach(); });
}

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
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                                      0};
        if (!Pipeline(device.Get(), *p) || !Captions(device.Get(), list, *p) ||
            FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p->views))))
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
        handle.ptr += device->GetDescriptorHandleIncrementSize(hd.Type);
        srv.Format = DXGI_FORMAT_R8_UNORM;
        device->CreateShaderResourceView(p->labels.Get(), &srv, handle);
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
    const float neutral[3] = {.60f, .62f, .64f}; // the game's own rectangle: a quiet border beside the accent
    float accent[3], grey[3];
    Encoded(view.accent, p.encoding, accent);
    Encoded(neutral, p.encoding, grey);
    const Panels at = PanelLayout(p.width, p.height);
    const float k[kLensConstants]{
        float(p.width), float(p.height), view.x, view.y,
        std::clamp(view.zoom, 2.f, 8.f), white, view.mode == Mode::Split ? 1.f : 0.f, 0,
        accent[0], accent[1], accent[2], 0,
        grey[0], grey[1], grey[2], 0,
        at.before_x, at.before_y, at.after_x, at.after_y,
        at.width, at.height, at.rim_before, at.rim_after,
        float(kLabelWidths[0]) / kLabelRow, float(kLabelWidths[1]) / kLabelRow,
        float(kLabelWidths[0]) / kLabelAtlasWidth, float(kLabelWidths[1]) / kLabelAtlasWidth};
    list->SetGraphicsRoot32BitConstants(1, kLensConstants, k, 0);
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
