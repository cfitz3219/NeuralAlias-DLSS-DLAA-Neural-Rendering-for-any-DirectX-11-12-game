#include "host_dx12/j2/full_hud12.hpp"
#include "host_dx12/j2/gliding12.hpp"

#include "core/shader_cache.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/observe/operation_snapshot.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/scale/scoped_bindings.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::j2::full_hud12 {
namespace {

constexpr uint32_t kMaxDraws = 600;     // as native11/full_hud
// Not wanted any more only when nobody asked for this long AND for this many pictures: one slow picture (a menu that opens
// with a hitch of over half a second) is not a sign that nobody asks, and its interface would be the small one enlarged.
constexpr uint64_t kAskedMs = 500, kAskedPictures = 8;
constexpr uint64_t kPauseMs = 10000;
constexpr uint64_t kKeepPresents = 16;  // what a list in flight may still read lives on this long
constexpr size_t kRecordings = 4;       // frames recorded ahead of their submission

constexpr D3D12_RESOURCE_STATES RT = D3D12_RESOURCE_STATE_RENDER_TARGET, PS = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

// The rules of native11/full_hud.cpp, word for word: ps_start fills both layers, cs_keep reads what is left of the step.
constexpr char kSource[] = R"(
Texture2D<float4> a : register(t0);
Texture2D<float4> b : register(t1);
Texture2D<float4> scene : register(t2);
RWTexture2D<float4> keep : register(u0);
SamplerState lin : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) { V o; o.uv = float2((id << 1) & 2, id & 2); o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
float4 under(float2 uv) { return scene.SampleLevel(lin, uv, 0); }
float3 step_of(float3 c) { return c < 0.5 ? 0.25 : -0.25; }
// Two samplings of the same point differ in the last bits: right at the middle the step's direction is not relied on.
float3 left_of(float3 moved, float3 c) { return saturate(abs(c - 0.5) < 0.01 ? abs(moved) / 0.25 : moved / step_of(c)); }
struct Two { float4 a : SV_Target0; float4 b : SV_Target1; };
Two ps_start(V i) { Two o; o.a = under(i.uv); o.b = float4(o.a.rgb + step_of(o.a.rgb), o.a.a); return o; }
[numthreads(8, 8, 1)]
void cs_keep(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    keep.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    int3 p = int3(id.xy, 0);
    float3 k = left_of(b.Load(p).rgb - a.Load(p).rgb, under((id.xy + 0.5) / float2(w, h)).rgb);
    keep[id.xy] = float4(k > 0.985 ? 1.0 : k, 1);
}
)";

DXGI_FORMAT typeless_of(DXGI_FORMAT f)
{
    switch (na::color::ViewFormat(f)) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default: return f;
    }
}

struct Recording {
    uint64_t list = 0, recording = 0;             // where the interface is drawn
    uint64_t final_list = 0, final_recording = 0; // whose submission completes it (0: no final draw yet)
    ComPtr<ID3D12Resource> scene;
    ComPtr<ID3D12DescriptorHeap> views; // over the layers and `scene`: a game that works ahead records the next picture, with another scene, before this one is shown
    D3D12_RESOURCE_STATES scene_state{};
    float sx = 1.f, sy = 1.f;
    uint32_t draws = 0;
    bool direct = false, stopped = false;
};

