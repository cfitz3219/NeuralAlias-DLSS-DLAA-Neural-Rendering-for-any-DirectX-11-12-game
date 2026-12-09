#include "sharpen_pipeline.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/settings.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace na::j2::sharpen {
using Microsoft::WRL::ComPtr;

struct Lookup {
    ComPtr<ID3D12Resource> picture;
    std::atomic<bool> ready{false};
};

namespace {
#include "sharpen_programs_built.inc"
constexpr UINT kCubeSize = 65;
constexpr UINT kRowBytes = kCubeSize * 4;
static_assert(sizeof(kCube) == kCubeSize * kCubeSize * kRowBytes);
enum PSO : size_t { Options, Full, Packed49, Packed50, Packed100 };
constexpr D3D12_SHADER_BYTECODE kShaders[] = {
    {kOptions, sizeof kOptions}, {kFull, sizeof kFull}, {kPacked49, sizeof kPacked49},
    {kPacked50, sizeof kPacked50}, {kPacked100, sizeof kPacked100},
};

void UploadLookup(ID3D12Device* device, Lookup& result)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R16G16_FLOAT};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE3D) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) return;
    D3D12_RESOURCE_DESC cube{D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, kCubeSize, kCubeSize, kCubeSize, 1,
        DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES gpu{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                    D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    ComPtr<ID3D12Resource> texture;
    if (FAILED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &cube,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)))) return;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&cube, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES cpu{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                    D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    ComPtr<ID3D12Resource> staging;
    if (FAILED(device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&staging)))) return;
    unsigned char* mapped = nullptr;
    const D3D12_RANGE empty{};
    if (FAILED(staging->Map(0, &empty, reinterpret_cast<void**>(&mapped)))) return;
    for (UINT row = 0; row < kCubeSize * kCubeSize; ++row)
        std::memcpy(mapped + footprint.Offset + size_t(row) * footprint.Footprint.RowPitch,
                    kCube + size_t(row) * kRowBytes, kRowBytes);
    staging->Unmap(0, nullptr);

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                                       D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, desc.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return;
    queue->SetName(L"NeuralAlias sharpening color lookup upload");
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = staging.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = footprint;
    dst.pResource = texture.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER read{};
    read.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    read.Transition = {texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                       D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1, &read);
    if (FAILED(list->Close())) return;
    ID3D12CommandList* const work[]{list.Get()};
    queue->ExecuteCommandLists(1, work);
    if (FAILED(queue->Signal(fence.Get(), 1))) return;
    // Standalone one-time transfer on the background worker. The game continues
    // to use the arithmetic grade until this immutable resource can be sampled.
    if (fence->GetCompletedValue() < 1 && FAILED(fence->SetEventOnCompletion(1, nullptr))) return;
    if (fence->GetCompletedValue() != 1 || FAILED(device->GetDeviceRemovedReason())) return;
    result.picture = std::move(texture);
    result.ready.store(true, std::memory_order_release);
}

ID3D12Resource* ReadyLookup(Pass& pass)
{
    if (!pass.lookup) {
        auto task = std::make_shared<Lookup>();
        if (na::background::Submit([device = pass.device, task] { UploadLookup(device.Get(), *task); }))
            pass.lookup = std::move(task);
    }
    return pass.lookup && pass.lookup->ready.load(std::memory_order_acquire) ? pass.lookup->picture.Get() : nullptr;
}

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
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 1},
                                       {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {3, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 6};
    D3D12_STATIC_SAMPLER_DESC clamp{};
    clamp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    clamp.AddressU = clamp.AddressV = clamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    clamp.ShaderRegister = 1;
    clamp.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    clamp.MaxAnisotropy = 1;
    clamp.MaxLOD = D3D12_FLOAT32_MAX;
    const D3D12_ROOT_SIGNATURE_DESC root{2, params, 1, &clamp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig;
    if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &sig, nullptr)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&pass.root)))) return false;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * 3,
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
    ID3D12Resource* lut = color && !bounded ? ReadyLookup(pass) : nullptr;
    const uint32_t pc = (std::min)(strength, settings::kMaxSharpenStrength);
    PSO variant = Options;
    if (lut && pc >= 74) {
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
        handle.ptr += SIZE_T(3 * slot + offset) * pass.stride;
        return handle;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = fmt;
    device->CreateShaderResourceView(input, &srv, cpu(0));
    srv.Format = DXGI_FORMAT_R16G16_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    srv.Texture3D.MipLevels = 1;
    device->CreateShaderResourceView(lut, &srv, cpu(1));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = fmt;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(output, nullptr, &uav, cpu(2));
    auto gpu = pass.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(3 * slot) * pass.stride;
    ID3D12DescriptorHeap* heaps[]{pass.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(pass.root.Get());
    list->SetPipelineState(pass.shaders[variant].Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    const auto detail = settings::SharpenDetailStrength(pc);
    const float range = (static_cast<float>(detail) - 100.f) / 50.f;
    const float upper = (std::max)(0.f, range);
    struct Constants { float limit; uint32_t width, height; float gain, color; uint32_t flags; };
    static_assert(sizeof(Constants) == 6 * sizeof(uint32_t));
    const Constants constants{
        fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 65504.f : fmt == DXGI_FORMAT_R11G11B10_FLOAT ? 64512.f : D3D12_FLOAT32_MAX,
        w, h, std::exp2(range) * (1.f + .30f * upper * upper), float(pc) / settings::kMaxSharpenStrength,
        (bounded ? 1u : 0u) | (color ? 0u : 2u) | (lut ? 0u : 4u)
    };
    list->SetComputeRoot32BitConstants(1, 6, &constants, 0);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    return true;
}
}

