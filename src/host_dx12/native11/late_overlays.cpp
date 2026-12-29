#include "host_dx12/native11/late_overlays.hpp"

#include "core/shader_cache.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/native11/input_provider.hpp"

#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using neural_alias::LateAnswer;

namespace na::native11::late_overlays {
namespace {

constexpr UINT kMost = 4; // pictures averaged

// ps_cut: a pixel whose depth was written nearer since the last piece hides what the layer holds there.
// ps_depth: the scene's depth into the layer's own, for draws that test it. ps_bit: one bit of the game's stencil, carried into ours. ps_lay: the average, laid over the scene.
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

struct Constants { UINT count, bits, less_is_nearer, pad; };

// One frame in 300 is timed on the card: a pair of times around each piece of our own work.
struct Timer {
    static constexpr UINT kPairs = neural_alias::kLateDraws + 50;
    ComPtr<ID3D11Query> disjoint, at[kPairs * 2];
    UINT used = 0, wait = 0;
    bool on = false, pending = false;
    double ms = -1;
    void Begin(ID3D11DeviceContext* c, ID3D11Device* dev)
    {
        if (pending || on || ++wait < 300) return;
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        if (!disjoint && FAILED(dev->CreateQuery(&q, &disjoint))) return;
        wait = used = 0;
        on = true;
        c->Begin(disjoint.Get());
    }
    void Mark(ID3D11DeviceContext* c)
    {
        if (!on || used >= kPairs * 2) return;
        if (!at[used]) {
            ComPtr<ID3D11Device> dev;
            c->GetDevice(&dev);
            const D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP, 0};
            if (FAILED(dev->CreateQuery(&q, &at[used]))) return;
        }
        c->End(at[used++].Get());
    }
    void End(ID3D11DeviceContext* c)
    {
        if (!on) return;
        on = false;
        pending = true;
        c->End(disjoint.Get());
    }
    void Read(ID3D11DeviceContext* c)
    {
        if (!pending) return;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
        if (c->GetData(disjoint.Get(), &d, sizeof d, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
        pending = false;
        if (d.Disjoint || !d.Frequency) return;
        UINT64 sum = 0;
        for (UINT i = 0; i + 1 < used; i += 2) {
            UINT64 a = 0, b = 0;
            if (c->GetData(at[i].Get(), &a, sizeof a, 0) != S_OK || c->GetData(at[i + 1].Get(), &b, sizeof b, 0) != S_OK) return;
            sum += b - a;
        }
        ms = double(sum) * 1000.0 / double(d.Frequency);
    }
};

// The processor's time in this module, one frame in 16.
struct Spent {
    bool on = false;
    int64_t sum = 0;
    double ms = -1;
};
struct State {
    Spent spent;
    ID3D11Device* owner = nullptr; // identity only
    bool broken = false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> cut, bit, lay, fill;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> over[2], add[2], lay_on, plain, blind; // over, add: the source factor is ONE, or its alpha. lay_on leaves the scene's alpha alone
    ComPtr<ID3D11DepthStencilState> none, set_bit[8], set_depth;
    struct Quiet { ComPtr<ID3D11BlendState> game, silent; };   // the game's blend state, and the same without red, green and blue: the scene's alpha stays the game's
    std::vector<Quiet> quiet;
    // The layer
    UINT w = 0, h = 0, n = 0;
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> colour, stencil, depth[2];
    ComPtr<ID3D11RenderTargetView> rtv[kMost];
    ComPtr<ID3D11DepthStencilView> dsv[kMost];
    ComPtr<ID3D11ShaderResourceView> colour_srv, depth_srv[2], marks_srv[2];
    // This frame
    bool open = false, dirty = false, filled = false, own_depth = false, see_through = false, less = true, handed = false, ordinary = false, broke = false;
    UINT8 carried = 0, ours = 0;                               // stencil bits brought from the game, and marked by the pieces
    UINT taken = 0, followed = 0;
    ComPtr<ID3D11RenderTargetView> scene;                      // the game's own view of its picture
    ComPtr<ID3D11Resource> scene_depth;
    ComPtr<ID3D11BlendState> game_blend;                       // between Before and After
    float factor[4]{};
    UINT mask = 0;
    ComPtr<ID3D11BlendState> asked;                            // see_through is about this one
    ID3D11BlendState* blend = nullptr;                         // what the piece is drawn into the layer with
    neural_alias::LateWatch watch;
    Timer timer;
    // For the log
    ComPtr<ID3D11Query> hidden_query;
    bool hidden_pending = false, hidden_asked = false;
    uint64_t hidden = 0;
    uint64_t depth_writers = 0, depth_again = 0, frames = 0, total_taken = 0, total_followed = 0, cuts = 0, carries = 0, fills = 0, tested = 0, marked = 0, clears = 0, early = 0, lost = 0, failed = 0;
    uint64_t refused[unsigned(LateAnswer::Count)]{};
    uint64_t said_ms = 0;
    const char* why = "not asked for";
} g;
std::atomic<bool> g_on{false}, g_open{false};
std::atomic<uint32_t> g_samples{2};
std::atomic<const char*> g_off{nullptr};
struct Spend {
    LARGE_INTEGER t0{};
    Spend() { if (g.spent.on) QueryPerformanceCounter(&t0); }
    ~Spend()
    {
        if (!t0.QuadPart) return;
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        g.spent.sum += t1.QuadPart - t0.QuadPart;
    }
};

void say(const char* why)
{
    if (std::strcmp(g.why, why) == 0) return;
    g.why = why;
    na::eventlog::Emit("late_overlays_state", "api=dx11 %s%s", *why ? "the pieces stay in the scene: " : "the pieces are laid over DLSS's result", why);
}

// Everything our passes change, put back as it was. The caller holds an OwnWorkScope: nothing here is observed.
struct Targets {
    ID3D11DeviceContext* c;
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ComPtr<ID3D11DepthStencilView> dsv;
    D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT nv = UINT(std::size(vp)), count = 0, slots = 0; // slots: how many UAVs the game has beside its targets, up to the last
    ID3D11UnorderedAccessView* uav[D3D11_1_UAV_SLOT_COUNT]{};
    explicit Targets(ID3D11DeviceContext* context, bool uavs = true) : c(context)
    {
        c->OMGetRenderTargets(UINT(std::size(rtv)), rtv, &dsv);
        for (UINT i = 0; i < std::size(rtv); ++i) if (rtv[i]) count = i + 1;
        if (uavs) { // binding targets alone would take them away
            ComPtr<ID3D11Device> dev;
            c->GetDevice(&dev);
            const UINT most = dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
            c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, most, uav);
            for (UINT i = 0; i < most; ++i) if (uav[i]) slots = i + 1;
        }
        c->RSGetViewports(&nv, vp);
    }
    ~Targets()
    {
        if (slots > count) {
            UINT keep[D3D11_1_UAV_SLOT_COUNT];
            std::fill(std::begin(keep), std::end(keep), ~0u); // hidden counters go on from where they are
            c->OMSetRenderTargetsAndUnorderedAccessViews(count, rtv, dsv.Get(), count, slots - count, uav + count, keep);
        } else c->OMSetRenderTargets(count, rtv, dsv.Get());
        for (auto* v : uav) if (v) v->Release();
        for (auto* v : rtv) if (v) v->Release();
        c->RSSetViewports(nv, vp);
    }
    Targets(const Targets&) = delete;
    Targets& operator=(const Targets&) = delete;
};
struct Programs {
    static constexpr UINT kViews = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11DeviceContext* c;
    ComPtr<ID3D11InputLayout> layout;
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11HullShader> hs; ComPtr<ID3D11DomainShader> ds;
    ID3D11ShaderResourceView* srv[kViews]{}; // all: one that shows the scene is dropped by the runtime when it becomes a target
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend; float factor[4]{}; UINT mask = 0;
    ComPtr<ID3D11DepthStencilState> depth; UINT ref = 0;
    ComPtr<ID3D11Predicate> predicate; BOOL when = FALSE;
    explicit Programs(ID3D11DeviceContext* context) : c(context)
    {
        c->IAGetInputLayout(&layout); c->IAGetPrimitiveTopology(&topology);
        c->VSGetShader(&vs, nullptr, nullptr); c->PSGetShader(&ps, nullptr, nullptr); c->GSGetShader(&gs, nullptr, nullptr);
        c->HSGetShader(&hs, nullptr, nullptr); c->DSGetShader(&ds, nullptr, nullptr);
        c->PSGetShaderResources(0, kViews, srv); c->PSGetConstantBuffers(0, 1, &cb);
        c->RSGetState(&raster); c->OMGetBlendState(&blend, factor, &mask); c->OMGetDepthStencilState(&depth, &ref);
        c->GetPredication(&predicate, &when);
        if (predicate) c->SetPredication(nullptr, FALSE);
    }
    ~Programs()
    {
        c->IASetInputLayout(layout.Get()); c->IASetPrimitiveTopology(topology);
        c->VSSetShader(vs.Get(), nullptr, 0); c->PSSetShader(ps.Get(), nullptr, 0); c->GSSetShader(gs.Get(), nullptr, 0);
        c->HSSetShader(hs.Get(), nullptr, 0); c->DSSetShader(ds.Get(), nullptr, 0);
        c->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        c->RSSetState(raster.Get()); c->OMSetBlendState(blend.Get(), factor, mask); c->OMSetDepthStencilState(depth.Get(), ref);
        if (predicate) c->SetPredication(predicate.Get(), when);
    }
    // After the game's targets are back: a view of a picture that is a target could not be bound.
    void Views()
    {
        c->PSSetShaderResources(0, kViews, srv);
        for (auto*& v : srv) if (v) { v->Release(); v = nullptr; }
    }
    Programs(const Programs&) = delete;
    Programs& operator=(const Programs&) = delete;
};

bool ensure_programs(ID3D11Device* dev)
{
    if (g.owner != dev) { Release(); g.owner = dev; }
    if (g.broken) return false;
    if (g.vs) return true;
    g.broken = true; // until everything below was made
    const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> err;
        return SUCCEEDED(::na::shader_cache::Compile(kSource, sizeof kSource - 1, "late_overlays", nullptr, nullptr, entry, target, 0, 0, &out, &err));
    };
    ComPtr<ID3DBlob> v, a, b, l, z;
    if (!compile("vs", "vs_5_0", v) || !compile("ps_cut", "ps_5_0", a) || !compile("ps_bit", "ps_5_0", b) || !compile("ps_lay", "ps_5_0", l) || !compile("ps_depth", "ps_5_0", z)) return false;
    D3D11_BUFFER_DESC bd{sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    ComPtr<ID3D11VertexShader> vs;
    if (FAILED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, &g.cut)) ||
        FAILED(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g.bit)) ||
        FAILED(dev->CreatePixelShader(l->GetBufferPointer(), l->GetBufferSize(), nullptr, &g.lay)) ||
        FAILED(dev->CreatePixelShader(z->GetBufferPointer(), z->GetBufferSize(), nullptr, &g.fill)) ||
        FAILED(dev->CreateBuffer(&bd, nullptr, &g.constants)) || FAILED(dev->CreateRasterizerState(&rd, &g.raster))) return false;
    const auto blend = [&](bool on, D3D11_BLEND src, UINT8 write, ComPtr<ID3D11BlendState>& out, bool adds = false) {
        D3D11_BLEND_DESC d{};
        auto& t = d.RenderTarget[0];
        t.BlendEnable = on;
        t.SrcBlend = src; t.DestBlend = on ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_ZERO;
        t.SrcBlendAlpha = D3D11_BLEND_ONE; t.DestBlendAlpha = t.DestBlend; // alpha: how much of what is under it is covered
        if (adds) { t.DestBlend = D3D11_BLEND_ONE; t.SrcBlendAlpha = D3D11_BLEND_ZERO; t.DestBlendAlpha = D3D11_BLEND_ONE; } // light: it covers nothing
        t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.RenderTargetWriteMask = write;
        return SUCCEEDED(dev->CreateBlendState(&d, &out));
    };
    if (!blend(true, D3D11_BLEND_ONE, D3D11_COLOR_WRITE_ENABLE_ALL, g.over[0]) || !blend(true, D3D11_BLEND_SRC_ALPHA, D3D11_COLOR_WRITE_ENABLE_ALL, g.over[1]) ||
        !blend(true, D3D11_BLEND_ONE, D3D11_COLOR_WRITE_ENABLE_ALL, g.add[0], true) || !blend(true, D3D11_BLEND_SRC_ALPHA, D3D11_COLOR_WRITE_ENABLE_ALL, g.add[1], true) ||
        !blend(true, D3D11_BLEND_ONE, 7, g.lay_on) || !blend(false, D3D11_BLEND_ONE, D3D11_COLOR_WRITE_ENABLE_ALL, g.plain) || !blend(false, D3D11_BLEND_ONE, 0, g.blind)) return false;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dd.FrontFace = dd.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
    if (FAILED(dev->CreateDepthStencilState(&dd, &g.none))) return false;
    dd.DepthEnable = TRUE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    if (FAILED(dev->CreateDepthStencilState(&dd, &g.set_depth))) return false;
    dd.DepthEnable = FALSE; dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.StencilEnable = TRUE;
    dd.FrontFace.StencilPassOp = dd.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    for (UINT i = 0; i < 8; ++i) {
        dd.StencilReadMask = dd.StencilWriteMask = UINT8(1u << i);
        if (FAILED(dev->CreateDepthStencilState(&dd, &g.set_bit[i]))) return false;
    }
    g.vs = vs;
    g.broken = false;
    return true;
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