struct State {
    std::mutex m;
    ID3D12Device* owner = nullptr; // identity only
    bool broken = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3DBlob> vs, ps;
    ComPtr<ID3D12PipelineState> keep_pso;
    std::vector<std::pair<DXGI_FORMAT, ComPtr<ID3D12PipelineState>>> start;
    ComPtr<ID3D12DescriptorHeap> rtv; // 0, 1: the layers; 2: the final draw's picture
    UINT rtv_step = 0, view_step = 0;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, rtv_format = DXGI_FORMAT_UNKNOWN; // the layers' views; what `rtv` 0 and 1 hold
    ComPtr<ID3D12Resource> layer[2], drawn, keep; // RENDER_TARGET, RENDER_TARGET, UNORDERED_ACCESS at rest
    ComPtr<ID3D12DescriptorHeap> views;           // t0 t1 t2 u0, for `views_scene`; a new heap for every other scene picture
    ComPtr<ID3D12Resource> views_scene;           // held, or a new picture at a freed one's address would pass for it
    std::shared_ptr<na::scale::ShaderDescriptorArena> arena;
    std::vector<Recording> recordings;
    Recording ready;
    bool has_ready = false, resolving = false, scene_moved = false;
    struct Old { ComPtr<IUnknown> object; std::shared_ptr<const void> plan; uint64_t until; };
    std::vector<Old> old;
    uint64_t presents = 0, pause_until = 0;
    uint64_t frames = 0, total_draws = 0, left_out = 0;
    const char* why = "not asked for";
} g;
std::atomic<uint64_t> g_size{0}, g_asked_ms{0}, g_asked_picture{0}, g_pictures{0};
std::atomic<bool> g_open{false}; // some recording has begun: Draw is worth a look

// std::erase_if is C++20; this library is built as C++17.
template <class T, class P> void erase_if(std::vector<T>& v, P p) { v.erase(std::remove_if(v.begin(), v.end(), p), v.end()); }

void say(const char* why)
{
    if (std::strcmp(g.why, why) == 0) return;
    g.why = why;
    na::eventlog::Emit("full_hud12", "%s%s", *why ? "the interface stays enlarged: " : "the interface is drawn again at the screen's size", why);
}

D3D12_RESOURCE_BARRIER moved(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

template <class T> void retire(ComPtr<T>& t)
{
    if (t) g.old.push_back({t, nullptr, g.presents + kKeepPresents});
    t.Reset();
}

void release_locked(const char* why)
{
    for (auto& l : g.layer) retire(l);
    retire(g.drawn); retire(g.keep); retire(g.views); retire(g.views_scene);
    g.recordings.clear(); g.ready = {}; g.has_ready = false; g.resolving = false;
    g.rtv_format = DXGI_FORMAT_UNKNOWN;
    g_open.store(false, std::memory_order_relaxed);
    na::vram::Set("full_hud", 0, why);
}

bool make(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out, const wchar_t* name)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1; d.Flags = flags;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)))) return false;
    out->SetName(name);
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE rtv_at(UINT i)
{
    auto h = g.rtv->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(i) * g.rtv_step;
    return h;
}

void write_rtv(ID3D12Device* dev, UINT i, ID3D12Resource* r, DXGI_FORMAT f)
{
    D3D12_RENDER_TARGET_VIEW_DESC d{};
    d.Format = f; d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(r, &d, rtv_at(i));
}

bool ensure_programs(ID3D12Device* dev)
{
    if (g.owner != dev) {
        release_locked("another device");
        g.root.Reset(); g.vs.Reset(); g.ps.Reset(); g.keep_pso.Reset(); g.start.clear(); g.rtv.Reset();
        g.arena = std::make_shared<na::scale::ShaderDescriptorArena>();
        g.broken = false; g.owner = dev;
    }
    if (g.broken) return false;
    if (g.keep_pso) return true;
    g.broken = true; // until everything below was made
    const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> err;
        return SUCCEEDED(::na::shader_cache::Compile(kSource, sizeof kSource - 1, "full_hud12", nullptr, nullptr, entry, target, 0, 0, &out, &err));
    };
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
    D3D12_ROOT_PARAMETER p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p.DescriptorTable = {2, ranges};
    D3D12_STATIC_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    const D3D12_ROOT_SIGNATURE_DESC rd{1, &p, 1, &s, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, cs;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12PipelineState> keep;
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    if (!compile("vs", "vs_5_0", g.vs) || !compile("ps_start", "ps_5_0", g.ps) || !compile("cs_keep", "cs_5_0", cs) ||
        FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g.root))) ||
        FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtv)))) {
        say("its programs could not be made");
        return false;
    }
    cd.pRootSignature = g.root.Get();
    cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (FAILED(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&keep)))) { say("its programs could not be made"); return false; }
    g.rtv_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.view_step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.keep_pso = keep;
    g.broken = false;
    return true;
}

