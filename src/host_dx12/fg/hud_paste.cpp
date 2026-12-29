#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"

#include "host_dx12/color/color_space.hpp"

#include <d3dcompiler.h>
#include <string>
#include "core/see_through.hpp"
#include "core/shader_cache.hpp"

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;

namespace na::fg {
namespace {
// 16x16 threads; the HUD flag of an 18x18 tile (one-pixel apron) is computed once into shared
// memory, then each pixel looks at its 3x3 neighbourhood. Same rule as the CPU reference.
constexpr char kShader[] = R"(
Texture2D<float4> real_frame : register(t0);
Texture2D<float4> hud_free : register(t1);
Texture2D<float4> full_drawn : register(t2); // the interface drawn again at ow x oh (native11/full_hud), with `full` set
Texture2D<float4> full_keep : register(t3);  // the share of the picture under it that stays visible
cbuffer K : register(b0) { uint w, h, ow, oh, full; }; // the drawn picture's size (and the scaled paste's output size)
// NA_PICTURE (na::color::ShaderMode): 2 linear FP16 (the proven rule), 0 SDR display-encoded
// (the stored value is already in display terms), 1 PQ (decoded to the linear scale of mode 2).
#if NA_PICTURE == 0
float3 display(float3 c) { return saturate(c); }
#elif NA_PICTURE == 1
float3 linear80(float3 e)
{
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(saturate(e), 1.0 / m2);
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1) * 125.0;
}
float3 display(float3 c) { return min(pow(max(linear80(c), 0.0), 1.0 / 2.2), 1.0); }
#else
float3 display(float3 c) { return min(pow(max(c, 0.0), 1.0 / 2.2), 1.0); }
#endif
float changed(int2 p)
{
    if (p.x < 0 || p.y < 0 || p.x >= int(w) || p.y >= int(h)) return 0;
    float3 d = abs(display(real_frame[p].rgb) - display(hud_free[p].rgb));
    return max(d.r, max(d.g, d.b));
}
uint hud_at(int2 p) { return changed(p) > 4.0 / 255.0 ? 1u : 0u; }
#if MEASURE_COVERAGE
RWBuffer<uint> coverage : register(u0);
groupshared uint hits;
[numthreads(16, 16, 1)]
void main(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    if (gi == 0) hits = 0;
    GroupMemoryBarrierWithGroupSync();
    uint count = 0;
    [unroll] for (uint y = 0; y < 2; ++y)
        [unroll] for (uint x = 0; x < 2; ++x) {
            uint2 cell = tid.xy * 2 + uint2(x, y);
            int2 p = (2 * cell + 1) * uint2(w, h) / 64;
            float most = 0;
            [unroll] for (int dy = -1; dy <= 1; ++dy)
                [unroll] for (int dx = -1; dx <= 1; ++dx)
                    most = max(most, changed(p + int2(dx, dy))); // the paste restores the same one-pixel neighbourhood
            // Upper half: where it is changed so much that the scaled paste lays the drawn pixel itself on.
            count += (most > 4.0 / 255.0 ? 1u : 0u) + (most > 0.2 ? 0x10000u : 0u);
        }
    if (count) InterlockedAdd(hits, count);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) coverage[0] = hits;
}
#elif SCALED
// The smaller window: `generated` is the DLSS picture at the full size (ow x oh); the pair is at the drawn size (w x h).
// Where the drawn picture differs from its HUD-free one (the same rule, widened by one pixel), its interface is laid
// over DLSS's picture, scaled up with Catmull-Rom clamped to its four nearest pixels (edges kept, no ringing).
// Only what the interface CHANGED is laid on where it changed little (a tint, a flash, a faint shade over the whole
// screen): laying the drawn pixel itself there brought the small, jittered, not upscaled scene back with it, and the whole
// picture trembled for as long as the effect lasted. Text and panels change much and are laid on as they are.
RWTexture2D<float4> generated : register(u0);
SamplerState linear_clamp : register(s0);
float4 sharp(float2 uv)
{
    float2 size = float2(w, h);
    float2 sp = uv * size;
    float2 t1 = floor(sp - 0.5) + 0.5;
    float2 f = sp - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t12 = (t1 + w2 / w12) / size, t0 = (t1 - 1.0) / size, t3 = (t1 + 2.0) / size;
    float4 r = real_frame.SampleLevel(linear_clamp, float2(t12.x, t0.y), 0) * (w12.x * w0.y) +
               real_frame.SampleLevel(linear_clamp, float2(t0.x, t12.y), 0) * (w0.x * w12.y) +
               real_frame.SampleLevel(linear_clamp, t12, 0) * (w12.x * w12.y) +
               real_frame.SampleLevel(linear_clamp, float2(t3.x, t12.y), 0) * (w3.x * w12.y) +
               real_frame.SampleLevel(linear_clamp, float2(t12.x, t3.y), 0) * (w12.x * w3.y);
    r /= w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    int2 b = int2(floor(sp - 0.5));
    int2 lo = clamp(b, int2(0, 0), int2(w - 1, h - 1)), hi = clamp(b + 1, int2(0, 0), int2(w - 1, h - 1));
    float4 a = real_frame[lo], c = real_frame[int2(hi.x, lo.y)], d = real_frame[int2(lo.x, hi.y)], e = real_frame[hi];
    return clamp(r, min(min(a, c), min(d, e)), max(max(a, c), max(d, e)));
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= ow || id.y >= oh) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(ow, oh);
    float2 sp = uv * float2(w, h) - 0.5;
    int2 b = int2(floor(sp));
    float2 f = sp - float2(b);
    // The flags of the 4x4 drawn pixels around this point, then each of the four nearest widened by one pixel.
    uint flag[16];
    [unroll] for (int i = 0; i < 16; ++i) flag[i] = hud_at(b + int2(i % 4 - 1, i / 4 - 1));
    float m[4];
    [unroll] for (int k = 0; k < 4; ++k) {
        int cx = k % 2 + 1, cy = k / 2 + 1;
        uint any = 0;
        [unroll] for (int dy = -1; dy <= 1; ++dy)
            [unroll] for (int dx = -1; dx <= 1; ++dx) any |= flag[(cy + dy) * 4 + cx + dx];
        m[k] = float(any);
    }
    float cover = lerp(lerp(m[0], m[1], f.x), lerp(m[2], m[3], f.x), f.y);
    if (cover <= 0.0) return;
    float4 finished = generated[id.xy];
    float3 below = hud_free.SampleLevel(linear_clamp, uv, 0).rgb;
    if (full) {
        // What the game drew small around this pixel, and our full-size one averaged to about that size: where they do
        // not agree, the second run went differently (a draw left out, a shader that counts pixels) and is not used.
        float3 least = 1e9, most = -1e9, mean = 0;
        [unroll] for (int n = 0; n < 9; ++n) {
            int2 o = int2(n % 3 - 1, n / 3 - 1);
            float3 s = display(real_frame[clamp(int2(uv * float2(w, h)) + o, int2(0, 0), int2(w - 1, h - 1))].rgb);
            least = min(least, s); most = max(most, s);
            mean += display(full_drawn[clamp(int2(id.xy) + o, int2(0, 0), int2(ow - 1, oh - 1))].rgb);
        }
        mean /= 9.0;
        // A thin stroke over an edge of the scene can fall between the small picture's pixels: one ring wider before the
        // full-size pixel is given up, or single pixels of a letter go missing.
        if (any(mean < least - 0.12) || any(mean > most + 0.12)) {
            [unroll] for (int r = 0; r < 16; ++r) {
                int2 o = r < 5 ? int2(r - 2, -2) : r < 10 ? int2(r - 7, 2) : r < 13 ? int2(-2, r - 11) : int2(2, r - 14);
                float3 s = display(real_frame[clamp(int2(uv * float2(w, h)) + o, int2(0, 0), int2(w - 1, h - 1))].rgb);
                least = min(least, s); most = max(most, s);
            }
        }
        if (all(mean >= least - 0.12) && all(mean <= most + 0.12)) {
            float3 whole = full_drawn[id.xy].rgb + full_keep[id.xy].rgb * (finished.rgb - below);
            generated[id.xy] = float4(max(whole, 0.0), finished.a);
            return;
        }
    }
    float4 drawn = sharp(uv);
    float3 change = abs(display(drawn.rgb) - display(below));
    float solid = smoothstep(0.10, 0.30, max(change.r, max(change.g, change.b)));
    float3 laid = lerp(max(finished.rgb + drawn.rgb - below, 0.0), drawn.rgb, solid);
    generated[id.xy] = float4(lerp(finished.rgb, laid, cover), lerp(finished.a, drawn.a, cover));
}
#else
// SEE_THROUGH: what shows through the interface comes from the generated picture (core/see_through.hpp), so the world
// goes on moving behind glass, a tint or a flash. Without it (a format the card cannot read back) the drawn pixel stays.
RWTexture2D<float4> generated : register(u0);
#define NA_DRAWN(p) real_frame[p].rgb
#define NA_BELOW(p) hud_free[p].rgb
#if SEE_THROUGH
)";
constexpr char kShaderEnd[] = R"(
#endif
groupshared uint flags[18 * 18];
[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    int2 origin = int2(gid.xy) * 16 - 1;
    for (uint i = gi; i < 18 * 18; i += 256) flags[i] = hud_at(origin + int2(i % 18, i / 18));
    GroupMemoryBarrierWithGroupSync();
    uint2 p = gid.xy * 16 + tid.xy;
    if (p.x >= w || p.y >= h) return;
    uint any = 0;
    [unroll] for (int dy = 0; dy < 3; ++dy)
        [unroll] for (int dx = 0; dx < 3; ++dx) any |= flags[(tid.y + dy) * 18 + tid.x + dx];
    if (!any) return;
#if SEE_THROUGH
    generated[p] = float4(laid_over(int2(p), int2(w, h), generated[p].rgb), real_frame[p].a);
#else
    generated[p] = real_frame[p];
#endif
}
#endif
)";
} // namespace

