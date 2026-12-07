#include "edge_coverage.hpp"

#include <d3dcompiler.h>
#include <array>
#include <cmath>
#include <utility>

namespace na::scale {
using Microsoft::WRL::ComPtr;
namespace {
constexpr char shader[] = R"(
Texture2D<float4> picture : register(t0);
Texture2D<float> depth : register(t1);
RWTexture2D<float4> column : register(u0);
RWTexture2D<float4> row : register(u1);
cbuffer Arguments : register(b0) {
    uint width, height;
    int x_step, y_step;
    uint reversed;
};
groupshared uint holes_x, holes_y;

bool gap(int2 outer, int2 inside) {
    float a = depth[outer], b = depth[inside];
    return reversed ? a == 0 && b > 0 : a == 1 && b < 1;
}

[numthreads(64,1,1)]
void main(uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
    int x = x_step > 0 ? 0 : int(width)-1;
    int y = y_step > 0 ? 0 : int(height)-1;
    if(lane == 0) { holes_x = 0; holes_y = 0; }
    GroupMemoryBarrierWithGroupSync();
    // Ignore the corners when judging coverage. A sky edge or a letterbox
    // also has clear depth on its inside, and does not pass this test.
    int v = 1 + lane * (height-3) / 63;
    int u = 1 + lane * (width-3) / 63;
    if(x_step && gap(int2(x,v), int2(x+x_step,v))) InterlockedAdd(holes_x,1);
    if(y_step && gap(int2(u,y), int2(u,y+y_step))) InterlockedAdd(holes_y,1);
    GroupMemoryBarrierWithGroupSync();

    bool repair_x = holes_x >= 62, repair_y = holes_y >= 62;
    if(group.x == 0 && x_step) {
        for(uint i=lane; i<height; i+=64) {
            int2 dest=int2(x,i);
            int2 from=dest;
            if(repair_y && int(i)==y) from.y+=y_step;
            if(repair_x && gap(from,from+int2(x_step,0))) from.x+=x_step;
            column[uint2(0,i)]=picture[from];
        }
    }
    if(group.x == 1 && y_step) {
        for(uint i=lane; i<width; i+=64) {
            int2 dest=int2(i,y);
            int2 from=dest;
            if(repair_x && int(i)==x) from.x+=x_step;
            if(repair_y && gap(from,from+int2(0,y_step))) from.y+=y_step;
            row[uint2(i,0)]=picture[from];
        }
    }
}
)";

constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto copy_from = D3D12_RESOURCE_STATE_COPY_SOURCE;
constexpr auto copy_to = D3D12_RESOURCE_STATE_COPY_DEST;

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* image, D3D12_RESOURCE_STATES from,
                                  D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return barrier;
}

void CopyEdge(ID3D12GraphicsCommandList* list, ID3D12Resource* edge,
              ID3D12Resource* color, uint32_t x, uint32_t y) {
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = color;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = edge;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, x, y, 0, &src, nullptr);
}
} // namespace

bool EdgeCoverage::Init(ID3D12Device* device) {
    if (!device) return false;
    if (device_.Get() == device) return pipeline_ != nullptr;
    device_ = device;
    pipeline_.Reset();
    root_.Reset();

    ComPtr<ID3DBlob> code, root_code;
    if (FAILED(D3DCompile(shader, sizeof shader - 1, "Reduced scene edge coverage", nullptr, nullptr,
                          "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr)))
        return false;

    D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}
    };
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 5};
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 2;
    desc.pParameters = params;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_code, nullptr)) ||
        FAILED(device->CreateRootSignature(0, root_code->GetBufferPointer(), root_code->GetBufferSize(),
                                           IID_PPV_ARGS(&root_))))
        return false;

    D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
    state.pRootSignature = root_.Get();
    state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    return SUCCEEDED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&pipeline_)));
}

