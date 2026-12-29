#include "host_dx12/j2/late_overlays12.hpp"

#include "core/late_overlay.hpp"
#include "core/shader_cache.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/observe/late_pipelines.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/observe/texture_operation.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using neural_alias::LateAnswer;
using na::observe::LateDraw;

namespace na::j2::late_overlays12 {
namespace {

constexpr UINT kMost = 4;              // pictures averaged
constexpr uint64_t kKeepPresents = 16; // what a list in flight may still read lives on this long
constexpr UINT kLists = 8, kPairs = neural_alias::kLateDraws + 50;
constexpr DXGI_FORMAT kColour = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr D3D12_RESOURCE_STATES RT = D3D12_RESOURCE_STATE_RENDER_TARGET, PS = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;

// The programs of native11/late_overlays.cpp, word for word.
constexpr char kSource[] = R"(
Texture2D<float> before : register(t0);
Texture2D<float> now : register(t1);
Texture2D<uint2> marks : register(t2);
Texture2DArray<float4> layer : register(t3);
cbuffer K : register(b0) { uint count; uint bits; uint less_is_nearer; uint pad; };
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 ps_cut(float4 pos : SV_Position) : SV_Target
{
    int3 p = int3(pos.xy, 0);
    float a = before.Load(p), b = now.Load(p);
    if (!(less_is_nearer ? b < a : b > a)) discard;
    return 0;
}
float ps_depth(float4 pos : SV_Position) : SV_Depth { return before.Load(int3(pos.xy, 0)); }
void ps_bit(float4 pos : SV_Position) { if (!(marks.Load(int3(pos.xy, 0)).g & bits)) discard; }
float4 ps_lay(float4 pos : SV_Position) : SV_Target
{
    float4 s = 0;
    for (uint i = 0; i < count; ++i) s += layer.Load(int4(pos.xy, i, 0));
    if (!any(s)) discard;
    return s / count;
}
)";

struct State {
    std::mutex m;
    ID3D12Device* owner = nullptr; // identity only
    bool broken = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3DBlob> vs, ps_lay, ps_bit, ps_depth;
    ComPtr<ID3D12PipelineState> cut, bit[8], fill;                        // bit, fill: for marks_format
    DXGI_FORMAT marks_format = DXGI_FORMAT_UNKNOWN;                       // the layer's depth and stencil: as fine as the scene's
    std::vector<std::pair<DXGI_FORMAT, ComPtr<ID3D12PipelineState>>> lay; // by the scene view's format
    ComPtr<ID3D12DescriptorHeap> rtv, dsv, views;                         // rtv kMost: the scene. views: t0-t3 for each order of the depths
    UINT rtv_step = 0, dsv_step = 0, view_step = 0;
    // The layer; at rest: RENDER_TARGET, DEPTH_WRITE, and the depth copies PIXEL_SHADER_RESOURCE.
    UINT w = 0, h = 0, n = 0;
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> colour, stencil, depth[2];
    // This frame's
    bool open = false, submitted = false, dirty = false, filled = false, own_depth = false, less = true, handed = false, ordinary = false, broke = false, early_read = false;
    uint64_t list = 0, recording = 0, colour_id = 0, depth_id = 0;
    uint32_t depth_state[2]{}, age = 0;
    UINT before = 0;                                                      // which depth copy holds what was there
    uint8_t carried = 0, ours = 0;
    uint64_t copies_of = 0;                                               // the last piece's pipeline and root signature, and their copies
    ID3D12RootSignature* copies_root = nullptr;
    ID3D12PipelineState *quiet = nullptr, *layer = nullptr;
    UINT taken = 0, followed = 0, last_taken = 0, last_followed = 0;
    ComPtr<ID3D12Resource> scene, scene_depth;
    DXGI_FORMAT scene_view = DXGI_FORMAT_UNKNOWN;
    neural_alias::LateWatch watch;
    // Our own lists, for a frame DLSS missed
    struct Own { ComPtr<ID3D12CommandAllocator> memory; ComPtr<ID3D12GraphicsCommandList> list; uint64_t done = 0; } own[kLists];
    UINT own_at = 0;
    ComPtr<ID3D12Fence> fence;
    uint64_t fence_next = 1;
    struct Old { ComPtr<IUnknown> object; uint64_t until; };
    std::vector<Old> old;
    uint64_t presents = 0;
    // One frame in 300 is timed on the card
    ComPtr<ID3D12QueryHeap> times, seen;
    ComPtr<ID3D12Resource> times_read;
    UINT marks = 0, wait = 0;
    bool timing = false, asked = false;
    uint64_t read_at = 0, frequency = 0;
    double gpu_ms = -1;
    uint64_t hidden = 0;
    // The processor's time in here, one frame in 16
    bool spend = false;
    int64_t spent = 0;
    double cpu_ms = -1;
    // For the log
    uint64_t fills = 0, tested = 0, marked = 0, clears = 0, depth_writers = 0, depth_again = 0, frames = 0, total_taken = 0, total_followed = 0, cuts = 0, carries = 0, early = 0, lost = 0, failed = 0, building = 0, own_lists = 0, said_ms = 0;
    uint64_t refused[unsigned(LateAnswer::Count)]{};
    const char* why = "not asked for";
};
State& g = *new State;
std::atomic<bool> g_on{false}, g_open{false}, g_ready{false}; // ready: a piece may be taken in this frame
std::atomic<uint32_t> g_samples{2};
std::atomic<const char*> g_off{nullptr};
char g_tag;                            // ShaderScope::opaque of a draw that is ours

struct Piece { LateDraw d; ID3D12PipelineState* layer; bool follower; };

struct Spend {
    LARGE_INTEGER t0{};
    Spend() { if (g.spend) QueryPerformanceCounter(&t0); }
    ~Spend()
    {
        if (!t0.QuadPart) return;
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        g.spent += t1.QuadPart - t0.QuadPart;
    }
};

void say(const char* why)
{
    if (std::strcmp(g.why, why) == 0) return;
    g.why = why;
    na::eventlog::Emit("late_overlays_state", "api=dx12 %s%s", *why ? "the pieces stay in the scene: " : "the pieces are laid over DLSS's result", why);
}

template <class T> void retire(ComPtr<T>& t)
{
    if (t) g.old.push_back({t, g.presents + kKeepPresents});
    t.Reset();
}

D3D12_RESOURCE_BARRIER moved(ID3D12Resource* r, UINT sub, uint32_t from, uint32_t to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, sub, D3D12_RESOURCE_STATES(from), D3D12_RESOURCE_STATES(to)};
    return b;
}
constexpr UINT kAll = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
void move(ID3D12GraphicsCommandList* l, ID3D12Resource* r, uint32_t from, uint32_t to)
{
    if (from == to) return;
    const auto b = moved(r, kAll, from, to);
    l->ResourceBarrier(1, &b);
}