bool HudPaste::Init(ID3D12Device* device, bool measure_coverage)
{
    if (pso_) return true;
    if (!device) return false;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 4}};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable = {2, ranges};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants = {0, 0, 5}; // w, h (and the scaled paste's output size, and whether the full-size interface is given)
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root_))))
        return false;
    const std::string shader = std::string(kShader) + na::see_through::kSeeThroughHlsl + kShaderEnd;
    // One pipeline per picture encoding. The linear FP16 one (the proven rule) decides whether the
    // pass is usable at all; a failed SDR or PQ variant only leaves that encoding unsupported
    // (its pictures are then not shown, with the reason, as before this change).
    ComPtr<ID3D12PipelineState> made[kEncodings];
    for (uint32_t e = 0; e < kEncodings; ++e) {
        char mode[2] = {char('0' + e), 0};
        auto compile = [&](bool measure, ComPtr<ID3D12PipelineState>& result, bool scaled = false, bool see_through = false) {
            const D3D_SHADER_MACRO defines[] = {{"NA_PICTURE", mode}, {"MEASURE_COVERAGE", measure ? "1" : "0"}, {"SCALED", scaled ? "1" : "0"}, {"SEE_THROUGH", see_through ? "1" : "0"}, {nullptr, nullptr}};
            code.Reset();
            err.Reset();
            if (FAILED(::na::shader_cache::Compile(shader.data(), shader.size(), "hud_paste", defines, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
                return;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = root_.Get();
            pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&result));
        };
        compile(false, made[e]);
        compile(false, see_through_[e], false, true); // a failed one leaves that encoding the plain paste
        if (measure_coverage) compile(true, coverage_pso_[e]);
        compile(false, scaled_[e], true); // the smaller window's paste (a failed one leaves that encoding's HUD in DLSS's input)
    }
    if (!made[kLinear]) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews * (kPages + (measure_coverage ? 1u : 0u)), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_))))
        return false;
    inc_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device_ = device;
    for (uint32_t e = 0; e < kEncodings; ++e) variants_[e] = made[e];
    if (measure_coverage) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = sizeof(uint32_t);
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&coverage_)))) {
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&coverage_readback_));
        }
    }
    pso_ = made[kLinear];
    return true;
}