void drop_layer()
{
    g.w = g.h = g.n = 0;
    g.colour.Reset(); g.stencil.Reset(); g.colour_srv.Reset();
    for (UINT i = 0; i < kMost; ++i) { g.rtv[i].Reset(); g.dsv[i].Reset(); }
    for (int i = 0; i < 2; ++i) { g.depth[i].Reset(); g.depth_srv[i].Reset(); g.marks_srv[i].Reset(); }
    na::vram::Set("late_overlays", 0, "");
}

bool ensure_layer(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT scene_depth, UINT n)
{
    if (g.colour && g.w == w && g.h == h && g.n == n && g.depth_format == scene_depth) return true;
    DXGI_FORMAT typeless, depth, marks;
    if (!depth_family(scene_depth, typeless, depth, marks)) { say("the scene's depth picture has no readable stencil"); return false; }
    if (na::memory_watch::Tight()) { say("the card's memory is nearly full"); return false; }
    drop_layer();
    D3D11_TEXTURE2D_DESC t{};
    t.Width = w; t.Height = h; t.MipLevels = 1; t.ArraySize = n; t.SampleDesc.Count = 1;
    t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    bool ok = SUCCEEDED(dev->CreateTexture2D(&t, nullptr, &g.colour));
    const DXGI_FORMAT own = typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT_S8X24_UINT; // as fine as the scene's
    t.Format = own; t.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ok = ok && SUCCEEDED(dev->CreateTexture2D(&t, nullptr, &g.stencil));
    t.ArraySize = 1; t.Format = typeless; t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; ok && i < 2; ++i) {
        ok = SUCCEEDED(dev->CreateTexture2D(&t, nullptr, &g.depth[i]));
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; v.Texture2D.MipLevels = 1; v.Format = depth;
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g.depth[i].Get(), &v, &g.depth_srv[i]));
        v.Format = marks;
        ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g.depth[i].Get(), &v, &g.marks_srv[i]));
    }
    for (UINT i = 0; ok && i < n; ++i) {
        D3D11_RENDER_TARGET_VIEW_DESC r{};
        r.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        r.Texture2DArray.FirstArraySlice = i; r.Texture2DArray.ArraySize = 1;
        D3D11_DEPTH_STENCIL_VIEW_DESC s{};
        s.Format = own; s.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
        s.Texture2DArray.FirstArraySlice = i; s.Texture2DArray.ArraySize = 1;
        ok = SUCCEEDED(dev->CreateRenderTargetView(g.colour.Get(), &r, &g.rtv[i])) && SUCCEEDED(dev->CreateDepthStencilView(g.stencil.Get(), &s, &g.dsv[i]));
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    v.Texture2DArray.MipLevels = 1; v.Texture2DArray.ArraySize = n;
    ok = ok && SUCCEEDED(dev->CreateShaderResourceView(g.colour.Get(), &v, &g.colour_srv));
    if (!ok) { drop_layer(); say("its pictures could not be made"); return false; }
    g.w = w; g.h = h; g.n = n; g.depth_format = scene_depth;
    const uint64_t px = uint64_t(w) * h, each = typeless == DXGI_FORMAT_R24G8_TYPELESS ? 4 : 8;
    na::vram::Set("late_overlays", px * (n * (8ull + each) + 2 * each), "pieces the game lays over its scene, drawn after DLSS");
    return true;
}