D3D12_CPU_DESCRIPTOR_HANDLE rtv_at(UINT i) { auto h = g.rtv->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * g.rtv_step; return h; }
D3D12_CPU_DESCRIPTOR_HANDLE dsv_at(UINT i) { auto h = g.dsv->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * g.dsv_step; return h; }

// ---- What is made once
D3D12_GRAPHICS_PIPELINE_STATE_DESC full_screen_desc(ID3DBlob* ps)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g.root.Get();
    d.VS = {g.vs->GetBufferPointer(), g.vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    for (auto& t : d.BlendState.RenderTarget) {
        t.SrcBlend = t.SrcBlendAlpha = D3D12_BLEND_ONE; t.DestBlend = t.DestBlendAlpha = D3D12_BLEND_ZERO;
        t.BlendOp = t.BlendOpAlpha = D3D12_BLEND_OP_ADD; t.LogicOp = D3D12_LOGIC_OP_NOOP;
        t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    d.SampleMask = ~0u;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc.Count = 1;
    return d;
}

void drop_layer()
{
    g.w = g.h = g.n = 0;
    retire(g.colour); retire(g.stencil); retire(g.depth[0]); retire(g.depth[1]); retire(g.views);
    na::vram::Set("late_overlays", 0, "");
}

bool ensure_programs(ID3D12Device* dev)
{
    if (g.owner != dev) {
        drop_layer();
        g.root.Reset(); g.vs.Reset(); g.ps_lay.Reset(); g.ps_bit.Reset(); g.ps_depth.Reset(); g.cut.Reset(); g.fill.Reset(); g.marks_format = DXGI_FORMAT_UNKNOWN; g.lay.clear(); g.rtv.Reset(); g.dsv.Reset();
        for (auto& b : g.bit) b.Reset();
        for (auto& o : g.own) o = {};
        g.fence.Reset(); g.times.Reset(); g.seen.Reset(); g.times_read.Reset(); g.timing = g.asked = false; g.read_at = 0;
        g.broken = false; g.owner = dev;
    }
    if (g.broken) return false;
    if (g.cut) return true;
    g.broken = true; // until everything below was made
    const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> err;
        return SUCCEEDED(::na::shader_cache::Compile(kSource, sizeof kSource - 1, "late_overlays12", nullptr, nullptr, entry, target, 0, 0, &out, &err));
    };
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[0].DescriptorTable = {1, &range};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[1].Constants = {0, 0, 4};
    p[0].ShaderVisibility = p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMost + 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0},
                                     dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kMost, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3DBlob> a, sig, err;
    if (!compile("vs", "vs_5_0", g.vs) || !compile("ps_cut", "ps_5_0", a) || !compile("ps_bit", "ps_5_0", g.ps_bit) || !compile("ps_depth", "ps_5_0", g.ps_depth) || !compile("ps_lay", "ps_5_0", g.ps_lay) ||
        FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g.root))) ||
        FAILED(dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&g.rtv))) || FAILED(dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&g.dsv))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return false;
    auto d = full_screen_desc(a.Get());
    d.NumRenderTargets = 1; d.RTVFormats[0] = kColour;
    if (FAILED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&g.cut)))) return false;
    g.rtv_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.dsv_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    g.view_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.broken = false;
    return true;
}

// The passes into the layer's own depth and stencil, in its format.
bool ensure_marks(ID3D12Device* dev, DXGI_FORMAT f)
{
    if (g.marks_format == f) return true;
    g.marks_format = DXGI_FORMAT_UNKNOWN;
    for (UINT i = 0; i < 9; ++i) {
        auto d = full_screen_desc(i < 8 ? g.ps_bit.Get() : g.ps_depth.Get());
        d.DSVFormat = f;
        if (i < 8) {
            d.DepthStencilState.StencilEnable = TRUE;
            d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = UINT8(1u << i);
            d.DepthStencilState.FrontFace.StencilPassOp = d.DepthStencilState.BackFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
        } else {
            d.DepthStencilState.DepthEnable = TRUE;
            d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        }
        auto& p = i < 8 ? g.bit[i] : g.fill;
        retire(p);
        if (FAILED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p)))) return false;
    }
    g.marks_format = f;
    return true;
}

ID3D12PipelineState* lay_for(ID3D12Device* dev, DXGI_FORMAT f)
{
    for (const auto& e : g.lay) if (e.first == f) return e.second.Get();
    auto d = full_screen_desc(g.ps_lay.Get());
    auto& t = d.BlendState.RenderTarget[0];
    t.BlendEnable = TRUE;
    t.RenderTargetWriteMask = 7; // the scene's alpha is what the game wrote
    t.DestBlend = t.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    d.NumRenderTargets = 1; d.RTVFormats[0] = f;
    ComPtr<ID3D12PipelineState> pso;
    dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)); // a refused format stays refused
    g.lay.push_back({f, pso});
    return pso.Get();
}

// The family of a depth picture with a stencil, and how its two parts are read.
bool depth_family(DXGI_FORMAT f, DXGI_FORMAT& typeless, DXGI_FORMAT& depth, DXGI_FORMAT& marks)
{
    switch (f) {
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
        typeless = DXGI_FORMAT_R24G8_TYPELESS; depth = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; marks = DXGI_FORMAT_X24_TYPELESS_G8_UINT; return true;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        typeless = DXGI_FORMAT_R32G8X24_TYPELESS; depth = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; marks = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT; return true;
    default: return false;
    }
}

