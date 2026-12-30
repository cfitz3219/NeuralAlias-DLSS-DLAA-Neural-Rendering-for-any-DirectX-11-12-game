#include "host_dx12/native11/full_hud.hpp"

#include "core/shader_cache.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/native11/gliding.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native_d3d11/shared_resources.hpp"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::native11::full_hud {
namespace {

constexpr uint32_t kMaxDraws = 600;      // interface draws run again in one frame; a longer interface stays enlarged
// Not wanted any more only when nobody asked for this long AND for this many pictures: one slow picture (a menu that opens
// with a hitch of over half a second) is not a sign that nobody asks, and its interface would be the small one enlarged.
constexpr uint64_t kAskedMs = 500, kAskedPictures = 8;
constexpr uint64_t kPauseMs = 10000;     // after a frame with too many draws
constexpr uint64_t kKeepMs = 3000;       // its pictures stay this long after the last time they were wanted, unless memory is short

// ps_start: the small scene enlarged, and the same with every channel moved by a quarter towards the middle.
// ps_keep: what is left of that step after the interface = the share of the picture that stays visible.
constexpr char kSource[] = R"(
Texture2D<float4> a : register(t0);
Texture2D<float4> b : register(t1);
Texture2D<float4> scene : register(t2);
SamplerState lin : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) { V o; o.uv = float2((id << 1) & 2, id & 2); o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
float4 under(float2 uv) { return scene.SampleLevel(lin, uv, 0); }
float3 step_of(float3 c) { return c < 0.5 ? 0.25 : -0.25; }
// Two samplings of the same point differ in the last bits: right at the middle the step's direction is not relied on.
float3 left_of(float3 moved, float3 c) { return saturate(abs(c - 0.5) < 0.01 ? abs(moved) / 0.25 : moved / step_of(c)); }
struct Two { float4 a : SV_Target0; float4 b : SV_Target1; };
Two ps_start(V i) { Two o; o.a = under(i.uv); o.b = float4(o.a.rgb + step_of(o.a.rgb), o.a.a); return o; }
float4 ps_keep(V i) : SV_Target
{
    int3 p = int3(i.pos.xy, 0);
    float3 k = left_of(b.Load(p).rgb - a.Load(p).rgb, under(i.uv).rgb);
    return float4(k > 0.985 ? 1.0 : k, 1);
}
)";

// Our pictures are typeless where the format has such a family, so each can be read the way the game's view reads it.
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

struct State {
    ID3D11Device* owner = nullptr; // identity only
    bool broken = false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> start, keep_ps;
    ComPtr<ID3D11SamplerState> linear;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> depth;
    // The two layers, in the format the game's own view of its picture has
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> layer[2];
    ComPtr<ID3D11RenderTargetView> rtv[2];
    ComPtr<ID3D11ShaderResourceView> srv[2];
    // The pair the presenter reads
    std::shared_ptr<na::native_d3d11::SharedTexture> drawn, keep;
    std::vector<std::shared_ptr<na::native_d3d11::SharedTexture>> retired;
    ComPtr<ID3D11RenderTargetView> drawn_rtv, keep_rtv;
    DXGI_FORMAT drawn_view = DXGI_FORMAT_UNKNOWN;
    // This frame
    ComPtr<ID3D11ShaderResourceView> scene;
    float scale_x = 1.f, scale_y = 1.f;
    bool begun = false, finished = false, ready = false;
    uint32_t draws = 0;
    uint64_t pause_until = 0;
    uint64_t frames = 0, total_draws = 0, left_out = 0;
    const char* why = "not asked for";
} g;
std::atomic<uint64_t> g_size{0}, g_asked_ms{0}, g_asked_picture{0}, g_pictures{0};

void say(const char* why)
{
    if (std::strcmp(g.why, why) == 0) return;
    g.why = why;
    na::eventlog::Emit("full_hud11", "%s%s", *why ? "the interface stays enlarged: " : "the interface is drawn again at the screen's size", why);
}

