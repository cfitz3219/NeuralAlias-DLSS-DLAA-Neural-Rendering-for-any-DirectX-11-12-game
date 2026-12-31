#include "sharpen_pipeline.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/dlss/scene_alpha.hpp"
#include "host_dx12/settings.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>

namespace na::j2::sharpen {
using Microsoft::WRL::ComPtr;

namespace {
#include "sharpen_programs_built.inc"
enum PSO : size_t { Options, Full, Packed49, Packed50, Packed100, Display,
                   OptionsKeepAlpha, FullKeepAlpha };
constexpr D3D12_SHADER_BYTECODE kShaders[] = {
    {kOptions, sizeof kOptions}, {kFull, sizeof kFull}, {kPacked49, sizeof kPacked49},
    {kPacked50, sizeof kPacked50}, {kPacked100, sizeof kPacked100},
    {kDisplay, sizeof kDisplay},
    {kOptionsKeepAlpha, sizeof kOptionsKeepAlpha}, {kFullKeepAlpha, sizeof kFullKeepAlpha},
};

bool Make(ID3D12Device* device, Pass& pass, PSO variant)
{
    if (!pass.attempted[variant]) {
        pass.attempted[variant] = true;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = pass.root.Get();
        pso.CS = kShaders[variant];
        if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pass.shaders[variant])))) pass.shaders[variant].Reset();
    }
    return pass.shaders[variant] != nullptr;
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

bool CanKeepAlpha(ID3D12Device* device, Pass& pass, uint32_t slots, ID3D12Resource* game_picture,
                  uint32_t w, uint32_t h, DXGI_FORMAT format)
{
    if (!device || !game_picture) return false;
    const D3D12_RESOURCE_DESC d = game_picture->GetDesc();
    if (d.Width != w || d.Height != h || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        dlss::scene_alpha::View(format) == DXGI_FORMAT_UNKNOWN) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, {}, {}}; // the alpha is read back through the output's own view
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
        !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) return false;
    return Init(device, pass, slots) && Make(device, pass, OptionsKeepAlpha) && Make(device, pass, FullKeepAlpha);
}