void full_screen(ID3D11DeviceContext* c, ID3D11PixelShader* ps, UINT bits)
{
    const Constants k{g.n, bits, g.less ? 1u : 0u, 0};
    c->UpdateSubresource(g.constants.Get(), 0, nullptr, &k, 0, 0);
    const D3D11_VIEWPORT vp{0, 0, float(g.w), float(g.h), 0, 1};
    c->IASetInputLayout(nullptr); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g.vs.Get(), nullptr, 0); c->PSSetShader(ps, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0); c->HSSetShader(nullptr, nullptr, 0); c->DSSetShader(nullptr, nullptr, 0);
    c->PSSetConstantBuffers(0, 1, g.constants.GetAddressOf());
    c->RSSetState(g.raster.Get()); c->RSSetViewports(1, &vp);
    c->Draw(3, 0);
}

// What was drawn since the last piece and is nearer hides what the layer holds; from here on depth[0] is what it is now.
void cut(ID3D11DeviceContext* c)
{
    g.dirty = false;
    ++g.cuts;
    c->CopyResource(g.depth[1].Get(), g.scene_depth.Get());
    const float f[4]{};
    ID3D11ShaderResourceView* const none[4]{};
    const bool ask = g.hidden_query && !g.hidden_pending && !g.hidden_asked;
    for (UINT i = 0; i < g.n; ++i) {
        c->OMSetRenderTargets(1, g.rtv[i].GetAddressOf(), nullptr);
        ID3D11ShaderResourceView* const read[4] = {g.depth_srv[0].Get(), g.depth_srv[1].Get()};
        c->PSSetShaderResources(0, 4, read);
        c->OMSetBlendState(g.plain.Get(), f, ~0u); c->OMSetDepthStencilState(g.none.Get(), 0);
        if (ask && !i) c->Begin(g.hidden_query.Get());
        full_screen(c, g.cut.Get(), 0);
        if (ask && !i) { c->End(g.hidden_query.Get()); g.hidden_asked = true; }
        c->PSSetShaderResources(0, 4, none);
    }
    g.filled = false;
    std::swap(g.depth[0], g.depth[1]); std::swap(g.depth_srv[0], g.depth_srv[1]); std::swap(g.marks_srv[0], g.marks_srv[1]);
    g.carried = 0;
}

