#include "host_dx12/dlss/scene_alpha.hpp"
#include "core/shader_cache.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstring>

namespace na::dlss::scene_alpha {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT kSlots = 64; // more than the backend's 32 evaluations that can still be on the GPU

constexpr char kHlsl[] = R"(
Texture2D<float4> t_game : register(t0);
RWTexture2D<float4> u_out : register(u0);
SamplerState s_linear : register(s0);
cbuffer C : register(b0) { uint2 out_size; uint2 in_size; float2 jitter; float2 texture_size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    float a;
    if (all(out_size == in_size)) a = t_game[id.xy].a;
    else {
        // A texel holds the scene at (its centre - jitter); inside the part of the texture the frame uses.
        const float2 at = (float2(id.xy) + 0.5) * float2(in_size) / float2(out_size) + jitter;
        a = t_game.SampleLevel(s_linear, clamp(at, 0.5, float2(in_size) - 0.5) / texture_size, 0).a;
    }
    u_out[id.xy] = float4(u_out[id.xy].rgb, a);
})";

struct State {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride = 0, next = 0;
    bool tried = false, ok = false;
};
State& S() { static State s; return s; }

bool Init(State& s, ID3D12Device* device)
{
    if (s.tried && s.device.Get() == device) return s.ok;
    s = State{};
    s.tried = true;
    s.device = device;
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    r[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, r};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 8};
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s.root)))) return false;
    if (FAILED(::na::shader_cache::Compile(kHlsl, sizeof(kHlsl) - 1, "scene_alpha.hlsl", nullptr, nullptr, "main", "cs_5_0",
                                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = s.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s.pso)))) return false;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.heap)))) return false;
    s.stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s.ok = true;
    return true;
}
} // namespace

bool Record(ID3D12GraphicsCommandList* list, const EvalDesc& d, const char** why)
{
    *why = "";
    if (!list || !d.color || !d.output) return false;
    const auto game = d.color->GetDesc(), out = d.output->GetDesc();
    const DXGI_FORMAT in_view = View(game.Format), out_view = View(out.Format);
    if (in_view == DXGI_FORMAT_UNKNOWN || out_view == DXGI_FORMAT_UNKNOWN) return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) { *why = "no device"; return false; }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{out_view, {}, {}};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
        *why = "this graphics card cannot read the output's format back";
        return false;
    }
    State& s = S();
    if (!Init(s, device.Get())) { *why = "the pass could not be made"; return false; }
    const UINT slot = s.next;
    s.next = (s.next + 1) % kSlots;
    auto cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(slot) * 2 * s.stride;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = in_view;
    device->CreateShaderResourceView(d.color, &sv, cpu);
    cpu.ptr += s.stride;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = out_view;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(d.output, nullptr, &uv, cpu);
    auto gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(slot) * 2 * s.stride;

    D3D12_RESOURCE_BARRIER written{};
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    written.UAV.pResource = d.output;
    list->ResourceBarrier(1, &written); // the upscaler's own writes first
    ID3D12DescriptorHeap* heaps[]{s.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(s.root.Get());
    list->SetPipelineState(s.pso.Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    struct Constants { uint32_t out_w, out_h, in_w, in_h; float jitter_x, jitter_y, texture_w, texture_h; };
    static_assert(sizeof(Constants) == 8 * sizeof(uint32_t));
    const Constants c{d.out_w, d.out_h, d.render_w, d.render_h, d.jitter_x, d.jitter_y,
                      static_cast<float>(game.Width), static_cast<float>(game.Height)};
    list->SetComputeRoot32BitConstants(1, 8, &c, 0);
    list->Dispatch((d.out_w + 7) / 8, (d.out_h + 7) / 8, 1);
    list->ResourceBarrier(1, &written);
    return true;
}

void Release() { S() = State{}; }
} // namespace na::dlss::scene_alpha