bool ensure_layer(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT scene_depth, UINT n)
{
    if (g.colour && g.w == w && g.h == h && g.n == n && g.depth_format == scene_depth) return true;
    DXGI_FORMAT typeless, depth, marks;
    if (!depth_family(scene_depth, typeless, depth, marks)) { say("the scene's depth picture has no readable stencil"); return false; }
    if (na::memory_watch::Tight()) { say("the card's memory is nearly full"); return false; }
    drop_layer();
    const DXGI_FORMAT own = typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (!ensure_marks(dev, own)) { say("its programs could not be made"); return false; }
    const auto make = [&](DXGI_FORMAT f, UINT slices, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, DXGI_FORMAT cleared, ComPtr<ID3D12Resource>& out, const wchar_t* name) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = UINT16(slices); d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1; d.Flags = flags;
        D3D12_CLEAR_VALUE c{};
        c.Format = cleared;
        if (cleared == own) c.DepthStencil = {1.f, 0};
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, cleared ? &c : nullptr, IID_PPV_ARGS(&out)))) return false;
        out->SetName(name);
        return true;
    };
    ComPtr<ID3D12DescriptorHeap> views;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (!make(kColour, n, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT, kColour, g.colour, L"NeuralAlias late pieces") ||
        !make(own, n, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, own, g.stencil, L"NeuralAlias late pieces' marks") ||
        !make(typeless, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, PS, DXGI_FORMAT_UNKNOWN, g.depth[0], L"NeuralAlias scene depth before the late pieces") ||
        !make(typeless, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, PS, DXGI_FORMAT_UNKNOWN, g.depth[1], L"NeuralAlias scene depth after the late pieces") ||
        FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views)))) {
        drop_layer();
        say("its pictures could not be made");
        return false;
    }
    g.views = views;
    for (UINT i = 0; i < n; ++i) {
        D3D12_RENDER_TARGET_VIEW_DESC r{};
        r.Format = kColour; r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        r.Texture2DArray.FirstArraySlice = i; r.Texture2DArray.ArraySize = 1;
        dev->CreateRenderTargetView(g.colour.Get(), &r, rtv_at(i));
        D3D12_DEPTH_STENCIL_VIEW_DESC s{};
        s.Format = own; s.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        s.Texture2DArray.FirstArraySlice = i; s.Texture2DArray.ArraySize = 1;
        dev->CreateDepthStencilView(g.stencil.Get(), &s, dsv_at(i));
    }
    auto at = views->GetCPUDescriptorHandleForHeapStart();
    for (UINT order = 0; order < 2; ++order) {
        for (UINT i = 0; i < 4; ++i, at.ptr += g.view_step) {
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (i == 3) {
                v.Format = kColour; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                v.Texture2DArray.MipLevels = 1; v.Texture2DArray.ArraySize = n;
                dev->CreateShaderResourceView(g.colour.Get(), &v, at);
            } else {
                v.Format = i == 2 ? marks : depth; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Texture2D.MipLevels = 1; v.Texture2D.PlaneSlice = i == 2 ? 1 : 0;
                dev->CreateShaderResourceView(g.depth[i == 1 ? order ^ 1 : order].Get(), &v, at);
            }
        }
    }
    g.w = w; g.h = h; g.n = n; g.depth_format = scene_depth;
    const uint64_t px = uint64_t(w) * h, each = typeless == DXGI_FORMAT_R24G8_TYPELESS ? 4 : 8;
    na::vram::Set("late_overlays", px * (n * (8ull + each) + 2 * each), "pieces the game lays over its scene, drawn after DLSS");
    return true;
}

// ---- The card's time
void mark(ID3D12GraphicsCommandList* l)
{
    if (g.timing && g.marks < kPairs * 2) l->EndQuery(g.times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, g.marks++);
}
void begin_timing(ID3D12Device* dev)
{
    if (g.read_at || g.timing || ++g.wait < 300) return;
    if (!g.times) {
        const D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kPairs * 2, 0}, o{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, 0};
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = (kPairs * 2 + 1) * 8; d.Height = d.DepthOrArraySize = d.MipLevels = 1; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateQueryHeap(&q, IID_PPV_ARGS(&g.times))) || FAILED(dev->CreateQueryHeap(&o, IID_PPV_ARGS(&g.seen))) ||
            FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, DST, nullptr, IID_PPV_ARGS(&g.times_read)))) { g.times.Reset(); g.wait = 0; return; }
    }
    g.wait = g.marks = 0;
    g.asked = false;
    g.timing = true;
}
void end_timing(ID3D12GraphicsCommandList* l)
{
    if (!g.timing) return;
    g.timing = false;
    g.marks &= ~1u;
    if (!g.marks) return;
    l->ResolveQueryData(g.times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, g.marks, g.times_read.Get(), 0);
    if (g.asked) l->ResolveQueryData(g.seen.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, g.times_read.Get(), kPairs * 2 * 8);
    g.read_at = g.presents + kKeepPresents;
}
void read_timing()
{
    if (!g.read_at || g.presents < g.read_at) return;
    g.read_at = 0;
    const uint64_t* t = nullptr;
    const D3D12_RANGE all{0, (kPairs * 2 + 1) * 8}, none{0, 0};
    if (!g.frequency || FAILED(g.times_read->Map(0, &all, reinterpret_cast<void**>(const_cast<uint64_t**>(&t))))) return;
    uint64_t sum = 0;
    for (UINT i = 0; i + 1 < g.marks; i += 2) sum += t[i + 1] - t[i];
    g.gpu_ms = double(sum) * 1000.0 / double(g.frequency);
    if (g.asked) g.hidden = t[kPairs * 2];
    g.times_read->Unmap(0, &none);
}

// ---- Our own passes. The caller puts the list's state back.
void set_up(ID3D12GraphicsCommandList* l)
{
    ID3D12DescriptorHeap* heap = g.views.Get();
    l->SetDescriptorHeaps(1, &heap);
    l->SetGraphicsRootSignature(g.root.Get());
    const D3D12_VIEWPORT vp{0, 0, float(g.w), float(g.h), 0, 1};
    const D3D12_RECT sc{0, 0, LONG(g.w), LONG(g.h)};
    l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sc);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}
void full_screen(ID3D12GraphicsCommandList* l, ID3D12PipelineState* pso, UINT bits)
{
    const UINT k[4] = {g.n, bits, g.less ? 1u : 0u, 0};
    l->SetPipelineState(pso);
    auto table = g.views->GetGPUDescriptorHandleForHeapStart();
    table.ptr += UINT64(g.before) * 4 * g.view_step;
    l->SetGraphicsRootDescriptorTable(0, table);
    l->SetGraphicsRoot32BitConstants(1, 4, k, 0);
    l->DrawInstanced(3, 1, 0, 0);
}