// The bits of the game's stencil a draw tests, as they stand, into the layer's. The pieces' own marks are the layer's.
void carry(ID3D11DeviceContext* c, UINT8 bits)
{
    const float f[4]{};
    ID3D11ShaderResourceView* const none[4]{};
    g.carried |= bits;
    ++g.carries;
    for (UINT i = 0; i < g.n; ++i) {
        c->OMSetRenderTargets(0, nullptr, g.dsv[i].Get());
        ID3D11ShaderResourceView* const read[4] = {nullptr, nullptr, g.marks_srv[0].Get(), nullptr};
        c->PSSetShaderResources(0, 4, read);
        c->OMSetBlendState(g.blind.Get(), f, ~0u);
        for (UINT b = 0; b < 8; ++b) if (bits >> b & 1) {
            c->OMSetDepthStencilState(g.set_bit[b].Get(), 0xFF);
            full_screen(c, g.bit.Get(), 1u << b);
        }
        c->PSSetShaderResources(0, 4, none);
    }
}

// The scene's depth into the layer's, for draws that test it and lie over the pieces.
void fill(ID3D11DeviceContext* c)
{
    const float f[4]{};
    ID3D11ShaderResourceView* const none[4]{};
    g.filled = true;
    ++g.fills;
    for (UINT i = 0; i < g.n; ++i) {
        c->OMSetRenderTargets(0, nullptr, g.dsv[i].Get());
        c->PSSetShaderResources(0, 1, g.depth_srv[0].GetAddressOf());
        c->OMSetBlendState(g.blind.Get(), f, ~0u); c->OMSetDepthStencilState(g.set_depth.Get(), 0);
        full_screen(c, g.fill.Get(), 0);
        c->PSSetShaderResources(0, 4, none);
    }
}