bool EdgeCoverage::Prepare(Scratch& old, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    if (old.views && old.width == width && old.height == height && old.format == format) return true;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
        return false;

    Scratch next;
    next.width = width;
    next.height = height;
    next.format = format;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&next.views)))) return false;

    D3D12_HEAP_PROPERTIES memory{};
    memory.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC strip{};
    strip.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    strip.DepthOrArraySize = 1;
    strip.MipLevels = 1;
    strip.SampleDesc.Count = 1;
    strip.Format = format;
    strip.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    strip.Width = 1;
    strip.Height = height;
    if (FAILED(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &strip, write, nullptr,
                                                 IID_PPV_ARGS(&next.column))))
        return false;
    strip.Width = width;
    strip.Height = 1;
    if (FAILED(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &strip, write, nullptr,
                                                 IID_PPV_ARGS(&next.row))))
        return false;
    old = std::move(next);
    return true;
}

bool EdgeCoverage::Record(ID3D12GraphicsCommandList* list, Scratch& scratch, ID3D12Resource* color,
                          ID3D12Resource* depth, uint32_t width, uint32_t height,
                          float jitter_x, float jitter_y, bool reversed_depth) {
    if (!pipeline_ || !list || !color || !depth || width < 64 || height < 64 ||
        !std::isfinite(jitter_x) || !std::isfinite(jitter_y) || (!jitter_x && !jitter_y))
        return false;
    const auto eligible = [&](const D3D12_RESOURCE_DESC& image) {
        return image.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            image.Width >= width && image.Height >= height && image.DepthOrArraySize == 1 &&
            image.MipLevels == 1 && image.SampleDesc.Count == 1 &&
            !(image.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    };
    const auto c = color->GetDesc(), d = depth->GetDesc();
    if (!eligible(c) || !eligible(d) || d.Format != DXGI_FORMAT_R32_FLOAT) return false;
    // Match the bit-width and interpretation of the copied scene. In particular
    // an sRGB input or integer target must not be rewritten through a float UAV.
    switch (c.Format) {
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        break;
    default: return false;
    }
    if (!Prepare(scratch, width, height, c.Format)) return false;

    auto handle = scratch.views->GetCPUDescriptorHandleForHeapStart();
    const auto increment = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = c.Format;
    device_->CreateShaderResourceView(color, &srv, handle);
    handle.ptr += increment;
    srv.Format = d.Format;
    device_->CreateShaderResourceView(depth, &srv, handle);
    handle.ptr += increment;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = c.Format;
    device_->CreateUnorderedAccessView(scratch.column.Get(), nullptr, &uav, handle);
    handle.ptr += increment;
    device_->CreateUnorderedAccessView(scratch.row.Get(), nullptr, &uav, handle);

    const auto step = [](float jitter) -> int32_t { return (jitter > 0) - (jitter < 0); };
    struct Arguments {
        uint32_t width, height;
        int32_t x_step, y_step;
        uint32_t reversed;
    } args{width, height, step(jitter_x), step(jitter_y), reversed_depth ? 1u : 0u};

    ID3D12DescriptorHeap* heaps[] = {scratch.views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRootDescriptorTable(0, scratch.views->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRoot32BitConstants(1, 5, &args, 0);
    list->SetPipelineState(pipeline_.Get());
    list->Dispatch(2, 1, 1);

    D3D12_RESOURCE_BARRIER barriers[] = {
        Transition(color, read, copy_to),
        Transition(scratch.column.Get(), write, copy_from),
        Transition(scratch.row.Get(), write, copy_from),
    };
    list->ResourceBarrier(3, barriers);
    if (args.x_step) CopyEdge(list, scratch.column.Get(), color, args.x_step > 0 ? 0 : width - 1, 0);
    if (args.y_step) CopyEdge(list, scratch.row.Get(), color, 0, args.y_step > 0 ? 0 : height - 1);
    list->ResourceBarrier(3, std::array {
        Transition(color, copy_to, read),
        Transition(scratch.column.Get(), copy_from, write),
        Transition(scratch.row.Get(), copy_from, write),
    }.data());
    return true;
}

} // namespace na::scale
