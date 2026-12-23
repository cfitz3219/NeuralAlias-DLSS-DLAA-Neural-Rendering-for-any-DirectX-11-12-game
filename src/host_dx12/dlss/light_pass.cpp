#include "host_dx12/dlss/light_pass.hpp"
#include "core/shader_cache.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>
#include <new>
#include <utility>

namespace na::dlss::light {
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT kSlots = 40;  // more than the backend's 32 evaluations that can still be on the GPU
constexpr UINT kViews = 7;   // t0..t4, u0, u1

constexpr char kHlsl[] = R"(
Texture2D<float4> t_color   : register(t0);
Texture2D<float>  t_depth   : register(t1);
Texture2D<float2> t_motion  : register(t2);
Texture2D<float4> t_history : register(t3); // xyz the picture so far (YCoCg, tone compressed), w how much stands behind it
Texture2D<float>  t_fresh   : register(t4); // 1: trust this frame's colour (nothing bound reads 0)
RWTexture2D<float4> u_out     : register(u0);
RWTexture2D<float4> u_history : register(u1);
SamplerState s_linear : register(s0);
cbuffer C : register(b0) {
    uint2 out_size; uint2 in_size;
    float2 jitter; float2 jitter_before;   // render pixels: a texel holds the scene at (its centre - jitter)
    float2 motion_scale; float exposure; uint flags;
};
#define FIRST 1u
#define HDR 2u
#define INVERTED 4u
#define MOTION_AT_OUTPUT 8u
#define MOTION_JITTERED 16u

static const float kSharp = 3.5;     // fall-off of a sample with its distance from the pixel's centre
static const float kSample = 3.0;    // weight of a sample that lies on the centre ...
static const float kMost = 12.0;     // ... against the most a history can have
static const float kSpread = 1.25;   // standard deviations of the nine samples a history may lie away from their mean
static const float kStill = 0.3;     // more room, as a share of their range, where nothing moves
static const float kDoubt = 0.3;     // weight a history loses for each standard deviation it was pulled back

float3 ToHistory(float3 c)
{
    if (any(isnan(c)) || any(isinf(c))) c = 0;
    c = max(c, 0);
    if (flags & HDR) { c *= exposure; c /= 1.0 + max(c.r, max(c.g, c.b)); }
    return float3(dot(c, float3(0.25, 0.5, 0.25)), 0.5 * (c.r - c.b), dot(c, float3(-0.25, 0.5, -0.25)));
}
float3 FromHistory(float3 h)
{
    float3 c = max(float3(h.x + h.y - h.z, h.x + h.z, h.x - h.y - h.z), 0);
    if (flags & HDR) c /= max(1.0 - max(c.r, max(c.g, c.b)), 1.0 / 4096.0) * exposure;
    return c;
}
// Catmull-Rom over 4x4 texels in five bilinear reads (its corners left out): a history read bilinearly every frame blurs.
float4 History(float2 at)
{
    const float2 size = float2(out_size), centre = floor(at - 0.5) + 0.5, f = at - centre;
    const float2 a = f * (-0.5 + f * (1.0 - 0.5 * f)), b = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 c = f * (0.5 + f * (2.0 - 1.5 * f)), d = f * f * (-0.5 + 0.5 * f), bc = b + c;
    const float2 lo = (centre - 1.0) / size, mid = (centre + c / bc) / size, hi = (centre + 2.0) / size;
    const float4 middle = t_history.SampleLevel(s_linear, mid, 0);
    float4 sum = middle * (bc.x * bc.y);
    sum += t_history.SampleLevel(s_linear, float2(mid.x, lo.y), 0) * (bc.x * a.y);
    sum += t_history.SampleLevel(s_linear, float2(lo.x, mid.y), 0) * (a.x * bc.y);
    sum += t_history.SampleLevel(s_linear, float2(hi.x, mid.y), 0) * (d.x * bc.y);
    sum += t_history.SampleLevel(s_linear, float2(mid.x, hi.y), 0) * (bc.x * d.y);
    return float4(sum.xyz / (bc.x * bc.y + bc.x * (a.y + d.y) + bc.y * (a.x + d.x)), middle.w);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= out_size)) return;
    const float2 scale = float2(in_size) / float2(out_size);
    const float2 place = (float2(id.xy) + 0.5) * scale; // the pixel's centre, in render pixels
    const int2 base = int2(floor(place + jitter)), last = int2(in_size) - 1;
    const float fall = kSharp / max(scale.x * scale.y, 0.0625); // a pixel of an upscaled picture is smaller than a sample's
    float3 sum = 0, mean = 0, square = 0, lo = 1e9, hi = -1e9;
    float weight = 0, best = 0, nearest = (flags & INVERTED) ? -1.0 : 2.0;
    int2 surface = clamp(base, 0, last);
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 p = clamp(base + int2(x, y), 0, last);
            const float3 c = ToHistory(t_color[p].rgb);
            const float2 off = float2(base + int2(x, y)) + 0.5 - jitter - place;
            const float w = exp(-fall * dot(off, off));
            sum += c * w; weight += w; best = max(best, w);
            mean += c; square += c * c; lo = min(lo, c); hi = max(hi, c);
            const float z = t_depth[p];
            if ((flags & INVERTED) ? z > nearest : z < nearest) { nearest = z; surface = p; }
        }
    const float3 now = sum / max(weight, 1e-6);
    mean /= 9.0;
    const float3 deviation = sqrt(max(square / 9.0 - mean * mean, 0));

    // Motion: from this frame's place to the one before, in output pixels.
    float2 motion;
    if (flags & MOTION_AT_OUTPUT) motion = t_motion[int2(clamp((float2(surface) + 0.5) / scale, 0, float2(out_size) - 1.0))] * motion_scale;
    else {
        motion = t_motion[surface] * motion_scale;
        if (flags & MOTION_JITTERED) motion -= jitter_before - jitter;
        motion /= scale;
    }
    const float2 from = float2(id.xy) + 0.5 + motion;
    float3 result = now;
    float behind = 0;
    if (!(flags & FIRST) && all(from > 0) && all(from < float2(out_size))) { // false for a motion that is not a number
        const float4 history = History(from);
        const float still = saturate(1.0 - 2.0 * length(motion));
        const float3 room = kStill * still * (hi - lo);
        const float3 kept = clamp(history.xyz, max(lo, mean - kSpread * deviation) - room, min(hi, mean + kSpread * deviation) + room);
        const float doubt = abs(history.x - kept.x) / max(deviation.x, 0.01);
        behind = min(history.w, kMost) * clamp(1.0 - kDoubt * doubt, 0.05, 1.0) * (1.0 - saturate(t_fresh[surface]));
        result = kept;
    }
    const float mine = kSample * best + 1e-3;
    result = lerp(result, now, mine / (behind + mine));
    u_history[id.xy] = float4(result, behind + mine);
    u_out[id.xy] = float4(FromHistory(result), 1);
}
)";

