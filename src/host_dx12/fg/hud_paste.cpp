#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"

#include "host_dx12/color/color_space.hpp"

#include "core/first_setup.hpp"
#include "core/live_frame_gen.hpp"
#include "core/referee_belief.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::fg {
namespace {
// Every variant's program as bytes, made by the build. Compiled at a player's first level switch, the twelve held the game for
// 2.1 s (Call of Duty: WWII, 2026-12-29).
#include "hud_paste_programs_built.inc"

struct Program { const unsigned char* bytes; size_t size; };
#define NA_PROGRAM(name) Program{name, sizeof name}
struct Programs { Program plain, see_through, coverage, scaled; };
constexpr Programs kPrograms[HudPaste::kEncodings] = {
    {NA_PROGRAM(kPaste0Plain), NA_PROGRAM(kPaste0SeeThrough), NA_PROGRAM(kPaste0Coverage), NA_PROGRAM(kPaste0Scaled)},
    {NA_PROGRAM(kPaste1Plain), NA_PROGRAM(kPaste1SeeThrough), NA_PROGRAM(kPaste1Coverage), NA_PROGRAM(kPaste1Scaled)},
    {NA_PROGRAM(kPaste2Plain), NA_PROGRAM(kPaste2SeeThrough), NA_PROGRAM(kPaste2Coverage), NA_PROGRAM(kPaste2Scaled)},
};
#undef NA_PROGRAM
} // namespace

// What every paste on one device shares: made once, on a thread of its own, before a level or Frame Generation needs it.
struct HudPaste::Pipelines {
    struct Encoding { ComPtr<ID3D12PipelineState> plain, see_through, coverage, scaled; };
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    Encoding of[kEncodings];
    std::mutex making; // held while they are made
    std::atomic<bool> done{false};

    void Make(const char* where)
    {
        std::lock_guard<std::mutex> lock(making);
        if (done.load(std::memory_order_acquire)) return;
        const uint64_t began = GetTickCount64();
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 5}};
        D3D12_ROOT_PARAMETER p[2]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable = {2, ranges};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {0, 0, 8}; // w, h (and the scaled paste's output size, what it is given, the picture's shift and how much an interface may cover)
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sig, err;
        if (SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) &&
            SUCCEEDED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root)))) {
            const auto pipeline = [&](const Program& program, ComPtr<ID3D12PipelineState>& result) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = root.Get();
                pd.CS = {program.bytes, program.size};
                device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&result));
            };
            // One pipeline per picture encoding. The linear FP16 one (the proven rule) decides whether the pass is usable at
            // all; another one that failed only leaves its encoding or its kind unsupported, with the reason said.
            for (uint32_t e = 0; e < kEncodings; ++e) {
                pipeline(kPrograms[e].plain, of[e].plain);
                pipeline(kPrograms[e].see_through, of[e].see_through); // a failed one leaves that encoding the plain paste
                pipeline(kPrograms[e].coverage, of[e].coverage);
                pipeline(kPrograms[e].scaled, of[e].scaled); // a failed one leaves that encoding's HUD in DLSS's input
            }
        }
        na::eventlog::Emit("hud_paste", "%s on %s in %llu ms", of[kLinear].plain ? "ready" : "FAILED", where,
                           static_cast<unsigned long long>(GetTickCount64() - began));
        done.store(true, std::memory_order_release);
    }
};

namespace {
std::mutex g_shared_m;
std::vector<std::shared_ptr<HudPaste::Pipelines>> g_shared; // newest last; a program has one or two devices
} // namespace

std::shared_ptr<HudPaste::Pipelines> HudPaste::For(ID3D12Device* device, bool* fresh)
{
    std::lock_guard<std::mutex> lock(g_shared_m);
    *fresh = false;
    for (const auto& s : g_shared) if (s->device.Get() == device) return s;
    auto made = std::make_shared<Pipelines>();
    made->device = device;
    if (g_shared.size() >= 3) g_shared.erase(g_shared.begin());
    g_shared.push_back(made);
    *fresh = true;
    return made;
}