// The scene's depth as it stands (and its stencil, `planes` = 2) into one of our copies.
void copy_depth(ID3D12GraphicsCommandList* l, ID3D12Resource* from, const uint32_t* state, UINT planes, UINT into)
{
    D3D12_RESOURCE_BARRIER b[3];
    UINT n = 0;
    for (UINT p = 0; p < planes; ++p) if (state[p] != uint32_t(SRC)) b[n++] = moved(from, p, state[p], SRC);
    b[n++] = moved(g.depth[into].Get(), kAll, PS, DST);
    l->ResourceBarrier(n, b);
    for (UINT p = 0; p < planes; ++p) {
        D3D12_TEXTURE_COPY_LOCATION s{}, d{};
        s.Type = d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        s.SubresourceIndex = d.SubresourceIndex = p;
        s.pResource = from; d.pResource = g.depth[into].Get();
        l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    }
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    l->ResourceBarrier(n, b);
}

// What was drawn since the last piece and is nearer hides what the layer holds; from here on `before` is what it is now.
void cut(ID3D12GraphicsCommandList* l, ID3D12Resource* depth, const uint32_t* state, UINT planes)
{
    g.dirty = false;
    ++g.cuts;
    copy_depth(l, depth, state, planes, g.before ^ 1);
    const bool ask = g.timing && !g.asked;
    for (UINT i = 0; i < g.n; ++i) {
        const auto target = rtv_at(i);
        l->OMSetRenderTargets(1, &target, FALSE, nullptr);
        if (ask && !i) l->BeginQuery(g.seen.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0);
        full_screen(l, g.cut.Get(), 0);
        if (ask && !i) { l->EndQuery(g.seen.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0); g.asked = true; }
    }
    g.before ^= 1;
    g.carried = 0;
    g.filled = false;
}

// The scene's depth into the layer's, for draws that test it and lie over the pieces.
void fill(ID3D12GraphicsCommandList* l)
{
    g.filled = true;
    ++g.fills;
    for (UINT i = 0; i < g.n; ++i) {
        const auto target = dsv_at(i);
        l->OMSetRenderTargets(0, nullptr, FALSE, &target);
        full_screen(l, g.fill.Get(), 0);
    }
}

// The bits of the game's stencil a draw tests, as they stand, into the layer's. The pieces' own marks are the layer's.
void carry(ID3D12GraphicsCommandList* l, uint8_t bits)
{
    g.carried |= bits;
    ++g.carries;
    l->OMSetStencilRef(0xFF);
    for (UINT i = 0; i < g.n; ++i) {
        const auto target = dsv_at(i);
        l->OMSetRenderTargets(0, nullptr, FALSE, &target);
        for (UINT b = 0; b < 8; ++b) if (bits >> b & 1) full_screen(l, g.bit[b].Get(), 1u << b);
    }
}

void close()
{
    g.open = g.submitted = g.own_depth = false;
    g_open.store(false, std::memory_order_relaxed);
    if (g.scene) g.old.push_back({g.scene, g.presents + kKeepPresents});
    if (g.scene_depth) g.old.push_back({g.scene_depth, g.presents + kKeepPresents});
    g.scene.Reset(); g.scene_depth.Reset();
    g.age = 0;
}

// The layer over the scene colour, which is in `state`. depth: null when what is there now is not to be asked.
bool lay(ID3D12GraphicsCommandList* l, uint32_t state, ID3D12Resource* depth, const uint32_t* depth_state, bool cut_first)
{
    ComPtr<ID3D12Device> dev;
    ID3D12PipelineState* pso = FAILED(l->GetDevice(IID_PPV_ARGS(&dev))) ? nullptr : lay_for(dev.Get(), g.scene_view);
    if (!pso) { say("the scene's format cannot be laid over"); return false; }
    mark(l);
    set_up(l);
    if (depth && cut_first) cut(l, depth, depth_state, 1);
    D3D12_RENDER_TARGET_VIEW_DESC r{};
    r.Format = g.scene_view; r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(g.scene.Get(), &r, rtv_at(kMost));
    move(l, g.colour.Get(), RT, PS);
    move(l, g.scene.Get(), state, RT);
    const auto target = rtv_at(kMost);
    l->OMSetRenderTargets(1, &target, FALSE, nullptr);
    full_screen(l, pso, 0);
    move(l, g.scene.Get(), RT, state);
    move(l, g.colour.Get(), PS, RT);
    mark(l);
    end_timing(l);
    return true;
}

// ---- The game's list
bool state_in(ID3D12GraphicsCommandList* l, uint64_t id, uint32_t sub, uint32_t otherwise, uint32_t* state)
{
    const auto seen = na::observe::ListStateSub(l, id, sub, state);
    if (seen == na::observe::StateLookup::Absent) *state = otherwise;
    return seen != na::observe::StateLookup::Unavailable;
}

// The state of the bound depth picture's planes. Where the recording says nothing, a view that may write proves DEPTH_WRITE.
bool bound_depth_states(ID3D12GraphicsCommandList* l, const LateDraw& d, uint32_t* state)
{
    const bool only_read[2] = {d.depth_only_read, d.stencil_only_read};
    for (UINT p = 0; p < 2; ++p) {
        const auto seen = na::observe::ListStateSub(l, d.ds, p, &state[p]);
        if (seen == na::observe::StateLookup::Unavailable) return false;
        if (seen == na::observe::StateLookup::Known) continue;
        if (!only_read[p]) state[p] = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        else if (!na::observe::KnownSubStateNow(d.ds, p, &state[p])) return false;
    }
    return true;
}

struct Predicate {
    ID3D12GraphicsCommandList* l;
    ID3D12Resource* buffer = nullptr; UINT64 offset = 0; D3D12_PREDICATION_OP op = D3D12_PREDICATION_OP_EQUAL_ZERO;
    explicit Predicate(ID3D12GraphicsCommandList* list) : l(list)
    {
        if (na::observe::ListPredication(l, &buffer, &offset, &op)) l->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        else buffer = nullptr;
    }
    ~Predicate() { if (buffer) l->SetPredication(buffer, offset, op); }
    Predicate(const Predicate&) = delete;
    Predicate& operator=(const Predicate&) = delete;
};