// Everything our own passes and the second draws change, put back as it was. Inside OwnWorkScope the provider forwards
// these calls unobserved, so what is read here is what is really bound.
struct Saved {
    ID3D11DeviceContext* c;
    ComPtr<ID3D11InputLayout> layout;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11HullShader> hs; ComPtr<ID3D11DomainShader> ds;
    ID3D11ShaderResourceView* srv[3]{};
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend; float factor[4]{}; UINT mask = 0;
    ComPtr<ID3D11DepthStencilState> depth; UINT ref = 0;
    explicit Saved(ID3D11DeviceContext* context) : c(context)
    {
        c->IAGetInputLayout(&layout); c->IAGetPrimitiveTopology(&topology);
        c->VSGetShader(&vs, nullptr, nullptr); c->PSGetShader(&ps, nullptr, nullptr); c->GSGetShader(&gs, nullptr, nullptr);
        c->HSGetShader(&hs, nullptr, nullptr); c->DSGetShader(&ds, nullptr, nullptr);
        c->PSGetShaderResources(0, 3, srv); c->PSGetSamplers(0, 1, &sampler);
        c->RSGetState(&raster); c->OMGetBlendState(&blend, factor, &mask); c->OMGetDepthStencilState(&depth, &ref);
    }
    ~Saved()
    {
        c->IASetInputLayout(layout.Get()); c->IASetPrimitiveTopology(topology);
        c->VSSetShader(vs.Get(), nullptr, 0); c->PSSetShader(ps.Get(), nullptr, 0); c->GSSetShader(gs.Get(), nullptr, 0);
        c->HSSetShader(hs.Get(), nullptr, 0); c->DSSetShader(ds.Get(), nullptr, 0);
        c->PSSetShaderResources(0, 3, srv);
        for (auto* v : srv) if (v) v->Release();
        c->PSSetSamplers(0, 1, sampler.GetAddressOf());
        c->RSSetState(raster.Get()); c->OMSetBlendState(blend.Get(), factor, mask); c->OMSetDepthStencilState(depth.Get(), ref);
    }
    Saved(const Saved&) = delete;
    Saved& operator=(const Saved&) = delete;
};
struct SavedTargets {
    ID3D11DeviceContext* c;
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT nv = UINT(std::size(vp)), ns = UINT(std::size(sc)), count = 0;
    explicit SavedTargets(ID3D11DeviceContext* context) : c(context)
    {
        c->OMGetRenderTargets(UINT(std::size(rtv)), rtv, &dsv);
        for (UINT i = 0; i < std::size(rtv); ++i) if (rtv[i]) count = i + 1;
        c->RSGetViewports(&nv, vp); c->RSGetScissorRects(&ns, sc);
    }
    ~SavedTargets()
    {
        c->OMSetRenderTargets(count, rtv, dsv.Get());
        for (auto* v : rtv) if (v) v->Release();
        c->RSSetViewports(nv, vp); c->RSSetScissorRects(ns, sc);
    }
    // The game's own viewports and clip rectangles, at the screen's size.
    void SetScaled(float x, float y) const
    {
        D3D11_VIEWPORT v[std::size(vp)];
        D3D11_RECT s[std::size(sc)];
        for (UINT i = 0; i < nv; ++i) {
            v[i] = vp[i];
            v[i].TopLeftX *= x; v[i].Width *= x; v[i].TopLeftY *= y; v[i].Height *= y;
        }
        const auto edge = [](LONG at, float by) { return LONG(double(at) * by + (at < 0 ? -.5 : .5)); };
        for (UINT i = 0; i < ns; ++i) s[i] = {edge(sc[i].left, x), edge(sc[i].top, y), edge(sc[i].right, x), edge(sc[i].bottom, y)};
        c->RSSetViewports(nv, v); c->RSSetScissorRects(ns, s);
    }
    SavedTargets(const SavedTargets&) = delete;
    SavedTargets& operator=(const SavedTargets&) = delete;
};

bool ensure_programs(ID3D11Device* dev)
{
    if (g.owner != dev) { Release(); g.broken = false; g.vs.Reset(); g.owner = dev; }
    if (g.broken) return false;
    if (g.vs) return true;
    g.broken = true; // until everything below was made
    const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> err;
        return SUCCEEDED(::na::shader_cache::Compile(kSource, sizeof kSource - 1, "full_hud", nullptr, nullptr, entry, target, 0, 0, &out, &err));
    };
    ComPtr<ID3DBlob> v, s, k;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER; sd.MaxAnisotropy = 1; sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].SrcBlend = bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOp = bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_DEPTH_STENCIL_DESC dd{}; // depth and stencil off
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.FrontFace = dd.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
    ComPtr<ID3D11VertexShader> vs;
    if (!compile("vs", "vs_5_0", v) || !compile("ps_start", "ps_5_0", s) || !compile("ps_keep", "ps_5_0", k) ||
        FAILED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(s->GetBufferPointer(), s->GetBufferSize(), nullptr, &g.start)) ||
        FAILED(dev->CreatePixelShader(k->GetBufferPointer(), k->GetBufferSize(), nullptr, &g.keep_ps)) ||
        FAILED(dev->CreateSamplerState(&sd, &g.linear)) || FAILED(dev->CreateRasterizerState(&rd, &g.raster)) ||
        FAILED(dev->CreateBlendState(&bd, &g.blend)) || FAILED(dev->CreateDepthStencilState(&dd, &g.depth))) {
        say("its programs could not be made");
        return false;
    }
    g.vs = vs;
    g.broken = false;
    return true;
}