bool HudPaste::Prepared(ID3D12Device* device)
{
    if (!device) return false;
    bool fresh = false;
    const auto shared = For(device, &fresh);
    if (!fresh) return shared->done.load(std::memory_order_acquire);
    if (na::first_setup::InlineForTests().load(std::memory_order_relaxed)) { shared->Make("the caller's thread"); return true; }
    std::thread([shared] {
        na::dlss::BackgroundThreadInit(); // our own D3D12 work, never the game's
        shared->Make("a thread of its own");
    }).detach();
    return false;
}

void HudPaste::Forget()
{
    std::lock_guard<std::mutex> lock(g_shared_m);
    g_shared.clear();
}

bool HudPaste::Init(ID3D12Device* device, bool measure_coverage)
{
    if (made_) return true;
    if (!device) return false;
    bool fresh = false;
    const auto shared = For(device, &fresh);
    if (!shared->done.load(std::memory_order_acquire)) shared->Make("the caller's thread"); // or waits for the thread that is at it
    if (!shared->of[kLinear].plain) { // tried again from the beginning next time
        std::lock_guard<std::mutex> lock(g_shared_m);
        g_shared.erase(std::remove(g_shared.begin(), g_shared.end(), shared), g_shared.end());
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews * (kPages + (measure_coverage ? 1u + kPages : 0u)), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_))))
        return false;
    inc_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device_ = device;
    if (measure_coverage) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 2 * sizeof(uint32_t);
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
    made_ = shared;
    return true;
}

bool HudPaste::ScaledReady(uint32_t encoding) const { return made_ && encoding < kEncodings && made_->of[encoding].scaled; }

void HudPaste::Bind(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, ID3D12Resource* real, ID3D12Resource* hudfree,
                    uint32_t w, uint32_t h, DXGI_FORMAT view, uint32_t page, ID3D12Resource* output,
                    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uav, uint32_t ow, uint32_t oh, ID3D12Resource* drawn, ID3D12Resource* keep,
                    bool counted, float jitter_x, float jitter_y, Layer layer)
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
    D3D12_SHADER_RESOURCE_VIEW_DESC counts{};
    counts.Format = DXGI_FORMAT_R32_UINT;
    counts.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    counts.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    counts.Buffer.NumElements = 2;
    device_->CreateShaderResourceView(counted ? coverage_.Get() : nullptr, &counts, cpu);
    cpu.ptr += inc_;
    device_->CreateUnorderedAccessView(output, nullptr, &uav, cpu);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(made_->root.Get());
    list->SetPipelineState(pso);
    list->SetComputeRootDescriptorTable(0, gpu);
    const uint32_t k[5] = {w, h, ow, oh, (full ? 1u : 0u) | (counted ? 2u : 0u) | static_cast<uint32_t>(layer) << 2};
    const float shift[3] = {jitter_x, jitter_y, counted ? fglive::CoverLimit(.5f, referee::belief::InterfaceShare()) : 1.f};
    list->SetComputeRoot32BitConstants(1, 5, k, 0);
    list->SetComputeRoot32BitConstants(1, 3, shift, 5);
}