// The view of a texture as shaders read or write it; UNKNOWN: not one this pass takes.
DXGI_FORMAT ColorView(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: return f;
    }
}
DXGI_FORMAT DepthView(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return f;
    }
}
DXGI_FORMAT MotionView(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return f;
    }
}

struct Pass {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> history[2]; // both NON_PIXEL_SHADER_RESOURCE between recordings
    UINT stride = 0, next = 0, newest = 0;
    uint32_t w = 0, h = 0;
    float jitter[2]{};
    bool begun = false;
};
bool Compile(ComPtr<ID3DBlob>& code)
{
    ComPtr<ID3DBlob> err;
    return SUCCEEDED(::na::shader_cache::Compile(kHlsl, sizeof(kHlsl) - 1, "light_pass.hlsl", nullptr, nullptr, "main", "cs_5_0",
                                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err));
}
} // namespace

bool Prepare() { ComPtr<ID3DBlob> code; return Compile(code); }

void* Create(ID3D12Device* device, uint32_t out_w, uint32_t out_h)
{
    if (!device || !out_w || !out_h) return nullptr;
    auto* s = new (std::nothrow) Pass;
    if (!s) return nullptr;
    const auto fail = [&]() -> void* { delete s; return nullptr; };
    s->device = device;
    s->w = out_w;
    s->h = out_h;
    const D3D12_DESCRIPTOR_RANGE r[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 5}};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, r};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 12};
    D3D12_STATIC_SAMPLER_DESC smp{};
    smp.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s->root))) ||
        !Compile(code)) return fail();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = s->root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots * kViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s->pso))) || FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s->heap)))) return fail();
    s->stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC t{};
    t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    t.Width = out_w;
    t.Height = out_h;
    t.DepthOrArraySize = t.MipLevels = 1;
    t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    t.SampleDesc.Count = 1;
    t.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (auto& h : s->history)
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&h)))) return fail();
    return s;
}

