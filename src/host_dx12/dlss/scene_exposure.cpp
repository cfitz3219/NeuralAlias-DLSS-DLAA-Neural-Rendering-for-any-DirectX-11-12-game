#include "host_dx12/dlss/scene_exposure.hpp"
#include "core/shader_cache.hpp"
#include "host_dx12/diag/event_log.hpp"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace na::dlss::scene_exposure {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT kGridW = 480, kGridH = 272; // evenly spread samples, 8 x 8 to a group
constexpr UINT64 kSlotBytes = 2048;        // two times kBins counters: every sample, the smooth ones
static_assert(kBins * 2 % 64 == 0);
static_assert(kBins * 8 <= kSlotBytes && kGridW % 8 == 0 && kGridH % 8 == 0);
static_assert(kBins == 160 && kLowestStop == -20.f && kBinsPerStop == 4.f); // the same numbers stand in the shader

constexpr char kHlsl[] = R"(
Texture2D<float4> t_color : register(t0);
RWByteAddressBuffer u_bins : register(u0);
cbuffer C : register(b0) { uint2 size; uint2 grid; float lit_from; };
float Luma(uint2 at) { return dot(t_color[at].rgb, float3(0.2126, 0.7152, 0.0722)); }
[numthreads(64, 1, 1)]
void clear_bins(uint3 id : SV_DispatchThreadID) { u_bins.Store(id.x * 4, 0); }
[numthreads(8, 8, 1)]
void measure(uint3 id : SV_DispatchThreadID) {
    const uint2 at = min((id.xy * 2 + 1) * size / (grid * 2), size - 1);
    const float luma = Luma(at);
    if (!(luma < 1e30)) return; // not a number, or infinite
    const uint bin = (uint)clamp((log2(max(luma, 0) + 1e-6) + 20.0) * 4.0, 0.0, 159.0);
    uint before;
    u_bins.InterlockedAdd(4 * bin, 1, before);
    if (luma <= lit_from || luma <= 0) return;
    // Smooth: within three tenths over the 8 x 8 pixels or so around it. At a tenth, most of a lamp's own glow did not count;
    // at four tenths daylight's highlights begin to (47 recordings).
    const uint2 lo = at - min(at, 3), hi = min(at + 3, size - 1);
    const float4 around = float4(Luma(lo), Luma(uint2(hi.x, lo.y)), Luma(uint2(lo.x, hi.y)), Luma(hi));
    const float top = max(luma, max(max(around.x, around.y), max(around.z, around.w)));
    const float low = min(luma, min(min(around.x, around.y), min(around.z, around.w)));
    if (top - low <= 0.3 * luma) u_bins.InterlockedAdd(640 + 4 * bin, 1, before);
})";

struct State {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> clear, measure;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> bins, readback;
    const uint8_t* mapped = nullptr;
    UINT stride = 0;
    bool tried = false, ok = false;
};
State& S() { static State s; return s; }

DXGI_FORMAT View(DXGI_FORMAT f) // linear colour only
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool Make(State& s, ID3D12Device* device)
{
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER p[3]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {1, &range};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[2].Constants = {0, 0, 5};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s.root)))) return false;
    const auto pipeline = [&](const char* entry, ComPtr<ID3D12PipelineState>& out) {
        ComPtr<ID3DBlob> code, why;
        if (FAILED(::na::shader_cache::Compile(kHlsl, sizeof(kHlsl) - 1, "scene_exposure.hlsl", nullptr, nullptr, entry, "cs_5_0",
                                               D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &why))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = s.root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&out)));
    };
    if (!pipeline("clear_bins", s.clear) || !pipeline("measure", s.measure)) return false;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.heap)))) return false;
    s.stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kSlotBytes * kSlots;
    bd.Height = 1;
    bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK, {}, {}, 0, 0};
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.readback)))) return false;
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s.bins)))) return false;
    void* at = nullptr;
    if (FAILED(s.readback->Map(0, nullptr, &at))) return false;
    s.mapped = static_cast<const uint8_t*>(at);
    return true;
}
} // namespace

bool Record(ID3D12GraphicsCommandList* list, ID3D12Resource* color, uint32_t w, uint32_t h, uint32_t slot, float lit_from)
{
    if (!list || !color || !w || !h || slot >= kSlots) return false;
    const auto desc = color->GetDesc();
    const DXGI_FORMAT format = View(desc.Format);
    if (format == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1) return false;
    State& s = S();
    if (!s.tried) {
        s.tried = true;
        s.ok = SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&s.device))) && Make(s, s.device.Get());
        if (!s.ok) na::eventlog::Emit("scene_exposure", "the measuring pass could not be made: DLSS keeps its own exposure");
    }
    if (!s.ok) return false;
    auto cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(slot) * s.stride;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = format;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    s.device->CreateShaderResourceView(color, &sv, cpu);
    auto gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(slot) * s.stride;

    ID3D12DescriptorHeap* heaps[]{s.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(s.root.Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetComputeRootUnorderedAccessView(1, s.bins->GetGPUVirtualAddress() + slot * kSlotBytes);
    const struct { uint32_t w, h, grid_w, grid_h; float lit_from; } c{(std::min)(w, static_cast<uint32_t>(desc.Width)), (std::min)(h, static_cast<uint32_t>(desc.Height)), kGridW, kGridH, lit_from};
    list->SetComputeRoot32BitConstants(2, 5, &c, 0);
    // The buffer is in the common state at the start of every list and becomes writable by being written.
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = s.bins.Get();
    list->SetPipelineState(s.clear.Get());
    list->Dispatch(kBins * 2 / 64, 1, 1);
    list->ResourceBarrier(1, &b);
    list->SetPipelineState(s.measure.Get());
    list->Dispatch(kGridW / 8, kGridH / 8, 1);
    b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {s.bins.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(s.readback.Get(), slot * kSlotBytes, s.bins.Get(), slot * kSlotBytes, kBins * 8);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter); // a second view on this list writes it again
    list->ResourceBarrier(1, &b);
    return true;
}

Measured Result(uint32_t slot)
{
    const State& s = S();
    if (!s.ok || slot >= kSlots) return {};
    const auto* all = reinterpret_cast<const uint32_t*>(s.mapped + slot * kSlotBytes);
    return Read(all, all + kBins);
}

void Release() { S() = State{}; }
} // namespace na::dlss::scene_exposure
