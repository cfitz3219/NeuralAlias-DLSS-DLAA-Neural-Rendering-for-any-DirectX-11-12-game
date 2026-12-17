#include "world_probe.hpp"
#include "host_dx12/observe/producers.hpp"
#include <algorithm>
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"

namespace na::scale {
namespace {

constexpr auto kBytes = referee::kWorldCells * sizeof(uint32_t);
constexpr char kShader[] = R"(
Texture2D<float4> Picture : register(t0);
RWStructuredBuffer<uint> Cells : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Picture.GetDimensions(w, h);
    float luma = 0;
    for (uint y = 0; y < 4; ++y)
        for (uint x = 0; x < 4; ++x) {
            float2 uv = (id.xy + (float2(x, y) + 0.5) / 4) / float2(64, 32);
            float3 rgb = Picture.Load(int3(min(uint2(uv * float2(w, h)), uint2(w-1, h-1)), 0)).rgb;
            luma += saturate(dot(rgb, float3(0.2126, 0.7152, 0.0722)));
        }
    Cells[id.y * 64 + id.x] = (uint)round(luma * (255.0 / 16.0));
})";
static_assert(referee::kWorldGridW == 64 && referee::kWorldGridH == 32);

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}

bool Readable(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

} // namespace

bool WorldProbe::Prepare(ID3D12Device* device)
{
    if (!device) return false;
    device_ = device;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{1, &table, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Ptr<ID3DBlob> layout, shader;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &layout, nullptr)) ||
        FAILED(device->CreateRootSignature(0, layout->GetBufferPointer(), layout->GetBufferSize(), IID_PPV_ARGS(&root_))) ||
        FAILED(::na::shader_cache::Compile(kShader, sizeof(kShader), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &shader, nullptr)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_.Get();
    pd.CS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline_))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;

    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kBytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT, {}, {}, 1, 1};
    const D3D12_HEAP_PROPERTIES cpu{D3D12_HEAP_TYPE_READBACK, {}, {}, 1, 1};
    for (auto& slot : slots_) {
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list))) ||
            FAILED(slot.list->Close()) || FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&slot.heap))) ||
            FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                    nullptr, IID_PPV_ARGS(&slot.values)))) return false;
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&slot.readback)))) return false;
        auto uav = slot.heap->GetCPUDescriptorHandleForHeapStart();
        uav.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = referee::kWorldCells;
        ud.Buffer.StructureByteStride = sizeof(uint32_t);
        device->CreateUnorderedAccessView(slot.values.Get(), nullptr, &ud, uav);
    }
    return true;
}

bool WorldProbe::Submit(ID3D12CommandQueue* queue, ID3D12Resource* picture, uint64_t tag, bool owned)
{
    if (failed_ || !tag || !queue || !picture || !fence_ || !observe::HostExecuteAvailable() ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    Ptr<ID3D12Device> device;
    const auto desc = picture->GetDesc();
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != device_.Get() ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.SampleDesc.Count != 1 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        !Readable(desc.Format)) return false;
    auto it = std::find_if(slots_.begin(), slots_.end(), [](const Slot& slot) { return slot.tag == 0; });
    if (it == slots_.end()) return false;
    auto& slot = *it;
    observe::HostWorkScope own;
    if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), pipeline_.Get()))) return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = desc.Format;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(picture, &sd, slot.heap->GetCPUDescriptorHandleForHeapStart());
    auto* list = slot.list.Get();
    auto* heap = slot.heap.Get();
    auto read = Transition(picture, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(1, &read);
    list->SetDescriptorHeaps(1, &heap);
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch(referee::kWorldGridW / 8, referee::kWorldGridH / 8, 1);
    D3D12_RESOURCE_BARRIER end[] = {
        Transition(picture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PRESENT),
        Transition(slot.values.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    list->ResourceBarrier(2, end);
    list->CopyBufferRegion(slot.readback.Get(), 0, slot.values.Get(), 0, kBytes);
    std::swap(end[1].Transition.StateBefore, end[1].Transition.StateAfter);
    list->ResourceBarrier(1, &end[1]);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* work = list;
    if (!observe::ExecuteHostCommands(queue, 1, &work)) return false;
    if (owned) slot.owned_picture = picture;
    slot.tag = tag;
    slot.fence = next_++;
    failed_ = FAILED(queue->Signal(fence_.Get(), slot.fence));
    return !failed_;
}

bool WorldProbe::Poll(uint64_t& tag, referee::WorldGrid& cells)
{
    if (failed_ || !fence_) return false;
    const uint64_t completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) return false;
    Slot* next = nullptr;
    for (auto& slot : slots_)
        if (slot.tag && slot.fence <= completed && (!next || slot.fence < next->fence))
            next = &slot;
    if (!next) return false;
    const D3D12_RANGE bytes{0, kBytes}, none{0, 0};
    void* mapped = nullptr;
    const bool available = SUCCEEDED(next->readback->Map(0, &bytes, &mapped)) && mapped;
    tag = next->tag;
    next->tag = 0;
    next->owned_picture.Reset();
    if (!available) return false;
    const auto* values = static_cast<const uint32_t*>(mapped);
    for (size_t i = 0; i < cells.size(); ++i) cells[i] = static_cast<uint8_t>(values[i]);
    next->readback->Unmap(0, &none);
    return true;
}

} // namespace na::scale
