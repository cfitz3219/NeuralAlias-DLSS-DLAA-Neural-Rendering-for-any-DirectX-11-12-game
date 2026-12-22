#include "host_dx12/j2/see_through.hpp"

#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include <cstring>

namespace na::j2::see_through {
using Microsoft::WRL::ComPtr;
namespace {
// Offsets in Targets::values.
constexpr UINT64 kZero8 = 0, kOne8 = 8;
// A placed texture needs placement alignment even with a single 1-byte texel.
// Reserve a whole footprint for each marker, independent of optional driver support.
constexpr UINT64 kPlacement = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT64 kStampOn = kPlacement, kStampOff = 2 * kPlacement, kValuesBytes = 3 * kPlacement;
static_assert(kStampOn % kPlacement == 0 && kStampOff % kPlacement == 0);
static_assert(kOne8 + sizeof(UINT64) <= kStampOn && kStampOn + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT <= kStampOff);
static_assert(kStampOff + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT <= kValuesBytes);
constexpr D3D12_RESOURCE_STATES kPredicate = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT; // == PREDICATION

constexpr char kHlsl[] = R"(
Texture2D<float4> t_finished : register(t0);
Texture2D<float4> t_below : register(t1);
Texture2D<float> t_stamp : register(t2);
RWTexture2D<float> u_mask : register(u0);
cbuffer C : register(b0) { uint w; uint h; float gain; float ceiling; uint use_stamp; uint copied; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    float m = 0;
    const bool have = use_stamp ? t_stamp[uint2(0, 0)] > 0.5 : copied != 0;
    if (have) {
        const float3 a = t_finished[id.xy].rgb, b = t_below[id.xy].rgb;
        const float3 d = abs(a - b);
        const float change = max(d.r, max(d.g, d.b));
        const float top = max(max(abs(a.r), max(abs(a.g), abs(a.b))), max(abs(b.r), max(abs(b.g), abs(b.b))));
        // A maximum can hide a NaN in one channel. Check the RGB differences before using the ratio.
        if (all(isfinite(d)) && change > 0 && top > 0) m = min(ceiling, gain * change / top);
    }
    u_mask[id.xy] = m;
})";

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}
D3D12_TEXTURE_COPY_LOCATION Sub(ID3D12Resource* r)
{
    D3D12_TEXTURE_COPY_LOCATION l{};
    l.pResource = r;
    l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    return l;
}
D3D12_TEXTURE_COPY_LOCATION Value(ID3D12Resource* values, UINT64 offset)
{
    D3D12_TEXTURE_COPY_LOCATION l{};
    l.pResource = values;
    l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    l.PlacedFootprint.Offset = offset;
    l.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_UNORM, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
    return l;
}
// The predicate buffer, whatever read state it is in (buffers start every submission in COMMON and
// are promoted by their first use), brought to COPY_DEST, written, and left in the predicate's state.
void WriteArmed(ID3D12GraphicsCommandList* list, const Targets& t, UINT64 value_offset)
{
    list->SetPredication(t.armed.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    auto b = Transition(t.armed.Get(), kPredicate, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(t.armed.Get(), 0, t.values.Get(), value_offset, 8);
    b = Transition(t.armed.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kPredicate);
    list->ResourceBarrier(1, &b);
}
bool Init(Pass& pass, ID3D12Device* device, uint32_t slots)
{
    if (pass.tried) return pass.ok && pass.device.Get() == device && pass.slots == slots;
    pass.tried = true;
    pass.device = device;
    pass.slots = slots;
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    r[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, r};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 6};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&pass.root)))) return false;
    if (FAILED(::na::shader_cache::Compile(kHlsl, sizeof(kHlsl) - 1, "see_through_mask.hlsl", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = pass.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pass.pso)))) return false;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&pass.heap)))) return false;
    pass.stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    pass.ok = true;
    return true;
}
} // namespace

bool Targets::Fits(ID3D12Resource* scene_now) const
{
    if (!scene_now || scene.Get() != scene_now || !mask) return false;
    const auto d = scene_now->GetDesc();
    return d.Width == width && d.Height == height;
}