bool give_back(ID3D12GraphicsCommandList* l, uint8_t stencil_ref)
{
    if (!na::observe::RestoreListState(l)) { // asked before; never tried again if it happens after all
        g.broken = true;
        say("the game's state could not be put back");
        return false;
    }
    l->OMSetStencilRef(stencil_ref);
    return true;
}

bool same_recording(const LateDraw& d) { return g.open && g.list == d.list && g.recording == d.recording; }

// Laid on now, in the recording that holds the pieces: the scene is needed as the game means it.
void lay_early(ID3D12GraphicsCommandList* l, const LateDraw& d)
{
    uint32_t colour = 0, depth[2]{};
    const bool can = d.restorable && state_in(l, g.colour_id, 0, RT, &colour) && state_in(l, g.depth_id, 0, g.depth_state[0], &depth[0]);
    if (can) {
        const Predicate off(l);
        na::observe::LateNoBlocks(l);
        ++g.early;
        if (!lay(l, colour, g.scene_depth.Get(), depth, g.dirty)) ++g.lost;
        give_back(l, d.stencil_ref);
    } else ++g.lost;
    close();
}

void stop(const char* why)
{
    g.broke = true;
    g_ready.store(false, std::memory_order_relaxed);
    g.watch.Broken();
    say(why);
}

// The scene's depth picture in the pieces' own recording. Without it the layer cannot go on: this frame's pieces are given up.
bool depth_now(ID3D12GraphicsCommandList* l, uint32_t* state)
{
    if (state_in(l, g.depth_id, 0, g.depth_state[0], &state[0]) && state_in(l, g.depth_id, 1, g.depth_state[1], &state[1])) return true;
    ++g.failed; ++g.lost;
    stop("the state of the scene's depth picture is not known");
    close();
    return false;
}

// What see-through draws of the layer wrote into the scene's depth is no reason to hide the layer: from here on that is what was there.
bool own_depth_seen(ID3D12GraphicsCommandList* l)
{
    uint32_t state[2]{};
    if (!g.own_depth) return true;
    if (!depth_now(l, state)) return false;
    const Predicate off(l);
    copy_depth(l, g.scene_depth.Get(), state, 2, g.before);
    g.own_depth = false;
    ++g.depth_again;
    return true;
}

bool open_layer(ID3D12GraphicsCommandList* l, const LateDraw& d)
{
    if (d.rt_sub != 0 || d.ds_sub != 0 || !d.ds) return false;
    ComPtr<ID3D12Resource> colour, depth;
    colour.Attach(na::observe::AcquireResource(d.rt)); depth.Attach(na::observe::AcquireResource(d.ds));
    ComPtr<ID3D12Device> dev;
    if (!colour || !depth || FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    const auto cd = colour->GetDesc(), dd = depth->GetDesc();
    if (cd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1) { say("the scene has several samples in a pixel"); return false; }
    if (cd.MipLevels != 1 || cd.DepthOrArraySize != 1 || dd.MipLevels != 1 || dd.DepthOrArraySize != 1 || cd.Width != dd.Width || cd.Height != dd.Height) {
        say("the scene is one part of a larger picture");
        return false;
    }
    uint32_t state[2]{};
    if (!bound_depth_states(l, d, state)) { say("the state of the scene's depth picture is not known"); return false; }
    if (!ensure_programs(dev.Get())) { say("its programs could not be made"); return false; }
    if (!lay_for(dev.Get(), DXGI_FORMAT(d.rtv_format))) { say("the scene's format cannot be laid over"); return false; }
    if (!ensure_layer(dev.Get(), UINT(cd.Width), cd.Height, dd.Format, g_samples.load(std::memory_order_relaxed))) return false;
    say("");
    begin_timing(dev.Get());
    mark(l);
    const float zero[4]{};
    for (UINT i = 0; i < g.n; ++i) {
        l->ClearRenderTargetView(rtv_at(i), zero, 0, nullptr);
        l->ClearDepthStencilView(dsv_at(i), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.f, 0, 0, nullptr);
    }
    g.before = 0;
    copy_depth(l, depth.Get(), state, 2, 0);
    mark(l);
    g.scene = colour; g.scene_depth = depth;
    g.scene_view = DXGI_FORMAT(d.rtv_format);
    g.colour_id = d.rt; g.depth_id = d.ds;
    g.depth_state[0] = state[0]; g.depth_state[1] = state[1];
    g.list = d.list; g.recording = d.recording;
    g.carried = g.ours = 0;
    g.taken = g.followed = 0;
    g.age = 0;
    g.dirty = g.submitted = g.filled = g.own_depth = false;
    g.open = true;
    g_open.store(true, std::memory_order_relaxed);
    ++g.frames;
    return true;
}

void scene_read(ID3D12GraphicsCommandList* l)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g.m);
    LateDraw d;
    if (!g.open || !na::observe::ListLateDraw(l, 0, d) || !same_recording(d)) return;
    const Spend spend;
    // DLSS had its chance at this read. If it comes later in this frame after all, the pieces were taken in vain.
    g.early_read = true;
    lay_early(l, d);
}

void issue(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& c)
{
    if (c.kind == na::observe::ShaderKind::DrawIndexed)
        l->DrawIndexedInstanced(UINT(c.args[0]), UINT(c.args[1]), UINT(c.args[2]), INT(c.args[3]), UINT(c.args[4]));
    else
        l->DrawInstanced(UINT(c.args[0]), UINT(c.args[1]), UINT(c.args[2]), UINT(c.args[3]));
}
} // namespace

void Configure(bool on, const char* off, uint32_t samples)
{
    static std::once_flag once;
    if (on) std::call_once(once, [] { na::observe::SetLateReadCallback(&scene_read); });
    g_samples.store(samples >= 4 ? 4 : samples >= 2 ? 2 : 1, std::memory_order_relaxed);
    g_off.store(off, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_relaxed);
}

bool Idle(uint64_t pipeline)
{
    return !g_open.load(std::memory_order_relaxed) && !(g_ready.load(std::memory_order_relaxed) && na::observe::LatePiece(pipeline));
}