void retire(std::shared_ptr<na::native_d3d11::SharedTexture>& t)
{
    if (!t) return;
    g.retired.push_back(std::move(t)); // the presenter may still read it
    t.reset();
    if (g.retired.size() > 8) g.retired.erase(g.retired.begin());
}

// Ours, over the whole target. The caller holds a Saved and a SavedTargets.
void full_screen(ID3D11DeviceContext* c, ID3D11PixelShader* ps, UINT targets, ID3D11RenderTargetView* const* rtv, ID3D11ShaderResourceView* const (&srv)[3])
{
    const D3D11_VIEWPORT vp{0, 0, float(g.w), float(g.h), 0, 1};
    const float factor[4]{};
    c->OMSetRenderTargets(targets, rtv, nullptr); // first: a layer still bound as a target cannot be read
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g.vs.Get(), nullptr, 0); c->PSSetShader(ps, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0); c->HSSetShader(nullptr, nullptr, 0); c->DSSetShader(nullptr, nullptr, 0);
    c->PSSetShaderResources(0, 3, srv);
    c->PSSetSamplers(0, 1, g.linear.GetAddressOf());
    c->RSSetState(g.raster.Get()); c->RSSetViewports(1, &vp);
    c->OMSetBlendState(g.blend.Get(), factor, ~0u); c->OMSetDepthStencilState(g.depth.Get(), 0);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* const none[3]{};
    c->PSSetShaderResources(0, 3, none);
}

// The pair the presenter reads; `view` is how the game sees the shown picture.
bool ensure_pair(ID3D11Device* dev, ID3D12Device* effects, DXGI_FORMAT view)
{
    const DXGI_FORMAT typeless = typeless_of(view);
    if (!effects) return false;
    const bool same = g.drawn && g.keep && g.drawn->Description().width == g.w && g.drawn->Description().height == g.h &&
                      g.drawn->Description().format == typeless;
    if (!same) {
        g.drawn_rtv.Reset(); g.keep_rtv.Reset();
        retire(g.drawn); retire(g.keep);
        auto d = std::make_shared<na::native_d3d11::SharedTexture>(), k = std::make_shared<na::native_d3d11::SharedTexture>();
        if (FAILED(d->Create(dev, effects, {g.w, g.h, typeless, false})) ||
            FAILED(k->Create(dev, effects, {g.w, g.h, DXGI_FORMAT_R8G8B8A8_UNORM, false})) ||
            FAILED(dev->CreateRenderTargetView(k->Native(), nullptr, &g.keep_rtv)))
            return false;
        g.drawn = d; g.keep = k;
        const uint64_t px = uint64_t(g.w) * g.h;
        const uint64_t bpp = na::color::ViewFormat(g.format) == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
        na::vram::Set("full_hud", px * (2 * bpp + 4 + (na::color::ViewFormat(view) == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4)),
                      "the interface drawn at the screen's size");
    }
    if (!g.drawn_rtv || g.drawn_view != view) {
        g.drawn_rtv.Reset();
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        d.Format = view; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateRenderTargetView(g.drawn->Native(), &d, &g.drawn_rtv))) return false;
        g.drawn_view = view;
    }
    return true;
}