bool Make(ID3D12Device* device, ID3D12Resource* scene, bool with_latch, Targets& out)
{
    out = Targets{};
    if (!device || !scene) return false;
    const auto sd = scene->GetDesc();
    if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.SampleDesc.Count != 1 || sd.DepthOrArraySize != 1 ||
        !sd.Width || sd.Width > 16384 || !sd.Height) return false;
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT}, upload{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = sd.Width; d.Height = sd.Height; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R8_UNORM;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&out.mask)))) return false;
    out.mask->SetName(L"NeuralAlias see-through mask");
    if (with_latch) {
        d.Format = sd.Format; // the scene's own (possibly typeless) format: a plain copy
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out.below)))) return false;
        out.below->SetName(L"NeuralAlias scene below see-through");
        d.Width = d.Height = 1;
        d.Format = DXGI_FORMAT_R8_UNORM;
        if (FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out.stamp)))) return false;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = 8; b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out.armed)))) return false;
        b.Width = kValuesBytes;
        if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out.values)))) return false;
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};
        if (FAILED(out.values->Map(0, &none, &mapped)) || !mapped) return false;
        std::memset(mapped, 0, kValuesBytes);
        static_cast<uint8_t*>(mapped)[kOne8] = 1;
        static_cast<uint8_t*>(mapped)[kStampOn] = 255;
        out.values->Unmap(0, nullptr);
        // The predicate starts at 0 ("already copied") and the stamp holds nothing known: the first mask
        // pass is told by its caller not to use this frame, and switches the next frame's copy on.
    }
    out.scene = scene;
    out.width = static_cast<uint32_t>(sd.Width);
    out.height = sd.Height;
    return true;
}

void Snapshot(ID3D12GraphicsCommandList* list, const Targets& t)
{
    auto b = Transition(t.scene.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b.Transition.Subresource = 0;
    list->ResourceBarrier(1, &b);
    // Not performed when the predicate is 0: an earlier recording's copy already ran this frame.
    list->SetPredication(t.armed.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    const auto from = Sub(t.scene.Get()), to = Sub(t.below.Get()), stamp = Sub(t.stamp.Get());
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const auto on = Value(t.values.Get(), kStampOn);
    list->CopyTextureRegion(&stamp, 0, 0, 0, &on, nullptr);
    WriteArmed(list, t, kZero8); // ends with the predicate off
    b = Transition(t.scene.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    b.Transition.Subresource = 0;
    list->ResourceBarrier(1, &b);
}

bool Mask(Pass& pass, ID3D12GraphicsCommandList* list, Targets& t, ID3D12Resource* finished, DXGI_FORMAT finished_format,
          DXGI_FORMAT below_format, uint32_t slot, uint32_t slots, ID3D12Resource* below_override, bool copied)
{
    ID3D12Resource* below = below_override ? below_override : t.below.Get();
    if (!list || !finished || !below || !t.mask || slot >= slots) return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || !Init(pass, device.Get(), slots)) return false;
    const bool latch = !below_override;
    if (latch && (!t.stamp || !t.armed || !t.values)) return false;
    D3D12_RESOURCE_BARRIER b[3];
    UINT n = 0;
    if (t.mask_readable) b[n++] = Transition(t.mask.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (latch) {
        b[n++] = Transition(t.below.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        b[n++] = Transition(t.stamp.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (n) list->ResourceBarrier(n, b);
    auto cpu = pass.heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(slot) * 4 * pass.stride;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = finished_format;
    device->CreateShaderResourceView(finished, &sv, cpu);
    cpu.ptr += pass.stride;
    sv.Format = below_format;
    device->CreateShaderResourceView(below, &sv, cpu);
    cpu.ptr += pass.stride;
    sv.Format = DXGI_FORMAT_R8_UNORM;
    device->CreateShaderResourceView(latch ? t.stamp.Get() : nullptr, &sv, cpu); // a null view reads 0 and is never read
    cpu.ptr += pass.stride;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R8_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(t.mask.Get(), nullptr, &uv, cpu);
    auto gpu = pass.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(slot) * 4 * pass.stride;
    ID3D12DescriptorHeap* heaps[]{pass.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(pass.root.Get());
    list->SetPipelineState(pass.pso.Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    struct Constants { uint32_t w, h; float gain, ceiling; uint32_t use_stamp, copied; };
    static_assert(sizeof(Constants) == 6 * sizeof(uint32_t));
    const Constants c{t.width, t.height, kGain, kCeiling, latch ? 1u : 0u, copied ? 1u : 0u};
    list->SetComputeRoot32BitConstants(1, 6, &c, 0);
    list->Dispatch((t.width + 7) / 8, (t.height + 7) / 8, 1);
    n = 0;
    b[n++] = Transition(t.mask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (latch) {
        b[n++] = Transition(t.below.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        b[n++] = Transition(t.stamp.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    list->ResourceBarrier(n, b);
    t.mask_readable = true;
    if (latch) {
        // The next frame: nothing copied yet, and its first copy is on again.
        const auto stamp = Sub(t.stamp.Get());
        const auto off = Value(t.values.Get(), kStampOff);
        list->CopyTextureRegion(&stamp, 0, 0, 0, &off, nullptr);
        WriteArmed(list, t, kOne8);
    }
    return true;
}
} // namespace na::j2::see_through