void Before(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, na::observe::ShaderScope& scope)
{
    if (call.kind == na::observe::ShaderKind::Dispatch) return;
    if (!g_open.load(std::memory_order_relaxed)) {
        if (!g_ready.load(std::memory_order_relaxed) || !na::observe::LatePieces() || !na::observe::LatePiece(uint64_t(na::observe::ListPipelineId(l)))) return;
    }
    if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    uint64_t depth = 0, colour = 0;
    na::observe::GetLiveSelection(&depth, &colour);
    LateDraw d;
    // Whether a draw reads the scene is asked for the first piece only: later readers are told to scene_read before they come here.
    if (!colour || !na::observe::ListLateDraw(l, g_open.load(std::memory_order_relaxed) ? 0 : colour, d)) return;
    std::lock_guard<std::mutex> lock(g.m);
    const Spend spend;
    const bool mine = same_recording(d);
    if (d.depth_test && d.depth_write && !(d.rt == colour && d.colours && neural_alias::LateSeeThrough(d.blended, d.src, d.dst, d.op))) { // opaque: it stays in the scene
        if (mine && d.ds == g.depth_id) {
            if (!own_depth_seen(l)) return;
            g.dirty = true;
            if (d.depth_func == D3D12_COMPARISON_FUNC_LESS || d.depth_func == D3D12_COMPARISON_FUNC_LESS_EQUAL) g.less = true;
            else if (d.depth_func == D3D12_COMPARISON_FUNC_GREATER || d.depth_func == D3D12_COMPARISON_FUNC_GREATER_EQUAL) g.less = false;
        }
        return;
    }
    if (d.rt != colour || g.handed) return;
    if (g.open && !mine) { stop("pieces are laid over the scene in several command lists"); return; }
    if (!g.open && (d.ds != depth || !g_ready.load(std::memory_order_relaxed))) return;
    neural_alias::LateFacts f;
    f.scene_colour = f.before_handover = true;
    f.one_target = d.rt_count == 1;
    f.scene_viewport = d.viewport_count == 1 && d.viewport.TopLeftX == 0.f && d.viewport.TopLeftY == 0.f;
    if (f.scene_viewport && g.open && d.rt == g.colour_id) f.scene_viewport = d.viewport.Width == float(g.w) && d.viewport.Height == float(g.h);
    else if (f.scene_viewport) {
        ComPtr<ID3D12Resource> r;
        r.Attach(na::observe::AcquireResource(d.rt));
        const auto rd = r ? r->GetDesc() : D3D12_RESOURCE_DESC{};
        f.scene_viewport = d.viewport.Width == float(rd.Width) && d.viewport.Height == float(rd.Height);
    }
    f.depth_test = d.depth_test; f.depth_writes = d.depth_write; f.depth_func = uint8_t(d.depth_func);
    f.scene_depth = d.ds == (g.open ? g.depth_id : depth);
    f.colours = d.colours;
    f.writes_elsewhere = d.writes_elsewhere;
    f.reads_scene = d.reads_scene;
    f.blended = d.blended;
    f.src = d.src; f.dst = d.dst; f.op = d.op;
    f.stencil_test = d.stencil_test; f.stencil_marks = d.stencil_marks; f.stencil_func = d.stencil_func;
    const LateAnswer a = neural_alias::LateRule(f, g.open, g.taken + g.followed);
    if (a == LateAnswer::Ordinary) return;
    if (neural_alias::LateRefused(a)) {
        ++g.refused[unsigned(a)];
        stop(neural_alias::LateAnswerName(a));
        if (g.open) lay_early(l, d);
        return;
    }
    ID3D12PipelineState *quiet = g.quiet, *layer = g.layer;
    const bool known = g.copies_of && g.copies_of == d.pipeline && g.copies_root == d.root;
    const auto copies = known ? na::observe::LateCopy::Ready : na::observe::LateCopies(d, &quiet, &layer);
    if (copies == na::observe::LateCopy::Ready) { g.copies_of = d.pipeline; g.copies_root = d.root; g.quiet = quiet; g.layer = layer; }
    if (copies == na::observe::LateCopy::Building) { // ordinary until they are there: no fault of the game's
        ++g.building;
        g.broke = true;
        g_ready.store(false, std::memory_order_relaxed);
        if (g.open) lay_early(l, d);
        return;
    }
    if (copies == na::observe::LateCopy::None || !d.restorable || d.counting) {
        ++g.failed;
        stop(copies == na::observe::LateCopy::None ? "a piece's pipeline cannot be changed" : d.counting ? "the game counts the pieces' pixels" :
             "the game's state could not be put back after our own draws (a render pass, or a bundle)");
        if (g.open) lay_early(l, d);
        return;
    }
    na::observe::LateNoBlocks(l);
    if (!g.open && !open_layer(l, d)) { ++g.failed; g.broke = true; g_ready.store(false, std::memory_order_relaxed); g.watch.Broken(); return; }
    const uint8_t want = d.stencil_test && d.ds == g.depth_id ? uint8_t((d.stencil_reads | d.stencil_writes) & ~g.ours) : uint8_t(0); // what it changes it must find, too
    if (g.dirty || (d.depth_test && !g.filled) || uint8_t(want & ~g.carried)) {
        uint32_t state[2]{};
        if (!depth_now(l, state)) return;
        const Predicate off(l);
        mark(l);
        set_up(l);
        if (g.dirty) cut(l, g.scene_depth.Get(), state, 2);
        if (const uint8_t now = uint8_t(want & ~g.carried)) carry(l, now);
        if (d.depth_test && !g.filled) fill(l);
        mark(l);
        if (!give_back(l, d.stencil_ref)) { close(); return; }
    }
    if (d.ds == g.depth_id) g.ours |= d.stencil_writes;
    if (d.depth_test && d.depth_write) {
        g.own_depth = true;
        ++g.depth_writers;
        if (d.depth_func == D3D12_COMPARISON_FUNC_LESS || d.depth_func == D3D12_COMPARISON_FUNC_LESS_EQUAL) g.less = true;
        else if (d.depth_func == D3D12_COMPARISON_FUNC_GREATER || d.depth_func == D3D12_COMPARISON_FUNC_GREATER_EQUAL) g.less = false;
    }
    g.tested += d.depth_test; g.marked += a == LateAnswer::Mark;
    l->SetPipelineState(quiet);
    scope.state = std::make_shared<Piece>(Piece{d, layer, a != LateAnswer::Take});
    scope.opaque = &g_tag;
}