ID3D12PipelineState* start_for(ID3D12Device* dev, DXGI_FORMAT f)
{
    for (const auto& e : g.start) if (e.first == f) return e.second.Get();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g.root.Get();
    d.VS = {g.vs->GetBufferPointer(), g.vs->GetBufferSize()};
    d.PS = {g.ps->GetBufferPointer(), g.ps->GetBufferSize()};
    for (auto& t : d.BlendState.RenderTarget) {
        t.SrcBlend = t.SrcBlendAlpha = D3D12_BLEND_ONE; t.DestBlend = t.DestBlendAlpha = D3D12_BLEND_ZERO;
        t.BlendOp = t.BlendOpAlpha = D3D12_BLEND_OP_ADD; t.LogicOp = D3D12_LOGIC_OP_NOOP;
        t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    d.SampleMask = ~0u;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 2; d.RTVFormats[0] = d.RTVFormats[1] = f;
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)); // a refused format stays refused
    g.start.push_back({f, pso});
    return pso.Get();
}

// Both layers, what stays visible, and one table over them for this scene picture.
bool ensure_pictures(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT view, ID3D12Resource* scene)
{
    if (!g.layer[0] || g.w != w || g.h != h || g.format != view) {
        if (na::memory_watch::Tight()) { say("the card's memory is nearly full"); return false; }
        release_locked("another size");
        g.w = w; g.h = h; g.format = view;
        if (!make(dev, w, h, typeless_of(view), D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT, g.layer[0], L"NeuralAlias interface at full size") ||
            !make(dev, w, h, typeless_of(view), D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT, g.layer[1], L"NeuralAlias interface at full size (step)") ||
            !make(dev, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, UA, g.keep, L"NeuralAlias picture under the interface")) {
            release_locked("could not be made");
            say("its pictures could not be made");
            g.pause_until = GetTickCount64() + kPauseMs;
            return false;
        }
        const uint64_t bpp = na::color::ViewFormat(view) == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
        na::vram::Set("full_hud", uint64_t(w) * h * (3 * bpp + 4), "the interface drawn at the screen's size");
    }
    if (g.rtv_format != view) {
        write_rtv(dev, 0, g.layer[0].Get(), view); write_rtv(dev, 1, g.layer[1].Get(), view);
        g.rtv_format = view;
    }
    if (g.views && g.views_scene.Get() == scene) return true;
    retire(g.views); retire(g.views_scene);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.views)))) { say("its views could not be made"); return false; }
    auto at = g.views->GetCPUDescriptorHandleForHeapStart();
    ID3D12Resource* const read[3] = {g.layer[0].Get(), g.layer[1].Get(), scene};
    for (ID3D12Resource* r : read) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = view; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(r, &v, at);
        at.ptr += g.view_step;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.Format = DXGI_FORMAT_R8G8B8A8_UNORM; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(g.keep.Get(), nullptr, &u, at);
    g.views_scene = scene;
    return true;
}

void set_scaled(ID3D12GraphicsCommandList* l, const na::observe::DrawInfo& d, float sx, float sy)
{
    D3D12_VIEWPORT v[16]{};
    D3D12_RECT s[16]{};
    const UINT nv = (std::min)(d.viewport_count, 16u), ns = (std::min)(d.scissor_count, 16u);
    for (UINT i = 0; i < nv; ++i) {
        const float* f = d.viewports[i];
        v[i] = {f[0] * sx, f[1] * sy, f[2] * sx, f[3] * sy, f[4], f[5]};
    }
    const auto edge = [](int32_t at, float by, uint32_t most) { return LONG(std::clamp(std::floor(double(at) * by + .5), 0.0, double(most))); };
    for (UINT i = 0; i < ns; ++i) s[i] = {edge(d.scissors[i][0], sx, g.w), edge(d.scissors[i][1], sy, g.h), edge(d.scissors[i][2], sx, g.w), edge(d.scissors[i][3], sy, g.h)};
    l->RSSetViewports(nv, v);
    l->RSSetScissorRects(ns, s);
}

