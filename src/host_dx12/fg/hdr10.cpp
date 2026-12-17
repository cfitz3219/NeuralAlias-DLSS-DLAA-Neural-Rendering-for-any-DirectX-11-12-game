#include "host_dx12/fg/hdr10.hpp"
#include "host_dx12/color/hdr10_shader.hpp"

#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include <string>

namespace na::fg {
namespace {
using Microsoft::WRL::ComPtr;

constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr char kConvert[] = R"hlsl(
Texture2D<float4> source : register(t0);
RWTexture2D<float4> target : register(u0);
[numthreads(8,8,1)]
void main(uint2 p : SV_DispatchThreadID) {
    uint w, h;
    target.GetDimensions(w, h);
    if (p.x >= w || p.y >= h) return;
    float4 c = source[p];
#if ENCODE_HDR
    target[p] = float4(NitsToPq(max(Rec709To2020(c.rgb), 0.0) * 80.0), c.a);
#else
    target[p] = float4(Rec2020To709(PqToNits(c.rgb)) / 80.0, c.a);
#endif
}
)hlsl";

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* texture,
                D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &b);
}
} // namespace

bool Hdr10::Init(ID3D12Device* device, uint32_t width, uint32_t height)
{
    device_ = device;
    width_ = width;
    height_ = height;
    D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}
    };
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {2, ranges};
    D3D12_ROOT_SIGNATURE_DESC desc{1, &table, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, nullptr)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_))))
        return false;

    const std::string shader = std::string(na::color::kHdr10Shader) + kConvert;
    for (bool encode : {false, true}) {
        D3D_SHADER_MACRO flags[] = {{"ENCODE_HDR", encode ? "1" : "0"}, {nullptr, nullptr}};
        ComPtr<ID3DBlob> code;
        if (FAILED(::na::shader_cache::Compile(shader.data(), shader.size(), "fg_hdr10", flags, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = root_.Get();
        pipeline.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        auto& result = encode ? encode_ : decode_;
        if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&result)))) return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * kPages * (kOutputs + 1),
                                    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&heap_)))) return false;
    stride_ = device->GetDescriptorHandleIncrementSize(heap.Type);

    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.SampleDesc.Count = 1;
    texture.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture, kRead, nullptr, IID_PPV_ARGS(&input_))) &&
           SUCCEEDED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture, kWrite, nullptr, IID_PPV_ARGS(&output_)));
}

void Hdr10::Dispatch(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target,
                     uint32_t pair, ID3D12PipelineState* pipeline)
{
    auto cpu = heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    const auto offset = SIZE_T(pair) * 2 * stride_;
    cpu.ptr += offset;
    gpu.ptr += offset;
    device_->CreateShaderResourceView(source, nullptr, cpu);
    cpu.ptr += stride_;
    device_->CreateUnorderedAccessView(target, nullptr, nullptr, cpu);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    list->SetPipelineState(pipeline);
    list->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
}

void Hdr10::Encode(ID3D12GraphicsCommandList* list, ID3D12Resource* source, uint32_t page)
{
    Transition(list, input_.Get(), kRead, kWrite);
    Dispatch(list, source, input_.Get(), page * (kOutputs + 1), encode_.Get());
    Transition(list, input_.Get(), kWrite, kRead);
}

void Hdr10::Decode(ID3D12GraphicsCommandList* list, ID3D12Resource* target, uint32_t page, uint32_t slot)
{
    Transition(list, output_.Get(), kWrite, kRead);
    Dispatch(list, output_.Get(), target, page * (kOutputs + 1) + slot + 1, decode_.Get());
    Transition(list, output_.Get(), kRead, kWrite);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = target;
    list->ResourceBarrier(1, &b);
}
} // namespace na::fg