void write_keep(ID3D11DeviceContext* c)
{
    ID3D11RenderTargetView* target[] = {g.keep_rtv.Get()};
    ID3D11ShaderResourceView* const read[3] = {g.srv[0].Get(), g.srv[1].Get(), g.scene.Get()};
    const Saved saved(c);
    full_screen(c, g.keep_ps.Get(), 1, target, read);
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

void Begin(ID3D11DeviceContext* c, ID3D11Texture2D* scene)
{
    g.begun = g.finished = false;
    g.scene.Reset();
    if (!Wanted() || !c || !scene) return;
    if (GetTickCount64() < g.pause_until) return;
    const uint64_t size = g_size.load(std::memory_order_relaxed);
    const uint32_t w = uint32_t(size >> 32), h = uint32_t(size);
    D3D11_TEXTURE2D_DESC d{};
    scene->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) { say("the picture before the interface cannot be read"); return; }
    if (d.Width >= w || d.Height >= h) return; // drawn at the screen's size already
    const na::native11::OwnWorkScope own;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (!ensure_programs(dev.Get())) return;
    const SavedTargets targets(c);
    if (!targets.rtv[0]) return;
    D3D11_RENDER_TARGET_VIEW_DESC view{};
    targets.rtv[0]->GetDesc(&view); // blending happens in this view's terms, so ours has the same
    if (view.Format == DXGI_FORMAT_UNKNOWN) view.Format = d.Format;
    if (!g.layer[0] || g.w != w || g.h != h || g.format != view.Format) {
        if (na::memory_watch::Tight()) { say("the card's memory is nearly full"); return; }
        Release();
        g.w = w; g.h = h; g.format = view.Format;
        D3D11_TEXTURE2D_DESC t{};
        t.Width = w; t.Height = h; t.MipLevels = t.ArraySize = 1; t.Format = typeless_of(view.Format); t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = view.Format; rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC lv{};
        lv.Format = view.Format; lv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; lv.Texture2D.MipLevels = 1;
        for (int i = 0; i < 2; ++i)
            if (FAILED(dev->CreateTexture2D(&t, nullptr, &g.layer[i])) || FAILED(dev->CreateRenderTargetView(g.layer[i].Get(), &rv, &g.rtv[i])) ||
                FAILED(dev->CreateShaderResourceView(g.layer[i].Get(), &lv, &g.srv[i]))) {
                Release();
                say("its pictures could not be made");
                g.pause_until = GetTickCount64() + kPauseMs;
                return;
            }
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = view.Format; sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateShaderResourceView(scene, &sv, &g.scene))) { say("the picture before the interface cannot be read"); return; }
    ID3D11RenderTargetView* both[] = {g.rtv[0].Get(), g.rtv[1].Get()};
    ID3D11ShaderResourceView* const read[3] = {nullptr, nullptr, g.scene.Get()};
    {
        const Saved saved(c);
        full_screen(c, g.start.Get(), 2, both, read);
    }
    g.scale_x = float(w) / float(d.Width); g.scale_y = float(h) / float(d.Height);
    g.draws = 0;
    g.begun = true;
}

void Draw(ID3D11DeviceContext* c, const draw_replay::DrawArgs& a, IssueDraw issue, void* user)
{
    if (!g.begun) return;
    if (a.indirect) { ++g.left_out; return; }
    if (++g.draws > kMaxDraws) {
        g.begun = false;
        g.pause_until = GetTickCount64() + kPauseMs;
        say("the interface has too many draws to run them again");
        return;
    }
    const na::native11::OwnWorkScope own;
    {   // A second run would write these twice.
        ID3D11UnorderedAccessView* uav[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
        ID3D11Buffer* so[D3D11_SO_BUFFER_SLOT_COUNT]{};
        c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, UINT(std::size(uav)), uav);
        c->SOGetTargets(UINT(std::size(so)), so);
        bool writes = false;
        for (auto* v : uav) if (v) { writes = true; v->Release(); }
        for (auto* b : so) if (b) { writes = true; b->Release(); }
        if (writes) { ++g.left_out; return; }
    }
    const SavedTargets targets(c);
    targets.SetScaled(g.scale_x, g.scale_y);
    for (int i = 0; i < 2; ++i) {
        c->OMSetRenderTargets(1, g.rtv[i].GetAddressOf(), nullptr);
        issue(c, a, user);
    }
    ++g.total_draws;
    gliding::Replayed();
}

bool Replaying() { return g.begun; }
void Dropped() { g.begun = false; }

