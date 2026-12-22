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
                   OptionsAlphaBeside, FullAlphaBeside, OptionsAlphaUnder, FullAlphaUnder };
constexpr D3D12_SHADER_BYTECODE kShaders[] = {
    {kOptions, sizeof kOptions}, {kFull, sizeof kFull}, {kPacked49, sizeof kPacked49},
    {kPacked50, sizeof kPacked50}, {kPacked100, sizeof kPacked100},
    {kDisplay, sizeof kDisplay},
    {kOptionsAlphaBeside, sizeof kOptionsAlphaBeside}, {kFullAlphaBeside, sizeof kFullAlphaBeside},
    {kOptionsAlphaUnder, sizeof kOptionsAlphaUnder}, {kFullAlphaUnder, sizeof kFullAlphaUnder},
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
    const D3D12_DESCRIPTOR_RANGE game{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0}; // GameAlpha, only set when used
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2, ranges};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 8};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &game};
    const D3D12_ROOT_SIGNATURE_DESC root{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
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

bool CanCarry(ID3D12Device* device, Pass& pass, uint32_t slots, GameAlpha alpha, ID3D12Resource* output,
              uint32_t w, uint32_t h, DXGI_FORMAT format)
{
    if (!device || !alpha.picture || !output) return false;
    const D3D12_RESOURCE_DESC d = alpha.picture->GetDesc();
    if (d.Width != w || d.Height != h || dlss::scene_alpha::View(d.Format) == DXGI_FORMAT_UNKNOWN ||
        dlss::scene_alpha::View(format) == DXGI_FORMAT_UNKNOWN) return false;
    const bool under = alpha.picture == output;
    if (under) { // read back through the output's own view
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, {}, {}};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
            !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) return false;
    }
    return Init(device, pass, slots) && Make(device, pass, under ? OptionsAlphaUnder : OptionsAlphaBeside) &&
           Make(device, pass, under ? FullAlphaUnder : FullAlphaBeside);
}

bool Record(ID3D12Device* device, Pass& pass, ID3D12GraphicsCommandList* list,
            ID3D12Resource* input, ID3D12Resource* output, uint32_t w, uint32_t h,
            uint32_t strength, DXGI_FORMAT fmt, uint32_t slot, uint32_t slots, Values values, GameAlpha alpha)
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
    }
    if (values != Values::AsStored) variant = Display;
    if (variant != Options) {
        if (!Make(device, pass, variant)) { variant = Options; values = Values::AsStored; }
    }
    // The same program with the game's alpha: Options and Full only, as the packed format holds none and Display is for a
    // finished picture, whose alpha no game reads.
    const bool carry = values == Values::AsStored && CanCarry(device, pass, slots, alpha, output, w, h, fmt);
    const bool under = carry && alpha.picture == output;
    if (carry) variant = variant == Options ? (under ? OptionsAlphaUnder : OptionsAlphaBeside)
                                            : (under ? FullAlphaUnder : FullAlphaBeside);
    if (carry) {
        static eventlog::Edge edge;
        if (edge.Changed((int64_t(w) << 32) ^ (int64_t(h) << 8) ^ (int64_t(fmt) << 1) ^ (under ? 1 : 0)))
            eventlog::Emit("scene_alpha", "carried by the sharpener (%s), %ux%u format=%d", under ? "over the game's picture" : "from the game's picture",
                           w, h, static_cast<int>(fmt));
    }
    const UINT game_at = 2 * slots + slot; // after the pairs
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
    if (carry && !under) {
        srv.Format = dlss::scene_alpha::View(alpha.picture->GetDesc().Format);
        auto handle = pass.heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(game_at) * pass.stride;
        device->CreateShaderResourceView(alpha.picture, &srv, handle);
    }
    ID3D12DescriptorHeap* heaps[]{pass.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(pass.root.Get());
    list->SetPipelineState(pass.shaders[variant].Get());
    list->SetComputeRootDescriptorTable(0, gpu);
    if (carry && !under) {
        auto game = pass.heap->GetGPUDescriptorHandleForHeapStart();
        game.ptr += UINT64(game_at) * pass.stride;
        list->SetComputeRootDescriptorTable(2, game);
    }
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
        (bounded ? 1u : 0u) | (color ? 0u : 2u) |
            (values == Values::Pq ? 8u : 0u), grain_gain, edge_step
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