ID3D11BlendState* quiet_of(ID3D11Device* dev, ID3D11BlendState* game)
{
    for (auto& q : g.quiet) if (q.game.Get() == game) return q.silent.Get();
    D3D11_BLEND_DESC d{};
    game->GetDesc(&d);
    for (auto& t : d.RenderTarget) t.RenderTargetWriteMask &= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    State::Quiet q;
    q.game = game;
    if (FAILED(dev->CreateBlendState(&d, &q.silent))) return nullptr;
    if (g.quiet.size() >= 32) g.quiet.erase(g.quiet.begin());
    g.quiet.push_back(q);
    return q.silent.Get();
}

void close()
{
    g.open = g.own_depth = false;
    g.asked.Reset();
    g_open.store(false, std::memory_order_relaxed);
    g.scene.Reset();
    g.scene_depth.Reset();
}
} // namespace

void Configure(bool on, const char* off, uint32_t samples)
{
    g_samples.store(samples >= 4 ? 4 : samples >= 2 ? 2 : 1, std::memory_order_relaxed);
    g_off.store(off, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_relaxed);
}
bool Open() { return g_open.load(std::memory_order_relaxed); }
bool Watching() { return g_on.load(std::memory_order_relaxed) && !g_off.load(std::memory_order_relaxed) && g.watch.Open() && !g.broke; }
uint32_t Taken() { return g.taken + g.followed; }