void issue(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& c)
{
    if (c.kind == na::observe::ShaderKind::DrawIndexed)
        l->DrawIndexedInstanced(UINT(c.args[0]), UINT(c.args[1]), UINT(c.args[2]), INT(c.args[3]), UINT(c.args[4]));
    else
        l->DrawInstanced(UINT(c.args[0]), UINT(c.args[1]), UINT(c.args[2]), UINT(c.args[3]));
}

Recording* find_locked(uint64_t list, uint64_t recording)
{
    for (auto it = g.recordings.rbegin(); it != g.recordings.rend(); ++it)
        if (it->list == list && it->recording == recording) return &*it;
    return nullptr;
}

bool can_repeat(const na::observe::DrawInfo& d)
{
    return d.restorable && d.shader_readonly && !d.pixel_count_active && d.rt_count == 1 && d.pso_rt_count == 1 && d.samples == 1 &&
           d.rtv_format && d.viewport_count && d.scissor_count;
}
} // namespace

void Want(uint32_t w, uint32_t h)
{
    g_size.store(uint64_t(w) << 32 | h, std::memory_order_relaxed);
    g_asked_picture.store(g_pictures.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_asked_ms.store(w && h ? GetTickCount64() : 0, std::memory_order_relaxed);
}
bool Wanted()
{
    const uint64_t asked = g_asked_ms.load(std::memory_order_relaxed);
    return asked && (GetTickCount64() - asked < kAskedMs ||
                     g_pictures.load(std::memory_order_relaxed) - g_asked_picture.load(std::memory_order_relaxed) < kAskedPictures);
}

void Begin(ID3D12GraphicsCommandList* l, ID3D12Resource* scene, D3D12_RESOURCE_STATES state, bool direct)
{
    if (!Wanted() || !l || !scene) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (GetTickCount64() < g.pause_until) return;
    const uint64_t list = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
    if (!list) return;
    erase_if(g.recordings, [&](const Recording& r) { return r.list == list; }); // an earlier copy point, or a list used again
    const uint64_t size = g_size.load(std::memory_order_relaxed);
    const uint32_t w = uint32_t(size >> 32), h = uint32_t(size);
    const auto sd = scene->GetDesc();
    if (!sd.Width || !sd.Height || sd.Width >= w || sd.Height >= h) return; // drawn at the screen's size already
    na::observe::DrawInfo d{};
    if (!na::observe::ListDrawState(l, d) || !d.restorable || !d.rtv_format || !na::observe::ListRasterStateRestorable(l)) {
        say("the game's state could not be put back after our own draws");
        return;
    }
    const DXGI_FORMAT view = static_cast<DXGI_FORMAT>(d.rtv_format); // blending happens in this view's terms, so ours has the same
    if (typeless_of(view) != typeless_of(sd.Format)) { say("the picture before the interface has another format"); return; }
    ComPtr<ID3D12Device> dev;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev))) || !ensure_programs(dev.Get())) return;
    ID3D12PipelineState* const start = start_for(dev.Get(), view);
    if (!start) { say("its programs could not be made"); return; }
    if (!ensure_pictures(dev.Get(), w, h, view, scene)) return;

    if (state != PS) { const auto b = moved(scene, state, PS); l->ResourceBarrier(1, &b); }
    ID3D12DescriptorHeap* heap = g.views.Get();
    l->SetDescriptorHeaps(1, &heap);
    l->SetGraphicsRootSignature(g.root.Get());
    l->SetPipelineState(start);
    l->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    const D3D12_CPU_DESCRIPTOR_HANDLE both[2] = {rtv_at(0), rtv_at(1)};
    l->OMSetRenderTargets(2, both, FALSE, nullptr);
    const D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sc);
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->DrawInstanced(3, 1, 0, 0);
    if (state != PS) { const auto b = moved(scene, PS, state); l->ResourceBarrier(1, &b); }
    if (!na::observe::RestoreListState(l)) { // asked for above; never tried again if it happens after all
        g.broken = true;
        say("the game's state could not be put back");
        return;
    }
    Recording r;
    r.list = list; r.recording = recording;
    if (direct) { r.final_list = list; r.final_recording = recording; }
    r.scene = scene; r.views = g.views; r.scene_state = state; r.direct = direct;
    r.sx = float(w) / float(sd.Width); r.sy = float(h) / float(sd.Height);
    if (g.recordings.size() >= kRecordings) g.recordings.erase(g.recordings.begin());
    g.recordings.push_back(std::move(r));
    g_open.store(true, std::memory_order_relaxed);
}