bool Record(ID3D12Device* device, Pass& pass, ID3D12GraphicsCommandList* list,
            ID3D12Resource* input, ID3D12Resource* output, uint32_t w, uint32_t h,
            uint32_t strength, DXGI_FORMAT fmt, uint32_t slot, uint32_t slots, Values values, bool keep_alpha)
{
    if (!device || !list || !input || !output || !strength || !w || !h || slot >= slots || !Init(device, pass, slots)) return false;
    const bool bounded = Bounded(fmt);
    const uint32_t pc = (std::min)(strength, settings::kMaxSharpenStrength);
    // The Debug menu's comparison (session only): AMD's RCAS as published, so without our colour, and never a packed
    // variant, which holds our own numbers.
    const bool stock = settings::Get().j2_sharpen_stock.load(std::memory_order_relaxed) != 0;
    const bool color = !stock && settings::Get().j2_color_contrast.load(std::memory_order_relaxed) != 0;
    PSO variant = Options;
    if (color && !bounded && pc >= 74) {
        variant = Full;
        if (fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
            if (pc == 74) variant = Packed49;
            else if (pc == 75) variant = Packed50;
            else if (pc == 150) variant = Packed100;
        }
    }
    if (values != Values::AsStored) variant = Display;
    if (variant != Options) {
        if (!Make(device, pass, variant)) { variant = Options; values = Values::AsStored; }
    }
    // The same program with the output's alpha left alone: Options and Full only, as the packed format holds none and
    // Display is for a finished picture, whose alpha no game reads.
    keep_alpha = keep_alpha && (variant == Options || variant == Full) && CanKeepAlpha(device, pass, slots, output, w, h, fmt);
    if (keep_alpha) {
        variant = variant == Options ? OptionsKeepAlpha : FullKeepAlpha;
        static eventlog::Edge edge;
        if (edge.Changed((int64_t(w) << 32) ^ (int64_t(h) << 8) ^ int64_t(fmt)))
            eventlog::Emit("scene_alpha", "upscaler=FSR3.1 kept by the sharpener, %ux%u format=%d", w, h, static_cast<int>(fmt));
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
    // One dial, two numbers (sharpen_edge_shader.inc). Strength 100 of 150, the slider's 67, is RCAS's own strength: the
    // gain doubles every 50 below and above it, and the last third eases 30 % more in and opens the halo limits with it.
    // Keep cmake/built_shaders.cmake's packed variants in step with these numbers.
    // Stock RCAS has AMD's own scale instead: its strongest at the slider's 100, a quarter of that at 0.
    const float upper = pc > 100 ? float(pc - 100) / 50.f : 0.f;
    const float gain = stock ? std::exp2(-2.f * float(settings::kMaxSharpenStrength - pc) / settings::kMaxSharpenStrength)
                             : std::exp2((float(pc) - 100.f) / 50.f) * (1.f + .30f * upper * upper);
    const float open = .5f * upper;
    struct Constants { float limit; uint32_t width, height; float gain, color; uint32_t flags; float open, unused; };
    static_assert(sizeof(Constants) == 8 * sizeof(uint32_t));
    const Constants constants{
        fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 65504.f : fmt == DXGI_FORMAT_R11G11B10_FLOAT ? 64512.f : D3D12_FLOAT32_MAX,
        w, h, gain, float(pc) / settings::kMaxSharpenStrength,
        (bounded ? 1u : 0u) | (color ? 0u : 2u) |
            (values == Values::Pq ? 8u : 0u) | (stock ? 16u : 0u), open, 0.f
    };
    list->SetComputeRoot32BitConstants(1, 8, &constants, 0);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    return true;
}

namespace {
std::atomic<bool> g_scene_linear{true};
std::atomic<uint64_t> g_scene_ms{0};
}
void NoteScene(DXGI_FORMAT f)
{
    g_scene_linear.store(f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS || f == DXGI_FORMAT_R11G11B10_FLOAT ||
                         f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R32G32B32A32_TYPELESS || f == DXGI_FORMAT_R32G32B32_FLOAT,
                         std::memory_order_relaxed);
    g_scene_ms.store(GetTickCount64(), std::memory_order_relaxed);
}
bool SceneNow()
{
    const uint64_t at = g_scene_ms.load(std::memory_order_relaxed);
    return at && GetTickCount64() - at < 500;
}
Values ValuesOf(DXGI_FORMAT picture, bool hdr)
{
    switch (color::ForStoredPicture(picture, hdr)) {
    case color::Encoding::scRGB: return Values::AsStored;
    case color::Encoding::HDR10: return Values::Pq;
    default: return g_scene_linear.load(std::memory_order_relaxed) ? Values::Srgb : Values::AsStored;
    }
}

bool RecordPicture(ID3D12Device* device, Picture& state, ID3D12GraphicsCommandList* list, ID3D12Resource* picture,
                   bool hdr, uint32_t slot, uint32_t slots)
{
    const uint32_t strength = settings::SharpenStrength(settings::Get().j2_sharpness.load(std::memory_order_relaxed));
    if (!strength || !device || !picture || !SceneNow() || slot >= slots) return false;
    if (state.pass.device && state.pass.device.Get() != device) state = {};
    const D3D12_RESOURCE_DESC d = picture->GetDesc();
    if (state.scratch) {
        const D3D12_RESOURCE_DESC have = state.scratch->GetDesc();
        if (have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) state.scratch.Reset(); // kept[] holds it for its work
    }
    if (!state.scratch) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC t{};
        t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        t.Width = d.Width; t.Height = d.Height;
        t.DepthOrArraySize = t.MipLevels = 1;
        t.Format = d.Format;
        t.SampleDesc.Count = 1;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&state.scratch))))
            return false;
        state.scratch->SetName(L"NeuralAlias sharpening of the full-size picture");
    }
    if (!Init(device, state.pass, slots)) return false;
    if (state.kept.size() < slots) state.kept.resize(slots);
    state.kept[slot] = state.scratch;
    const auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        return b;
    };
    constexpr auto Write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto From = D3D12_RESOURCE_STATE_COPY_SOURCE, To = D3D12_RESOURCE_STATE_COPY_DEST;
    auto b = barrier(picture, Write, From);
    list->ResourceBarrier(1, &b);
    list->CopyResource(state.scratch.Get(), picture);
    const D3D12_RESOURCE_BARRIER back[] = {barrier(picture, From, Write), barrier(state.scratch.Get(), To, Read)};
    list->ResourceBarrier(2, back);
    const bool ok = Record(device, state.pass, list, state.scratch.Get(), picture, static_cast<uint32_t>(d.Width), d.Height, strength,
                           color::ViewFormat(d.Format), slot, slots, ValuesOf(d.Format, hdr));
    D3D12_RESOURCE_BARRIER after[2] = {barrier(state.scratch.Get(), Read, To), {}};
    after[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    after[1].UAV.pResource = picture;
    list->ResourceBarrier(2, after);
    return ok;
}
}