bool After(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, na::observe::ShaderScope& scope)
{
    if (scope.opaque != &g_tag) return false;
    const auto piece = std::static_pointer_cast<Piece>(scope.state);
    std::lock_guard<std::mutex> lock(g.m);
    const Spend spend;
    if (same_recording(piece->d)) {
        mark(l);
        l->SetPipelineState(piece->layer);
        for (UINT i = 0; i < g.n; ++i) {
            float x, y;
            neural_alias::LateOffset(g.n, i, x, y);
            D3D12_VIEWPORT v = piece->d.viewport;
            v.TopLeftX += x; v.TopLeftY += y;
            const auto target = rtv_at(i), marks = dsv_at(i);
            l->OMSetRenderTargets(1, &target, FALSE, piece->d.uses_depth ? &marks : nullptr);
            l->RSSetViewports(1, &v);
            issue(l, call);
        }
        mark(l);
        ++(piece->follower ? g.followed : g.taken);
    }
    l->SetPipelineState(piece->d.pso); // the hook behind this call binds the variant in use, as for the game
    if (!na::observe::RestoreBindingState(l, false, false, 0, true, true, false)) { g.broken = true; stop("the game's render target could not be put back"); }
    return true;
}

void Unseen(ID3D12GraphicsCommandList* l)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g.m);
    LateDraw d;
    if (!na::observe::ListLateDraw(l, 0, d) || !same_recording(d) || !d.graphics) return;
    if (d.depth_test && d.depth_write && !(d.rt == g.colour_id && d.colours && neural_alias::LateSeeThrough(d.blended, d.src, d.dst, d.op))) {
        if (d.ds == g.depth_id && own_depth_seen(l)) g.dirty = true;
        return;
    }
    if (d.rt != g.colour_id) return;
    ++g.refused[unsigned(LateAnswer::Indirect)];
    stop(neural_alias::LateAnswerName(LateAnswer::Indirect));
    lay_early(l, d);
}

void Clearing(ID3D12GraphicsCommandList* l, uint64_t depth, uint32_t flags, bool before)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g.m);
    LateDraw d;
    if (!g.open || depth != g.depth_id || uint64_t(na::observe::IdOf(l)) != g.list || na::observe::ListRecording(l) != g.recording) return;
    const Spend spend;
    uint32_t state[2]{};
    if (before) { // what was drawn until now is compared with what is there now
        if (!g.dirty) return;
        if (!na::observe::ListLateDraw(l, 0, d) || !d.restorable) {
            ++g.failed; ++g.lost;
            stop("the game's state could not be put back after our own draws (a render pass, or a bundle)");
            close();
            return;
        }
        if (!depth_now(l, state)) return;
        const Predicate off(l);
        na::observe::LateNoBlocks(l);
        set_up(l);
        cut(l, g.scene_depth.Get(), state, 2);
        if (!give_back(l, d.stencil_ref)) close();
        return;
    }
    if (!depth_now(l, state)) return;
    ++g.clears;
    const Predicate off(l);
    copy_depth(l, g.scene_depth.Get(), state, 2, g.before);
    if (flags & D3D12_CLEAR_FLAG_STENCIL) {
        for (UINT i = 0; i < g.n; ++i) l->ClearDepthStencilView(dsv_at(i), D3D12_CLEAR_FLAG_STENCIL, 1.f, 0, 0, nullptr);
        g.ours = 0;
    }
    g.carried = 0;
    g.filled = g.own_depth = false;
}

void Closing(ID3D12GraphicsCommandList* l)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.open && g.own_depth && uint64_t(na::observe::IdOf(l)) == g.list && na::observe::ListRecording(l) == g.recording) own_depth_seen(l); // the layer is laid on from another list
}

void PassBegins(ID3D12GraphicsCommandList* l, bool into_scene)
{
    if (!into_scene || !g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g.m);
    LateDraw d;
    if (!na::observe::ListLateDraw(l, 0, d) || !same_recording(d)) return;
    stop("the game goes on with its scene inside a render pass");
    lay_early(l, d);
}

void HandedOver(ID3D12GraphicsCommandList* l, ID3D12CommandList* const* lists, UINT upto, const Scene& s)
{
    std::lock_guard<std::mutex> lock(g.m);
    const Spend spend;
    g.handed = true;
    g.ordinary = s.ordinary;
    if (g.early_read) { ++g.refused[unsigned(LateAnswer::ReadsScene)]; stop(neural_alias::LateAnswerName(LateAnswer::ReadsScene)); }
    if (!g.open || !s.ordinary || s.colour_id != g.colour_id) return;
    const bool here = !lists && uint64_t(na::observe::IdOf(l)) == g.list && na::observe::ListRecording(l) == g.recording;
    bool there = g.submitted;
    for (UINT i = 0; lists && i < upto && !there; ++i)
        there = lists[i] && uint64_t(na::observe::IdOf(lists[i])) == g.list && na::observe::ListRecording(lists[i]) == g.recording;
    if (!here && !there) return; // it comes after DLSS's result: Submit lays it on
    // Another list may have drawn into the depth since: it is asked again whenever this is not the pieces' own.
    ID3D12Resource* depth = s.depth_id == g.depth_id ? s.depth : nullptr;
    if (!lay(l, s.colour_state, depth, &s.depth_state, g.dirty || !here)) ++g.lost;
    close();
}