bool ReadStates(ID3D11DeviceContext* c, neural_alias::LateFacts& f)
{
    const Spend spend;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> depth;
    float factor[4];
    UINT mask = 0, ref = 0;
    c->OMGetDepthStencilState(&depth, &ref);
    if (depth) {
        D3D11_DEPTH_STENCIL_DESC d{};
        depth->GetDesc(&d);
        f.depth_func = uint8_t(d.DepthFunc);
        f.stencil_test = d.StencilEnable != FALSE;
        f.stencil_func = uint8_t(d.FrontFace.StencilFunc);
        f.stencil_marks = d.StencilEnable && d.StencilWriteMask && d.FrontFace.StencilPassOp != D3D11_STENCIL_OP_KEEP;
    }
    c->OMGetBlendState(&blend, factor, &mask);
    if (!blend) return true;
    D3D11_BLEND_DESC d{};
    blend->GetDesc(&d);
    const auto& t = d.RenderTarget[0];
    f.blended = t.BlendEnable != FALSE;
    f.colours = t.RenderTargetWriteMask & 7;
    f.src = uint8_t(t.SrcBlend); f.dst = uint8_t(t.DestBlend); f.op = uint8_t(t.BlendOp);
    return true;
}

bool Before(ID3D11DeviceContext* c, const Draw& d)
{
    const Spend spend;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (!ensure_programs(dev.Get())) { say("its programs could not be made"); return false; }
    c->OMGetBlendState(&g.game_blend, g.factor, &g.mask);
    if (!g.game_blend) return false;
    ID3D11BlendState* silent = quiet_of(dev.Get(), g.game_blend.Get());
    if (!silent) return false;
    D3D11_BLEND_DESC bd{};
    g.game_blend->GetDesc(&bd);
    const auto& t0 = bd.RenderTarget[0];
    g.blend = d.mark ? g.blind.Get() : (t0.DestBlend == D3D11_BLEND_ONE ? g.add : g.over)[t0.SrcBlend == D3D11_BLEND_SRC_ALPHA ? 1 : 0].Get();
    ComPtr<ID3D11DepthStencilState> state;
    UINT ref = 0;
    c->OMGetDepthStencilState(&state, &ref);
    D3D11_DEPTH_STENCIL_DESC sd{};
    if (state) state->GetDesc(&sd);
    const auto changes = [](const D3D11_DEPTH_STENCILOP_DESC& s) { return s.StencilPassOp != D3D11_STENCIL_OP_KEEP || s.StencilFailOp != D3D11_STENCIL_OP_KEEP || s.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP; };
    const UINT8 writes = sd.StencilEnable && (changes(sd.FrontFace) || changes(sd.BackFace)) ? sd.StencilWriteMask : UINT8(0);
    const UINT8 tests = sd.StencilEnable ? UINT8(sd.StencilReadMask | writes) : UINT8(0); // what it changes it must find, too: from then on these bits are the layer's
    const bool depth = !state || sd.DepthEnable;
    if (!g.open) {
        ComPtr<ID3D11RenderTargetView> scene;
        ComPtr<ID3D11DepthStencilView> view;
        c->OMGetRenderTargets(1, &scene, &view);
        if (!scene || !view) return false;
        ComPtr<ID3D11Resource> colour, bound;
        ComPtr<ID3D11Texture2D> ct, dt;
        scene->GetResource(&colour); view->GetResource(&bound);
        if (FAILED(colour.As(&ct)) || FAILED(bound.As(&dt))) return false;
        D3D11_TEXTURE2D_DESC cd{}, dd{};
        ct->GetDesc(&cd); dt->GetDesc(&dd);
        if (cd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1) { say("the scene has several samples in a pixel"); return false; }
        if (cd.MipLevels != 1 || cd.ArraySize != 1 || dd.MipLevels != 1 || dd.ArraySize != 1 || cd.Width != dd.Width || cd.Height != dd.Height) {
            say("the scene is one part of a larger picture");
            return false;
        }
        if (!ensure_layer(dev.Get(), cd.Width, cd.Height, dd.Format, g_samples.load(std::memory_order_relaxed))) return false;
        say("");
        if (!g.hidden_query) {
            const D3D11_QUERY_DESC q{D3D11_QUERY_OCCLUSION, 0};
            dev->CreateQuery(&q, &g.hidden_query);
        }
        g.timer.Begin(c, dev.Get());
        g.timer.Mark(c);
        const float zero[4]{};
        for (UINT i = 0; i < g.n; ++i) {
            c->ClearRenderTargetView(g.rtv[i].Get(), zero);
            c->ClearDepthStencilView(g.dsv[i].Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0);
        }
        g.scene = scene; g.scene_depth = bound;
        c->CopyResource(g.depth[0].Get(), bound.Get());
        g.timer.Mark(c);
        g.carried = g.ours = 0;
        g.dirty = g.filled = g.own_depth = false;
        g.open = true;
        g_open.store(true, std::memory_order_relaxed);
        ++g.frames;
    }
    if (const UINT8 want = UINT8(tests & ~g.ours); g.dirty || (depth && !g.filled) || UINT8(want & ~g.carried)) {
        g.timer.Mark(c);
        {
            Programs programs(c);
            { const Targets targets(c); if (g.dirty) cut(c); if (const UINT8 bits = UINT8(want & ~g.carried)) carry(c, bits); if (depth && !g.filled) fill(c); }
            programs.Views();
        }
        g.timer.Mark(c);
    }
    g.ours |= writes;
    if (d.writes_depth) { g.own_depth = true; ++g.depth_writers; } // the layer holds it: it must not hide the layer
    g.tested += depth; g.marked += d.mark;
    if (!d.mark) c->OMSetBlendState(silent, g.factor, g.mask);
    return true;
}