void Destroy(void* pass) { delete static_cast<Pass*>(pass); }

bool Record(void* pass, ID3D12GraphicsCommandList* list, const EvalDesc& d, bool reset)
{
    auto* const s = static_cast<Pass*>(pass);
    if (!s || !list || !d.color || !d.depth || !d.motion || !d.output || d.out_w != s->w || d.out_h != s->h || !d.render_w || !d.render_h) return false;
    const DXGI_FORMAT out_view = ColorView(d.output->GetDesc().Format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{out_view, {}, {}};
    if (FAILED(s->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) return false;

    const UINT slot = s->next, before = s->newest, after = before ^ 1u;
    s->next = (s->next + 1) % kSlots;
    auto cpu = s->heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(slot) * kViews * s->stride;
    const auto read = [&](ID3D12Resource* r, DXGI_FORMAT f) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        v.Format = f;
        s->device->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += s->stride;
    };
    const auto write = [&](ID3D12Resource* r, DXGI_FORMAT f) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = f;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        s->device->CreateUnorderedAccessView(r, nullptr, &v, cpu);
        cpu.ptr += s->stride;
    };
    read(d.color, ColorView(d.color->GetDesc().Format));
    read(d.depth, DepthView(d.depth->GetDesc().Format));
    read(d.motion, MotionView(d.motion->GetDesc().Format));
    read(s->history[before].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
    read(d.bias_current_color, d.bias_current_color ? ColorView(d.bias_current_color->GetDesc().Format) : DXGI_FORMAT_R8_UNORM);
    write(d.output, out_view);
    write(s->history[after].Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
    auto gpu = s->heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(slot) * kViews * s->stride;

    D3D12_RESOURCE_BARRIER turn{};
    turn.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    turn.Transition = {s->history[after].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &turn);
    ID3D12DescriptorHeap* heaps[]{s->heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(s->root.Get());
    list->SetPipelineState(s->pso.Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    struct Constants { uint32_t out_w, out_h, in_w, in_h; float jitter[2], jitter_before[2], motion_scale[2], exposure; uint32_t flags; };
    static_assert(sizeof(Constants) == 12 * sizeof(uint32_t));
    const float exposure = d.exposure_scale / d.pre_exposure; // the history must not follow the game's changing pre-exposure
    const bool first = reset || !s->begun;
    const Constants c{d.out_w, d.out_h, d.render_w, d.render_h, {d.jitter_x, d.jitter_y}, {s->jitter[0], s->jitter[1]},
                      {d.mv_scale_x, d.mv_scale_y}, exposure > 0.f ? exposure : 1.f,
                      (first ? 1u : 0u) | (d.hdr ? 2u : 0u) | (d.depth_inverted ? 4u : 0u) | (d.mv_display_res ? 8u : 0u) | (d.mv_jittered ? 16u : 0u)};
    list->SetComputeRoot32BitConstants(1, 12, &c, 0);
    list->Dispatch((d.out_w + 7) / 8, (d.out_h + 7) / 8, 1);
    std::swap(turn.Transition.StateBefore, turn.Transition.StateAfter);
    D3D12_RESOURCE_BARRIER written{};
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    written.UAV.pResource = d.output;
    const D3D12_RESOURCE_BARRIER done[]{turn, written};
    list->ResourceBarrier(2, done);
    s->newest = after;
    s->jitter[0] = d.jitter_x;
    s->jitter[1] = d.jitter_y;
    s->begun = true;
    return true;
}
} // namespace na::dlss::light