namespace {
// The game's batch with the layer laid on before the first list that reads the scene; empty: it goes on as it is.
std::vector<ID3D12CommandList*> with_layer(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ComPtr<ID3D12Fence>& fence, uint64_t& done)
{
    const na::observe::HostWorkScope host;
    std::lock_guard<std::mutex> lock(g.m);
    UINT from = 0;
    if (g.open && !g.submitted)
        for (UINT i = 0; i < count; ++i)
            if (lists[i] && uint64_t(na::observe::IdOf(lists[i])) == g.list && na::observe::ListRecording(lists[i]) == g.recording) { g.submitted = true; from = i + 1; break; }
    UINT reader = count;
    if (g.open && g.submitted)
        for (UINT i = from; i < count; ++i)
            if (lists[i] && (na::observe::ListSamplesTexture(lists[i], g.colour_id) || na::observe::ListInsertionDecision(lists[i], g.colour_id).all_reads)) { reader = i; break; }
    if (reader == count) return {};
    // DLSS did not come before the first list that reads the scene: the pieces are laid on in a list of our own.
    const auto state_before = [&](uint64_t id, uint32_t* st) {
        for (UINT i = reader; i-- > 0;) {
            const auto seen = na::observe::ListStateSub(lists[i], id, 0, st);
            if (seen != na::observe::StateLookup::Absent) return seen == na::observe::StateLookup::Known;
        }
        return na::observe::KnownSubStateInCurrentSubmission(id, 0, st);
    };
    auto& own = g.own[g.own_at];
    uint32_t colour = 0, depth = 0;
    ComPtr<ID3D12Device> dev;
    bool ok = state_before(g.colour_id, &colour) && state_before(g.depth_id, &depth) && SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&dev))) &&
              dev.Get() == g.owner && g.fence->GetCompletedValue() >= own.done;
    if (ok && !own.memory)
        ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&own.memory))) &&
             SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, own.memory.Get(), nullptr, IID_PPV_ARGS(&own.list))) && SUCCEEDED(own.list->Close());
    ok = ok && SUCCEEDED(own.memory->Reset()) && SUCCEEDED(own.list->Reset(own.memory.Get(), nullptr));
    if (ok) {
        const bool laid = lay(own.list.Get(), colour, g.scene_depth.Get(), &depth, true);
        ok = SUCCEEDED(own.list->Close()) && laid;
    }
    close();
    if (!ok) { ++g.lost; return {}; }
    ++g.own_lists;
    g.own_at = (g.own_at + 1) % kLists;
    done = own.done = g.fence_next++;
    std::vector<ID3D12CommandList*> batch(lists, lists + count);
    batch.insert(batch.begin() + reader, own.list.Get());
    fence = g.fence;
    return batch;
}
} // namespace

void Submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn forward)
{
    // The layer is usually laid on before its lists are submitted: the clock is asked for here, whatever is open.
    static std::atomic<bool> clock{false};
    if (queue && na::observe::LatePieces() && !clock.load(std::memory_order_relaxed) && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT && !clock.exchange(true)) {
        uint64_t f = 0;
        queue->GetTimestampFrequency(&f);
        std::lock_guard<std::mutex> lock(g.m);
        g.frequency = f;
    }
    if (g_open.load(std::memory_order_relaxed) && queue && lists && count && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ComPtr<ID3D12Fence> fence;
        uint64_t done = 0;
        if (const auto batch = with_layer(queue, count, lists, fence, done); !batch.empty()) {
            forward(queue, UINT(batch.size()), batch.data());
            queue->Signal(fence.Get(), done);
            return;
        }
    }
    forward(queue, count, lists);
}

void EndFrame()
{
    if (!na::observe::LatePieces()) return; // no pipeline of this game marks what it paints
    std::lock_guard<std::mutex> lock(g.m);
    ++g.presents;
    g.old.erase(std::remove_if(g.old.begin(), g.old.end(), [](const State::Old& o) { return o.until <= g.presents; }), g.old.end());
    read_timing();
    if (g.open && (g.submitted || ++g.age > 3)) { // nothing read the scene after its pieces, or its list never came: they are missing from this one picture
        ++g.lost;
        g.watch.Broken();
        g.timing = false;
        close();
    }
    const char* off = g_on.load(std::memory_order_relaxed) ? g_off.load(std::memory_order_relaxed) : "switched off";
    if (off) { say(off); if (g.colour && !g.open) drop_layer(); }
    g.watch.Frame(g.handed && g.ordinary && !off);
    const UINT now_taken = g.open ? 0 : g.taken, now_followed = g.open ? 0 : g.followed;
    g.total_taken += now_taken; g.total_followed += now_followed;
    const uint64_t now = GetTickCount64();
    if (g.frames && now - g.said_ms >= 10000) {
        g.said_ms = now;
        const auto n = [](LateAnswer a) { return (unsigned long long)g.refused[unsigned(a)]; };
        na::eventlog::Emit("late_overlays", "api=dx12 frames=%llu last_frame{taken=%u followed=%u} taken=%llu followed=%llu layer=%ux%u pictures=%u cuts=%llu "
            "depth_nearer_px=%llu carried=%llu depth_tested=%llu depth_filled=%llu marks=%llu clears=%llu depth_writers=%llu depth_again=%llu gpu_ms=%.3f cpu_ms=%.3f early=%llu own_lists=%llu lost=%llu failed=%llu building=%llu rest=%u refused{several_targets=%llu other_viewport=%llu "
            "writes_elsewhere=%llu not_blended=%llu other_blend=%llu reads_scene=%llu too_many=%llu indirect=%llu depth_tested=%llu} state=\"%s\"",
            (unsigned long long)g.frames, now_taken, now_followed, (unsigned long long)g.total_taken, (unsigned long long)g.total_followed, g.w, g.h, g.n,
            (unsigned long long)g.cuts, (unsigned long long)g.hidden, (unsigned long long)g.carries, (unsigned long long)g.tested, (unsigned long long)g.fills, (unsigned long long)g.marked, (unsigned long long)g.clears,
            (unsigned long long)g.depth_writers, (unsigned long long)g.depth_again, g.gpu_ms, g.cpu_ms, (unsigned long long)g.early, (unsigned long long)g.own_lists,
            (unsigned long long)g.lost, (unsigned long long)g.failed, (unsigned long long)g.building, g.watch.Rest(), n(LateAnswer::SeveralTargets), n(LateAnswer::OtherViewport),
            n(LateAnswer::WritesElsewhere), n(LateAnswer::NotBlended), n(LateAnswer::OtherBlend), n(LateAnswer::ReadsScene), n(LateAnswer::TooMany), n(LateAnswer::Indirect), n(LateAnswer::DepthTested), g.why);
    }
    if (g.spend && now_taken) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double ms = double(g.spent) * 1000.0 / double(f.QuadPart);
        g.cpu_ms = g.cpu_ms < 0 ? ms : g.cpu_ms + (ms - g.cpu_ms) / 8;
    }
    g.spend = (g.presents & 15) == 0;
    g.spent = 0;
    if (!g.open) g.taken = g.followed = 0;
    g.handed = g.ordinary = g.broke = g.early_read = false;
    g_ready.store(!off && g.watch.Open(), std::memory_order_relaxed);
}

} // namespace na::j2::late_overlays12