void HudPaste::Bind(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, ID3D12Resource* real, ID3D12Resource* hudfree,
                    uint32_t w, uint32_t h, DXGI_FORMAT view, uint32_t page, ID3D12Resource* output,
                    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uav, uint32_t ow, uint32_t oh, ID3D12Resource* drawn, ID3D12Resource* keep)
{
    auto cpu = heap_->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(page) * kViews * inc_;
    auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += UINT64(page) * kViews * inc_;
    const bool full = drawn && keep;
    ID3D12Resource* srvs[4] = {real, hudfree, full ? drawn : nullptr, full ? keep : nullptr}; // the last two may be empty views
    for (ID3D12Resource* r : srvs) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = r && r == keep ? DXGI_FORMAT_R8G8B8A8_UNORM : view;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(r, &v, cpu);
        cpu.ptr += inc_;
    }
    device_->CreateUnorderedAccessView(output, nullptr, &uav, cpu);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root_.Get());
    list->SetPipelineState(pso);
    list->SetComputeRootDescriptorTable(0, gpu);
    const uint32_t k[5] = {w, h, ow, oh, full ? 1u : 0u};
    list->SetComputeRoot32BitConstants(1, 5, k, 0);
}

bool HudPaste::Record(ID3D12GraphicsCommandList* list, ID3D12Resource* generated, ID3D12Resource* real, ID3D12Resource* hudfree,
                      uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t slot, uint32_t encoding)
{
    if (!list || !generated || !real || !hudfree || !w || !h || encoding >= kEncodings || !variants_[encoding]) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = na::color::ViewFormat(format);
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (u.Format != asked_format_) { // can this card read the picture it writes?
        D3D12_FEATURE_DATA_FORMAT_SUPPORT s{u.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        reads_back_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s)) && (s.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
        asked_format_ = u.Format;
        na::eventlog::Emit("fg_hud_paste", "format=%u rule=\"%s\"", unsigned(u.Format), reads_back_ && see_through_[encoding] ?
                           "the world goes on moving behind a see-through interface" : "the interface is laid on as drawn");
    }
    Bind(list, (reads_back_ && see_through_[encoding] ? see_through_ : variants_)[encoding].Get(), real, hudfree, w, h, u.Format, slot % kPages, generated, u);
    // The runtime's last writes to `generated` must land before ours.
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = generated;
    list->ResourceBarrier(1, &b);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    list->ResourceBarrier(1, &b);
    return true;
}