bool HudPaste::Record(ID3D12GraphicsCommandList* list, ID3D12Resource* generated, ID3D12Resource* real, ID3D12Resource* hudfree,
                      uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t slot, uint32_t encoding, Layer layer)
{
    if (!list || !generated || !real || !hudfree || !w || !h || encoding >= kEncodings || !made_ || !made_->of[encoding].plain) return false;
    const bool counted = coverage_ && made_->of[encoding].coverage;
    if (!counted && (layer == Layer::Whole || layer == Layer::Without)) return true;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = na::color::ViewFormat(format);
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    if (u.Format != asked_format_) { // can this card read the picture it writes?
        D3D12_FEATURE_DATA_FORMAT_SUPPORT s{u.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        reads_back_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s)) && (s.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
        asked_format_ = u.Format;
        na::eventlog::Emit("fg_hud_paste", "format=%u rule=\"%s\"", unsigned(u.Format), reads_back_ && made_->of[encoding].see_through ?
                           "the world goes on moving behind a see-through interface" : "the interface is laid on as drawn");
    }
    D3D12_RESOURCE_BARRIER turn{};
    turn.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    turn.Transition = {coverage_.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    if (counted) { // this very picture's own count, as in RecordScaled
        Count(list, real, hudfree, w, h, format, encoding, kPages + 1 + slot % kPages);
        list->ResourceBarrier(1, &turn);
    }
    Bind(list, (reads_back_ && made_->of[encoding].see_through ? made_->of[encoding].see_through : made_->of[encoding].plain).Get(), real, hudfree, w, h, u.Format, slot % kPages, generated, u,
         0, 0, nullptr, nullptr, counted, 0.f, 0.f, layer);
    // The runtime's last writes to `generated` must land before ours.
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = generated;
    list->ResourceBarrier(1, &b);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    list->ResourceBarrier(1, &b);
    if (counted) {
        std::swap(turn.Transition.StateBefore, turn.Transition.StateAfter);
        list->ResourceBarrier(1, &turn);
    }
    return true;
}

bool HudPaste::RecordScaled(ID3D12GraphicsCommandList* list, ID3D12Resource* output, ID3D12Resource* real, ID3D12Resource* hudfree,
                            uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, DXGI_FORMAT format, uint32_t slot, uint32_t encoding,
                            ID3D12Resource* drawn, ID3D12Resource* keep, float jitter_x, float jitter_y)
{
    if (!list || !output || !real || !hudfree || !w || !h || !ow || !oh || !ScaledReady(encoding)) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = na::color::ViewFormat(format);
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    const diag::crumbs::Scope crumb(list, "NeuralAlias interface laid back");
    const bool counted = coverage_ && made_->of[encoding].coverage && (jitter_x != 0.f || jitter_y != 0.f);
    D3D12_RESOURCE_BARRIER turn{};
    turn.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    turn.Transition = {coverage_.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    if (counted) { // this very picture's own count, read by the paste below on the card
        Count(list, real, hudfree, w, h, real->GetDesc().Format, encoding, kPages + 1 + slot % kPages);
        list->ResourceBarrier(1, &turn);
    }
    Bind(list, made_->of[encoding].scaled.Get(), real, hudfree, w, h, u.Format, slot % kPages, output, u, ow, oh, drawn, keep, counted, jitter_x, jitter_y);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = output; // DLSS's writes land before ours
    list->ResourceBarrier(1, &b);
    list->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    list->ResourceBarrier(1, &b);
    if (counted) {
        std::swap(turn.Transition.StateBefore, turn.Transition.StateAfter);
        list->ResourceBarrier(1, &turn);
    }
    return true;
}

void HudPaste::Count(ID3D12GraphicsCommandList* list, ID3D12Resource* real, ID3D12Resource* hudfree, uint32_t w, uint32_t h,
                     DXGI_FORMAT format, uint32_t encoding, uint32_t page)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R32_UINT;
    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = 2;
    Bind(list, made_->of[encoding].coverage.Get(), real, hudfree, w, h, na::color::ViewFormat(format), page, coverage_.Get(), u);
    list->Dispatch(1, 1, 1);
}

bool HudPaste::MeasureCoverage(ID3D12GraphicsCommandList* list, ID3D12Resource* real, ID3D12Resource* hudfree,
                               uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t encoding)
{
    if (!list || !real || !hudfree || !w || !h || encoding >= kEncodings || !made_ || !made_->of[encoding].coverage || !coverage_readback_) return false;
    const diag::crumbs::Scope crumb(list, "NeuralAlias interface measured");
    Count(list, real, hudfree, w, h, format, encoding, kPages);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {coverage_.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(coverage_readback_.Get(), 0, coverage_.Get(), 0, 2 * sizeof(uint32_t));
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list->ResourceBarrier(1, &b);
    return true;
}

bool HudPaste::ReadCoverage(uint32_t& hits, uint32_t* strong, uint32_t* there, uint32_t* lost) const
{
    void* data = nullptr;
    const D3D12_RANGE bytes{0, 2 * sizeof(uint32_t)}, none{0, 0};
    if (!coverage_readback_ || FAILED(coverage_readback_->Map(0, &bytes, &data))) return false;
    const uint32_t both = static_cast<const uint32_t*>(data)[0], detail = static_cast<const uint32_t*>(data)[1];
    hits = both & 0xFFFFu;
    if (strong) *strong = both >> 16;
    if (there) *there = detail & 0xFFFFu;
    if (lost) *lost = detail >> 16;
    coverage_readback_->Unmap(0, &none);
    return hits <= kCoverageSamples;
}

} // namespace na::fg