void Finish(ID3D11DeviceContext* c, ID3D12Device* effects, ID3D11Resource* sheet, const draw_replay::DrawArgs& a, IssueDraw issue, void* user)
{
    if (!g.begun || a.indirect || !sheet) return;
    g.begun = false;
    const na::native11::OwnWorkScope own;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    const SavedTargets targets(c);
    if (targets.count != 1 || !targets.rtv[0]) return;
    {   // A blended final draw needs the shown picture's own background, which exists only at the small size.
        ComPtr<ID3D11BlendState> b; float f[4]; UINT m = 0;
        c->OMGetBlendState(&b, f, &m);
        D3D11_BLEND_DESC bd{};
        if (b) b->GetDesc(&bd);
        if (bd.RenderTarget[0].BlendEnable) { say("the game's final draw is blended"); return; }
    }
    D3D11_RENDER_TARGET_VIEW_DESC view{};
    targets.rtv[0]->GetDesc(&view);
    ComPtr<ID3D11Resource> shown;
    targets.rtv[0]->GetResource(&shown);
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(shown.As(&t))) return;
    D3D11_TEXTURE2D_DESC td{};
    t->GetDesc(&td);
    const DXGI_FORMAT seen = view.Format != DXGI_FORMAT_UNKNOWN ? view.Format : td.Format;
    if (!ensure_pair(dev.Get(), effects, seen)) { say("the pictures shared with the presenter could not be made"); return; }
    // The sheet's place in the final draw is taken by our layer.
    ID3D11ShaderResourceView* bound[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
    c->PSGetShaderResources(0, UINT(std::size(bound)), bound);
    std::vector<UINT> swapped;
    for (UINT i = 0; i < std::size(bound); ++i) {
        if (!bound[i]) continue;
        ComPtr<ID3D11Resource> r;
        bound[i]->GetResource(&r);
        if (r.Get() == sheet) swapped.push_back(i);
    }
    if (!swapped.empty()) {
        c->OMSetRenderTargets(1, g.drawn_rtv.GetAddressOf(), nullptr); // our layer is no target any more, so it can be read
        for (UINT i : swapped) {
            D3D11_SHADER_RESOURCE_VIEW_DESC as_game{};
            bound[i]->GetDesc(&as_game);
            ComPtr<ID3D11ShaderResourceView> v = g.srv[0];
            if (as_game.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && as_game.Format != g.format && typeless_of(as_game.Format) == typeless_of(g.format)) {
                as_game.Texture2D = {0, 1};
                v.Reset();
                if (FAILED(dev->CreateShaderResourceView(g.layer[0].Get(), &as_game, &v))) v = g.srv[0];
            }
            c->PSSetShaderResources(i, 1, v.GetAddressOf());
        }
        targets.SetScaled(g.scale_x, g.scale_y);
        issue(c, a, user);
        for (UINT i : swapped) c->PSSetShaderResources(i, 1, &bound[i]);
        write_keep(c);
        g.finished = true;
    } else say("the game's final draw does not read the interface's picture directly");
    for (auto* v : bound) if (v) v->Release();
}

void FinishDirect(ID3D11DeviceContext* c, ID3D12Device* effects)
{
    if (!g.begun || !c) return;
    g.begun = false;
    const na::native11::OwnWorkScope own;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    const SavedTargets targets(c);
    if (!ensure_pair(dev.Get(), effects, g.format)) { say("the pictures shared with the presenter could not be made"); return; }
    c->OMSetRenderTargets(0, nullptr, nullptr);
    c->CopyResource(g.drawn->Native(), g.layer[0].Get());
    write_keep(c);
    g.finished = true;
}

bool EndFrame()
{
    g_pictures.fetch_add(1, std::memory_order_relaxed);
    g.ready = g.finished;
    g.begun = g.finished = false;
    g.scene.Reset();
    if (g.ready) { ++g.frames; say(""); }
    // Not wanted for a moment (the start of the interface is looked for): the pictures stay, or the menu that comes back is
    // shown from new ones. A card with little room gets them back at once.
    if (g.layer[0] && !Wanted()) {
        const uint64_t asked = g_asked_ms.load(std::memory_order_relaxed);
        if (!asked || GetTickCount64() - asked >= kKeepMs || na::memory_watch::Crowded() || na::memory_watch::Tight()) Release();
    }
    return g.ready;
}

bool Pair(ID3D12Resource** drawn, ID3D12Resource** keep)
{
    if (!g.ready || !g.drawn || !g.keep) return false;
    *drawn = g.drawn->Effects(); *keep = g.keep->Effects();
    g.ready = false;
    return true;
}

void Release()
{
    g.scene.Reset();
    for (int i = 0; i < 2; ++i) { g.srv[i].Reset(); g.rtv[i].Reset(); g.layer[i].Reset(); }
    g.drawn_rtv.Reset(); g.keep_rtv.Reset(); g.drawn_view = DXGI_FORMAT_UNKNOWN;
    g.drawn.reset(); g.keep.reset(); g.retired.clear(); // the presenter's own list holds what it still reads
    g.begun = g.finished = g.ready = false;
    na::vram::Set("full_hud", 0, "not needed");
}

int FormatStatus(char* out, size_t capacity)
{
    return std::snprintf(out, capacity, " full_hud11{wanted=%d size=%ux%u frames=%llu draws=%llu left_out=%llu why=\"%s\"}", Wanted() ? 1 : 0, g.w, g.h,
                         static_cast<unsigned long long>(g.frames), static_cast<unsigned long long>(g.total_draws), static_cast<unsigned long long>(g.left_out), g.why);
}

} // namespace na::native11::full_hud