bool HudPaste::RecordScaled(ID3D12GraphicsCommandList* list, ID3D12Resource* output, ID3D12Resource* real, ID3D12Resource* hudfree,
                            uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, DXGI_FORMAT format, uint32_t slot, uint32_t encoding,
                            ID3D12Resource* drawn, ID3D12Resource* keep)
{
    if (!list || !output || !real || !hudfree || !w || !h || !ow || !oh || encoding >= kEncodings || !scaled_[encoding]) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = na::color::ViewFormat(format);
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    const diag::crumbs::Scope crumb(list, "NeuralAlias interface laid back");
    Bind(list, scaled_[encoding].Get(), real, hudfree, w, h, u.Format, slot % kPages, output, u, ow, oh, drawn, keep);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = output; // DLSS's writes land before ours
    list->ResourceBarrier(1, &b);
    list->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    list->ResourceBarrier(1, &b);
    return true;
}

bool HudPaste::MeasureCoverage(ID3D12GraphicsCommandList* list, ID3D12Resource* real, ID3D12Resource* hudfree,
                               uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t encoding)
{
    if (!list || !real || !hudfree || !w || !h || encoding >= kEncodings || !coverage_pso_[encoding] || !coverage_readback_) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_UINT;
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = 1;
    const diag::crumbs::Scope crumb(list, "NeuralAlias interface measured");
    Bind(list, coverage_pso_[encoding].Get(), real, hudfree, w, h, na::color::ViewFormat(format), kPages, coverage_.Get(), u);
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {coverage_.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(coverage_readback_.Get(), 0, coverage_.Get(), 0, sizeof(uint32_t));
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list->ResourceBarrier(1, &b);
    return true;
}

bool HudPaste::ReadCoverage(uint32_t& hits, uint32_t* strong) const
{
    void* data = nullptr;
    const D3D12_RANGE bytes{0, sizeof(uint32_t)}, none{0, 0};
    if (!coverage_readback_ || FAILED(coverage_readback_->Map(0, &bytes, &data))) return false;
    const uint32_t both = *static_cast<const uint32_t*>(data);
    hits = both & 0xFFFFu;
    if (strong) *strong = both >> 16;
    coverage_readback_->Unmap(0, &none);
    return hits <= kCoverageSamples;
}

} // namespace na::fg