void After(ID3D11DeviceContext* c, const Draw& d, bool follower, Issue issue, void* user)
{
    const Spend spend;
    g.timer.Mark(c);
    {
        const Targets targets(c, false); // a draw with UAVs is never taken
        c->OMSetBlendState(g.blend, g.factor, g.mask);
        for (UINT i = 0; i < g.n; ++i) {
            float x, y;
            neural_alias::LateOffset(g.n, i, x, y);
            D3D11_VIEWPORT v = d.viewport;
            v.TopLeftX += x; v.TopLeftY += y;
            c->OMSetRenderTargets(1, g.rtv[i].GetAddressOf(), g.dsv[i].Get());
            c->RSSetViewports(1, &v);
            issue(user);
        }
    }
    c->OMSetBlendState(g.game_blend.Get(), g.factor, g.mask);
    g.game_blend.Reset();
    g.timer.Mark(c);
    ++(follower ? g.followed : g.taken);
}

void Refused(ID3D11DeviceContext* c, LateAnswer why)
{
    ++g.refused[unsigned(why)];
    g.broke = true; // from here on this frame's pieces go the ordinary way, and so do the next frames'
    g.watch.Broken();
    say(neural_alias::LateAnswerName(why));
    if (g.open) Compose(c, true);
}

void Failed(ID3D11DeviceContext* c)
{
    ++g.failed;
    g.broke = true;
    g.watch.Broken();
    g.game_blend.Reset();
    if (g.open) Compose(c, true);
}

bool Handed() { return g.handed; }

void Clearing(ID3D11DeviceContext* c, ID3D11DepthStencilView* view, uint32_t flags, bool before)
{
    if (!g.open) return;
    ComPtr<ID3D11Resource> r;
    view->GetResource(&r);
    if (r.Get() != g.scene_depth.Get()) return;
    const Spend spend;
    if (before) { // what was drawn until now is compared with what is there now
        if (!g.dirty) return;
        Programs programs(c);
        { const Targets targets(c); cut(c); }
        programs.Views();
        return;
    }
    ++g.clears;
    c->CopyResource(g.depth[0].Get(), g.scene_depth.Get());
    if (flags & D3D11_CLEAR_STENCIL) {
        for (UINT i = 0; i < g.n; ++i) c->ClearDepthStencilView(g.dsv[i].Get(), D3D11_CLEAR_STENCIL, 1.f, 0);
        g.ours = 0;
    }
    g.carried = 0;
    g.filled = g.own_depth = false;
}

bool SeeThrough(ID3D11DeviceContext* c)
{
    ComPtr<ID3D11BlendState> s;
    float factor[4];
    UINT mask = 0;
    c->OMGetBlendState(&s, factor, &mask);
    if (!s) return false;
    if (s != g.asked) {
        D3D11_BLEND_DESC d{};
        s->GetDesc(&d);
        const auto& t = d.RenderTarget[0];
        g.see_through = (t.RenderTargetWriteMask & 7) && neural_alias::LateSeeThrough(t.BlendEnable != FALSE, uint8_t(t.SrcBlend), uint8_t(t.DestBlend), uint8_t(t.BlendOp));
        g.asked = s;
    }
    return g.see_through;
}

void DepthDrawn(ID3D11DeviceContext* c, uint32_t func)
{
    if (!func) return; // it writes no depth
    if (g.own_depth) { // what see-through draws of the layer wrote is no reason to hide it: from here on that is what was there
        const Spend spend;
        g.own_depth = false;
        ++g.depth_again;
        c->CopyResource(g.depth[0].Get(), g.scene_depth.Get());
    }
    g.dirty = true;
    if (func == D3D11_COMPARISON_LESS || func == D3D11_COMPARISON_LESS_EQUAL) g.less = true;
    else if (func == D3D11_COMPARISON_GREATER || func == D3D11_COMPARISON_GREATER_EQUAL) g.less = false;
}