bool Replaying(ID3D12GraphicsCommandList* l)
{
    if (!g_open.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(g.m);
    const Recording* r = find_locked(uint64_t(na::observe::IdOf(l)), na::observe::ListRecording(l));
    return r && !r->stopped && g.layer[0];
}

void Draw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call)
{
    if (!g_open.load(std::memory_order_relaxed) || call.kind == na::observe::ShaderKind::Dispatch) return;
    std::lock_guard<std::mutex> lock(g.m);
    Recording* r = find_locked(uint64_t(na::observe::IdOf(l)), na::observe::ListRecording(l));
    if (!r || r->stopped || !g.layer[0]) return;
    na::observe::DrawInfo d{};
    if (call.indirect || !na::observe::ListDrawState(l, d)) { ++g.left_out; return; }
    if (d.ds && d.depth_enable == 1) return; // scene work, not the interface
    if (!can_repeat(d)) { ++g.left_out; return; }
    const DXGI_FORMAT view = static_cast<DXGI_FORMAT>(d.rtv_format);
    if (typeless_of(view) != typeless_of(g.format)) { ++g.left_out; return; }
    if (++r->draws > kMaxDraws) {
        r->stopped = true;
        g.pause_until = GetTickCount64() + kPauseMs;
        say("the interface has too many draws to run them again");
        return;
    }
    if (g.rtv_format != view) {
        ComPtr<ID3D12Device> dev;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return;
        write_rtv(dev.Get(), 0, g.layer[0].Get(), view); write_rtv(dev.Get(), 1, g.layer[1].Get(), view);
        g.rtv_format = view;
    }
    if (float x, y; gliding12::Shift(l, x, y), x != 0 || y != 0) for (UINT i = 0; i < (std::min)(d.viewport_count, 16u); ++i) { d.viewports[i][0] += x; d.viewports[i][1] += y; }
    set_scaled(l, d, r->sx, r->sy);
    for (UINT i = 0; i < 2; ++i) {
        const auto target = rtv_at(i);
        l->OMSetRenderTargets(1, &target, FALSE, nullptr);
        issue(l, call);
    }
    if (!na::observe::RestoreBindingState(l, false, false, 0, true, true, true)) {
        r->stopped = true; g.broken = true;
        say("the game's render target could not be put back");
        return;
    }
    ++g.total_draws;
    gliding12::Replayed();
}

void Dropped(ID3D12GraphicsCommandList* l)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    const uint64_t list = uint64_t(na::observe::IdOf(l));
    std::lock_guard<std::mutex> lock(g.m);
    erase_if(g.recordings, [&](const Recording& r) { return r.list == list; });
}

