#include "sharpen_pipeline.hpp"
#include "host_dx12/settings.hpp"
#include <algorithm>
#include <cmath>

namespace na::j2::sharpen {
using Microsoft::WRL::ComPtr;

namespace {
#include "sharpen_programs_built.inc"
enum PSO : size_t { Options, Full, Packed49, Packed50, Packed100 };
constexpr D3D12_SHADER_BYTECODE kShaders[] = {
    {kOptions, sizeof kOptions}, {kFull, sizeof kFull}, {kPacked49, sizeof kPacked49},
    {kPacked50, sizeof kPacked50}, {kPacked100, sizeof kPacked100},
};

bool Bounded(DXGI_FORMAT fmt)
{
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
           fmt == DXGI_FORMAT_R16G16B16A16_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM;
}
}

bool Init(ID3D12Device* device, Pass& pass, uint32_t slots)
{
    if (pass.device) return pass.device.Get() == device && pass.shaders[Options] && pass.slots == slots;
    pass.device = device;
    pass.slots = slots;
    D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 8};
    const D3D12_ROOT_SIGNATURE_DESC root{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig;
    if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &sig, nullptr)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&pass.root)))) return false;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&pass.heap)))) return false;
    pass.stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = pass.root.Get();
    pso.CS = kShaders[Options];
    return SUCCEEDED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pass.shaders[Options])));
}

bool Record(ID3D12Device* device, Pass& pass, ID3D12GraphicsCommandList* list,
            ID3D12Resource* input, ID3D12Resource* output, uint32_t w, uint32_t h,
            uint32_t strength, DXGI_FORMAT fmt, uint32_t slot, uint32_t slots)
{
    if (!device || !list || !input || !output || !strength || !w || !h || slot >= slots || !Init(device, pass, slots)) return false;
    const bool bounded = Bounded(fmt);
    const bool color = settings::Get().j2_color_contrast.load(std::memory_order_relaxed) != 0;
    const uint32_t pc = (std::min)(strength, settings::kMaxSharpenStrength);
    PSO variant = Options;
    if (color && !bounded && pc >= 74) {
        variant = Full;
        if (fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
            if (pc == 74) variant = Packed49;
            else if (pc == 75) variant = Packed50;
            else if (pc == 150) variant = Packed100;
        }
        if (!pass.attempted[variant]) {
            pass.attempted[variant] = true;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = pass.root.Get();
            pso.CS = kShaders[variant];
            if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pass.shaders[variant])))) pass.shaders[variant].Reset();
        }
        if (!pass.shaders[variant]) variant = Options;
    }
    const auto cpu = [&](UINT offset) {
        auto handle = pass.heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(2 * slot + offset) * pass.stride;
        return handle;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = fmt;
    device->CreateShaderResourceView(input, &srv, cpu(0));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = fmt;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(output, nullptr, &uav, cpu(1));
    auto gpu = pass.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(2 * slot) * pass.stride;
    ID3D12DescriptorHeap* heaps[]{pass.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(pass.root.Get());
    list->SetPipelineState(pass.shaders[variant].Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    // One dial, three numbers. Up to the standard position (74 of 150) every pixel gets the same
    // gain. Above it the gain for real edges climbs steeply while grain keeps a gentle one, and
    // the step an edge may take past its neighbours widens. Keep sharpen_shader_gen.cpp's packed
    // variants in step with these numbers.
    const float above = pc > 74 ? float(pc - 74) / 76.f : 0.f;
    const float edge_gain = pc > 74 ? 1.36f + 6.64f * above : 1.36f * float(pc) / 74.f;
    const float grain_gain = pc > 74 ? 1.36f + .84f * above : edge_gain;
    const float edge_step = .06f + .19f * float(pc) / settings::kMaxSharpenStrength;
    struct Constants { float limit; uint32_t width, height; float gain, color; uint32_t flags; float grain, step; };
    static_assert(sizeof(Constants) == 8 * sizeof(uint32_t));
    const Constants constants{
        fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 65504.f : fmt == DXGI_FORMAT_R11G11B10_FLOAT ? 64512.f : D3D12_FLOAT32_MAX,
        w, h, edge_gain, float(pc) / settings::kMaxSharpenStrength,
        (bounded ? 1u : 0u) | (color ? 0u : 2u), grain_gain, edge_step
    };
    list->SetComputeRoot32BitConstants(1, 8, &constants, 0);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    return true;
}
}