void Compose(ID3D11DeviceContext* c, bool early)
{
    if (!g.open) return;
    const Spend spend;
    g.early += early;
    g.timer.Mark(c);
    {
        Programs programs(c);
        {
            const Targets targets(c);
            if (g.dirty) cut(c);
            const float f[4]{};
            c->OMSetRenderTargets(1, g.scene.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* const read[4] = {nullptr, nullptr, nullptr, g.colour_srv.Get()};
            c->PSSetShaderResources(0, 4, read);
            c->OMSetBlendState(g.lay_on.Get(), f, ~0u); c->OMSetDepthStencilState(g.none.Get(), 0);
            full_screen(c, g.lay.Get(), 0);
            ID3D11ShaderResourceView* const none[4]{};
            c->PSSetShaderResources(0, 4, none);
        }
        programs.Views();
    }
    g.timer.Mark(c);
    g.timer.End(c);
    close();
}

void HandedOver(bool ordinary) { g.handed = true; g.ordinary = ordinary; }

void EndFrame(ID3D11DeviceContext* c)
{
    if (g.open) { // the scene never reached the hand-over: the pieces are missing from this one picture
        ++g.lost;
        g.watch.Broken();
        g.timer.End(c);
        close();
    }
    if (c && g.owner) {
        g.timer.Read(c);
        if (g.hidden_asked) { g.hidden_asked = false; g.hidden_pending = true; }
        if (g.hidden_pending) {
            UINT64 px = 0;
            if (c->GetData(g.hidden_query.Get(), &px, sizeof px, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) { g.hidden = px; g.hidden_pending = false; }
        }
    }
    const char* off = g_on.load(std::memory_order_relaxed) ? g_off.load(std::memory_order_relaxed) : "switched off";
    if (off) { say(off); if (g.colour) drop_layer(); }
    g.watch.Frame(g.handed && g.ordinary && !off);
    g.total_taken += g.taken; g.total_followed += g.followed;
    const uint64_t now = GetTickCount64();
    if (g.frames && now - g.said_ms >= 10000) {
        g.said_ms = now;
        const auto n = [](LateAnswer a) { return (unsigned long long)g.refused[unsigned(a)]; };
        na::eventlog::Emit("late_overlays", "api=dx11 frames=%llu last_frame{taken=%u followed=%u} taken=%llu followed=%llu layer=%ux%u pictures=%u cuts=%llu "
            "depth_nearer_px=%llu carried=%llu depth_tested=%llu depth_filled=%llu marks=%llu clears=%llu depth_writers=%llu depth_again=%llu gpu_ms=%.3f cpu_ms=%.3f early=%llu lost=%llu failed=%llu rest=%u refused{several_targets=%llu other_viewport=%llu writes_elsewhere=%llu "
            "not_blended=%llu other_blend=%llu reads_scene=%llu too_many=%llu indirect=%llu depth_tested=%llu} state=\"%s\"",
            (unsigned long long)g.frames, g.taken, g.followed, (unsigned long long)g.total_taken, (unsigned long long)g.total_followed, g.w, g.h, g.n,
            (unsigned long long)g.cuts, (unsigned long long)g.hidden, (unsigned long long)g.carries, (unsigned long long)g.tested, (unsigned long long)g.fills, (unsigned long long)g.marked, (unsigned long long)g.clears, (unsigned long long)g.depth_writers, (unsigned long long)g.depth_again, g.timer.ms, g.spent.ms, (unsigned long long)g.early,
            (unsigned long long)g.lost, (unsigned long long)g.failed, g.watch.Rest(), n(LateAnswer::SeveralTargets), n(LateAnswer::OtherViewport), n(LateAnswer::WritesElsewhere),
            n(LateAnswer::NotBlended), n(LateAnswer::OtherBlend), n(LateAnswer::ReadsScene), n(LateAnswer::TooMany), n(LateAnswer::Indirect), n(LateAnswer::DepthTested), g.why);
    }
    if (g.spent.on && g.taken) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double ms = double(g.spent.sum) * 1000.0 / double(f.QuadPart);
        g.spent.ms = g.spent.ms < 0 ? ms : g.spent.ms + (ms - g.spent.ms) / 8;
    }
    static uint32_t frame = 0;
    g.spent.on = (++frame & 15) == 0;
    g.spent.sum = 0;
    g.taken = g.followed = 0;
    g.handed = g.ordinary = g.broke = false;
}

void Release()
{
    drop_layer();
    const auto watch = g.watch;
    g = State{};
    g.watch = watch;
    g_open.store(false, std::memory_order_relaxed);
}

} // namespace na::native11::late_overlays