bool Finish(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t sheet, DXGI_FORMAT shown)
{
    if (!g_open.load(std::memory_order_relaxed) || call.indirect) return true;
    std::lock_guard<std::mutex> lock(g.m);
    const uint64_t list = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
    Recording* r = find_locked(list, recording);
    if (!r && !g.recordings.empty()) r = &g.recordings.back(); // drawn in a list of its own
    if (!r || r->stopped || r->direct || r->final_list || !g.layer[0]) return true;
    na::observe::DrawInfo d{};
    na::observe::NativeOperation op;
    na::observe::ShaderState bound;
    if (!na::observe::ListDrawState(l, d) || !can_repeat(d) || !na::observe::ListRasterStateRestorable(l)) { say("the game's final draw cannot be run again"); return true; }
    if (d.blend_class != 1) { say("the game's final draw is blended"); return true; }
    if (!na::observe::ListNativeOperation(l, false, op) || !na::observe::ListShaderState(l, false, bound)) { say("what the game's final draw reads is not known"); return true; }
    ComPtr<ID3D12Device> dev;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return true;

    // The sheet's place in the final draw is taken by our layer; everything else it reads stays the game's.
    na::scale::BindingSpec spec;
    spec.root = op.root; spec.descriptors = g.arena;
    spec.native_extent = spec.render_extent = {g.w, g.h}; // the viewports are set below
    for (const auto& t : op.tables) spec.tables.push_back({t.param, t.first});
    bool found = false;
    for (const auto& o : op.descriptors) {
        na::scale::ShaderView v;
        const auto empty = [&] {
            v = {};
            v.srv.Format = DXGI_FORMAT_R8_UNORM; v.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.srv.Texture2D.MipLevels = 1;
        };
        if (!o.used) empty();
        else if (o.view.kind == NA_DESC_CBV) { v.kind = na::scale::ShaderView::Kind::NativeCbv; v.cbv = o.view.cbv; }
        else if (o.view.kind != NA_DESC_SRV) { say("the game's final draw reads something we cannot give it again"); return true; }
        else if (o.view.resource == sheet) {
            v.resource = g.layer[0];
            v.srv.Format = g.format;
            v.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (o.view.explicit_view) {
                if (o.view.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D || o.view.srv.Texture2D.MostDetailedMip) { say("the game's final draw reads the interface's picture in a way of its own"); return true; }
                if (o.view.srv.Format != DXGI_FORMAT_UNKNOWN && typeless_of(o.view.srv.Format) == typeless_of(g.format)) v.srv.Format = o.view.srv.Format;
                v.srv.Shader4ComponentMapping = o.view.srv.Shader4ComponentMapping;
            }
            v.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.srv.Texture2D = {0, 1, 0, 0};
            found = true;
        } else {
            v.resource = o.resource; v.srv = o.view.srv; v.default_view = !o.view.explicit_view;
            if (!v.resource && v.default_view) empty();
        }
        spec.views.push_back(std::move(v));
    }
    if (!found) { say("the game's final draw does not read the interface's picture directly"); return true; }
    const DXGI_FORMAT view = static_cast<DXGI_FORMAT>(d.rtv_format), family = typeless_of(shown);
    if (typeless_of(view) != family) { say("the shown picture has another format"); return true; }
    if (g.drawn) {
        const auto dd = g.drawn->GetDesc();
        if (dd.Width != g.w || dd.Height != g.h || dd.Format != family) retire(g.drawn);
    }
    if (!g.drawn && !make(dev.Get(), g.w, g.h, family, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RT, g.drawn, L"NeuralAlias interface at full size (shown)")) {
        say("its pictures could not be made");
        return true;
    }
    std::string error;
    const auto plan = na::scale::PreparedBindings::Create(dev.Get(), std::move(spec), error);
    if (!plan || !plan->ShaderHeap()) { say("the final draw's inputs could not be prepared"); return true; }
    g.old.push_back({nullptr, plan, g.presents + kKeepPresents});
    write_rtv(dev.Get(), 2, g.drawn.Get(), view);

    { const auto b = moved(g.layer[0].Get(), RT, PS); l->ResourceBarrier(1, &b); }
    ID3D12DescriptorHeap* heaps[2] = {plan->ShaderHeap(), bound.samplers};
    l->SetDescriptorHeaps(bound.samplers ? 2 : 1, heaps);
    const auto base = plan->ShaderHeap()->GetGPUDescriptorHandleForHeapStart();
    for (const auto& t : plan->Spec().tables) l->SetGraphicsRootDescriptorTable(t.param, {base.ptr + UINT64(plan->ShaderOffset() + t.first) * g.view_step});
    for (UINT i = 0; i < bound.count; ++i) if (bound.tables[i].sampler) l->SetGraphicsRootDescriptorTable(bound.tables[i].param, {bound.tables[i].handle});
    const auto target = rtv_at(2);
    l->OMSetRenderTargets(1, &target, FALSE, nullptr);
    set_scaled(l, d, r->sx, r->sy);
    issue(l, call);
    { const auto b = moved(g.layer[0].Get(), PS, RT); l->ResourceBarrier(1, &b); }
    if (!na::observe::RestoreListState(l)) { g.broken = true; say("the game's state could not be put back"); return false; }
    r->final_list = list; r->final_recording = recording;
    return true;
}

void Submitted(uint64_t list, uint64_t recording)
{
    if (!g_open.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g.m);
    for (size_t i = 0; i < g.recordings.size(); ++i) {
        const Recording& r = g.recordings[i];
        if (r.final_list != list || r.final_recording != recording) continue;
        g.has_ready = !r.stopped;
        g.ready = r;
        g.recordings.erase(g.recordings.begin(), g.recordings.begin() + std::ptrdiff_t(i) + 1); // older ones never came
        return;
    }
}

bool Resolve(ID3D12GraphicsCommandList* l, ID3D12Resource* readable, uint32_t w, uint32_t h, ID3D12Resource** drawn, ID3D12Resource** keep)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.has_ready) return false;
    g.has_ready = false;
    ID3D12Resource* const scene = g.ready.scene.Get();
    if (g.w != w || g.h != h || !g.layer[0] || !g.keep || !g.ready.views || (!g.ready.direct && !g.drawn)) return false;
    g.scene_moved = scene != readable;
    std::vector<D3D12_RESOURCE_BARRIER> b = {moved(g.layer[0].Get(), RT, NPS), moved(g.layer[1].Get(), RT, NPS)};
    if (!g.ready.direct) b.push_back(moved(g.drawn.Get(), RT, NPS));
    if (g.scene_moved) b.push_back(moved(scene, g.ready.scene_state, NPS));
    l->ResourceBarrier(UINT(b.size()), b.data());
    ID3D12DescriptorHeap* heap = g.ready.views.Get();
    l->SetDescriptorHeaps(1, &heap);
    l->SetComputeRootSignature(g.root.Get());
    l->SetPipelineState(g.keep_pso.Get());
    l->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    { const auto t = moved(g.keep.Get(), UA, NPS); l->ResourceBarrier(1, &t); }
    *drawn = g.ready.direct ? g.layer[0].Get() : g.drawn.Get();
    *keep = g.keep.Get();
    g.resolving = true;
    ++g.frames;
    say("");
    return true;
}

void Resolved(ID3D12GraphicsCommandList* l)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.resolving) return;
    g.resolving = false;
    std::vector<D3D12_RESOURCE_BARRIER> b = {moved(g.layer[0].Get(), NPS, RT), moved(g.layer[1].Get(), NPS, RT), moved(g.keep.Get(), NPS, UA)};
    if (!g.ready.direct) b.push_back(moved(g.drawn.Get(), NPS, RT));
    if (g.scene_moved) b.push_back(moved(g.ready.scene.Get(), NPS, g.ready.scene_state));
    l->ResourceBarrier(UINT(b.size()), b.data());
    g.old.push_back({g.ready.scene, nullptr, g.presents + kKeepPresents});
    g.ready = {};
}

void Present()
{
    std::lock_guard<std::mutex> lock(g.m);
    ++g.presents;
    g_pictures.fetch_add(1, std::memory_order_relaxed);
    erase_if(g.old, [](const State::Old& o) { return o.until <= g.presents; });
    if (g.layer[0] && !Wanted()) release_locked("not needed");
}

int FormatStatus(char* out, size_t capacity)
{
    std::lock_guard<std::mutex> lock(g.m);
    return std::snprintf(out, capacity, "full_hud12{wanted=%d size=%ux%u frames=%llu draws=%llu left_out=%llu why=\"%s\"}", Wanted() ? 1 : 0, g.w, g.h,
                         static_cast<unsigned long long>(g.frames), static_cast<unsigned long long>(g.total_draws), static_cast<unsigned long long>(g.left_out), g.why);
}

} // namespace na::j2::full_hud12
