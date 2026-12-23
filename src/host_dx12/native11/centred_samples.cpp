#include "host_dx12/native11/centred_samples.hpp"

#include "core/shader_cache.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/native11/coarse11.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/settings.hpp"

#include <d3d11_1.h>
#include <nvapi.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::native11::centred {
namespace {

using QueryFn = void*(__cdecl*)(unsigned int);
using InitFn = NvAPI_Status(__cdecl*)();
using CreateStateFn = NvAPI_Status(__cdecl*)(ID3D11Device*, const NvAPI_D3D11_RASTERIZER_DESC_EX*, ID3D11RasterizerState**);
using UnpackFn = NvAPI_Status(__cdecl*)(ID3D11Device*, ID3D11DeviceContext*, ID3D11View*);

struct Driver {
    CreateStateFn create = nullptr;
    UnpackFn unpack = nullptr;
    Driver()
    {
        HMODULE nv = NA_LOADED(LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        const auto query = nv ? reinterpret_cast<QueryFn>(GetProcAddress(nv, "nvapi_QueryInterface")) : nullptr;
        const auto init = query ? reinterpret_cast<InitFn>(query(0x0150e828)) : nullptr;
        if (init && NA_CALL_OK("nvapi", init())) {
            create = reinterpret_cast<CreateStateFn>(query(0xdb8d28af));
            unpack = reinterpret_cast<UnpackFn>(query(0x3a94e822));
        }
        ok = create && unpack && settings::Get().game_msaa_one_sample.load(std::memory_order_relaxed) == 0;
        eventlog::Emit("game_msaa", "api=dx11 the game's MSAA can be turned off: %s",
                       ok ? "this driver can place samples, every sample is drawn at the pixel centre"
                          : "one sample is drawn and copied into the others");
    }
    // The driver refused: from here on one sample is drawn.
    void Refused() { if (ok.exchange(false)) eventlog::Emit("game_msaa", "api=dx11 from here on one sample is drawn and copied into the others"); }
    bool Ok() const { return ok.load(std::memory_order_relaxed); }
    std::atomic<bool> ok{false};
};
Driver& Nv() { static Driver d; return d; }

struct Twin {
    ComPtr<ID3D11RasterizerState> game;  // held, so its address cannot come to mean another state
    ComPtr<ID3D11RasterizerState> state; // null: refused, the game's own is used
};
std::mutex g_m;
ID3D11Device* g_device = nullptr; // identity only
std::map<std::pair<ID3D11RasterizerState*, uint32_t>, Twin> g_twins;
constexpr size_t kMaxTwins = 1024; // Direct3D 11 itself allows 4096 different states

ComPtr<ID3D11RasterizerState> Make(ID3D11Device* device, ID3D11RasterizerState* game, uint32_t samples)
{
    NvAPI_D3D11_RASTERIZER_DESC_EX d{};
    d.FillMode = D3D11_FILL_SOLID;
    d.CullMode = D3D11_CULL_BACK;
    d.DepthClipEnable = TRUE;
    if (game) {
        ComPtr<ID3D11RasterizerState1> v1;
        if (SUCCEEDED(game->QueryInterface(IID_PPV_ARGS(&v1)))) {
            D3D11_RASTERIZER_DESC1 own{};
            v1->GetDesc1(&own);
            if (own.ForcedSampleCount) return nullptr;
        }
        D3D11_RASTERIZER_DESC own{};
        game->GetDesc(&own);
        d.FillMode = own.FillMode;
        d.CullMode = own.CullMode;
        d.FrontCounterClockwise = own.FrontCounterClockwise;
        d.DepthBias = own.DepthBias;
        d.DepthBiasClamp = own.DepthBiasClamp;
        d.SlopeScaledDepthBias = own.SlopeScaledDepthBias;
        d.DepthClipEnable = own.DepthClipEnable;
        d.ScissorEnable = own.ScissorEnable;
    }
    d.MultisampleEnable = TRUE;
    d.ProgrammableSamplePositionsEnable = true;
    d.SampleCount = static_cast<NvU8>(samples);
    std::memset(d.SamplePositionsX, 8, sizeof d.SamplePositionsX); // sixteenths of a pixel: 8 is the centre
    std::memset(d.SamplePositionsY, 8, sizeof d.SamplePositionsY);
    ComPtr<ID3D11RasterizerState> made;
    const NvAPI_Status s = Nv().create(device, &d, &made);
    if (s != NVAPI_OK || !made) {
        eventlog::Emit("game_msaa", "api=dx11 the driver refused centred samples: samples=%u status=%d", samples, static_cast<int>(s));
        Nv().Refused();
        return nullptr;
    }
    return made;
}

DXGI_FORMAT AsStored(DXGI_FORMAT f) // view the bytes as they are, with no sRGB conversion
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: return f;
    }
}
struct DepthFormats { DXGI_FORMAT texture, target, view; };
DepthFormats FormatsOf(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
        return {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT};
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS};
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS};
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM:
        return {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM};
    default: return {};
    }
}
bool Same(const D3D11_TEXTURE2D_DESC& a, const D3D11_TEXTURE2D_DESC& b)
{
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality && a.ArraySize == b.ArraySize;
}
DXGI_FORMAT StencilView(DXGI_FORMAT typeless) // the stencil of a depth texture as a shader reads it; UNKNOWN: it has none
{
    return typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_X24_TYPELESS_G8_UINT :
           typeless == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_UNKNOWN;
}

constexpr char kShaders[] = R"(
float4 vs(uint id : SV_VertexID) : SV_Position
{
    const float2 at = float2((id << 1) & 2, id & 2);
    return float4(at * float2(2, -2) + float2(-1, 1), 0, 1);
}
Texture2D<float4> color : register(t0);
float4 color_ps(float4 at : SV_Position) : SV_Target { return color.Load(int3(int2(at.xy), 0)); }
Texture2DMS<float> several : register(t0);
float depth_ps(float4 at : SV_Position) : SV_Depth { return several.Load(int2(at.xy), 0); }
Texture2DMS<float4> several_color : register(t0);
float4 first_ps(float4 at : SV_Position) : SV_Target { return several_color.Load(int2(at.xy), 0); }
Texture2DMS<uint4> several_uint : register(t0);
uint4 first_uint_ps(float4 at : SV_Position) : SV_Target { return several_uint.Load(int2(at.xy), 0); }
Texture2DMS<int4> several_int : register(t0);
int4 first_int_ps(float4 at : SV_Position) : SV_Target { return several_int.Load(int2(at.xy), 0); }
float first_depth_ps(float4 at : SV_Position) : SV_Target { return several.Load(int2(at.xy), 0); }
Texture2D<uint4> plain_uint : register(t0);
uint4 plain_uint_ps(float4 at : SV_Position) : SV_Target { return plain_uint.Load(int3(int2(at.xy), 0)); }
Texture2D<int4> plain_int : register(t0);
int4 plain_int_ps(float4 at : SV_Position) : SV_Target { return plain_int.Load(int3(int2(at.xy), 0)); }
Texture2D<float> plain_depth : register(t0);
float plain_depth_ps(float4 at : SV_Position) : SV_Depth { return plain_depth.Load(int3(int2(at.xy), 0)); }
// Stencil cannot be written by a shader: the first sample's goes into a plain picture, and one pass for each of its
// eight bits writes that bit where it is set (OneSample::Spread).
Texture2DMS<uint2> several_stencil : register(t0);
uint stencil_out_ps(float4 at : SV_Position) : SV_Target { return several_stencil.Load(int2(at.xy), 0).g; }
Texture2D<uint> plain_stencil : register(t0);
void Bit(float4 at, uint bit) { if (!(plain_stencil.Load(int3(int2(at.xy), 0)) & bit)) discard; }
void stencil_bit0_ps(float4 at : SV_Position) { Bit(at, 1); }
void stencil_bit1_ps(float4 at : SV_Position) { Bit(at, 2); }
void stencil_bit2_ps(float4 at : SV_Position) { Bit(at, 4); }
void stencil_bit3_ps(float4 at : SV_Position) { Bit(at, 8); }
void stencil_bit4_ps(float4 at : SV_Position) { Bit(at, 16); }
void stencil_bit5_ps(float4 at : SV_Position) { Bit(at, 32); }
void stencil_bit6_ps(float4 at : SV_Position) { Bit(at, 64); }
void stencil_bit7_ps(float4 at : SV_Position) { Bit(at, 128); }
)";
// The samples our own passes passed on this thread since they were last asked for: a count of visible samples that the
// game has open counts them too (the provider takes them off its answer).
thread_local uint64_t t_counted = 0;
bool Compile(const char* entry, const char* target, ComPtr<ID3DBlob>& code)
{
    return SUCCEEDED(::na::shader_cache::Compile(kShaders, sizeof kShaders - 1, "Centred samples", nullptr, nullptr, entry, target,
                                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr));
}

// What OneSample needs on one device. The big textures are shared by all contexts: their lists run one after the
// other, and each fills the texture right before it reads it.
enum Kind : size_t { kFloat, kUint, kInt, kKinds };
Kind KindOf(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT: return kUint;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT: return kInt;
    default: return kFloat;
    }
}
// The game's own multisampled texture (one slice), to read its first sample where it lies: copying all samples of a
// picture first costs an integrated graphics chip milliseconds. Null: the game did not make it readable.
ComPtr<ID3D11ShaderResourceView> ReadableAsIs(ID3D11Device* device, ID3D11Resource* r, const D3D11_TEXTURE2D_DESC& desc, DXGI_FORMAT view)
{
    ComPtr<ID3D11ShaderResourceView> from;
    if (desc.ArraySize != 1 || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return from;
    const CD3D11_SHADER_RESOURCE_VIEW_DESC read(D3D11_SRV_DIMENSION_TEXTURE2DMS, view);
    if (FAILED(device->CreateShaderResourceView(r, &read, &from))) from.Reset();
    return from;
}
struct Shared {
    ID3D11Device* device = nullptr; // identity only
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> color[kKinds], depth;             // from the first sample of a multisampled texture
    ComPtr<ID3D11PixelShader> plain_color[kKinds], plain_depth; // from a plain one
    ComPtr<ID3D11PixelShader> depth_out;                        // the first sample of a depth, as a colour
    ComPtr<ID3D11PixelShader> stencil_out, stencil_bit[8];      // the first sample's stencil as a colour; one of its bits
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11DepthStencilState> depth_on, depth_off;
    // Stencil written by a test that never passes (so a count of visible samples does not count it): all bits to 0,
    // then one bit to 1.
    ComPtr<ID3D11DepthStencilState> stencil_zero, stencil_one[8];
    struct Copy { D3D11_TEXTURE2D_DESC of{}; ComPtr<ID3D11Texture2D> texture; uint64_t used = 0; };
    std::vector<Copy> copies;
    uint64_t uses = 0;

    bool Make(ID3D11Device* d)
    {
        if (device == d) return true;
        *this = {};
        ComPtr<ID3DBlob> v, c[kKinds], z, p[kKinds], pz, zo;
        if (!Compile("vs", "vs_5_0", v) || !Compile("first_ps", "ps_5_0", c[kFloat]) || !Compile("first_uint_ps", "ps_5_0", c[kUint]) ||
            !Compile("first_int_ps", "ps_5_0", c[kInt]) || !Compile("depth_ps", "ps_5_0", z) ||
            !Compile("color_ps", "ps_5_0", p[kFloat]) || !Compile("plain_uint_ps", "ps_5_0", p[kUint]) || !Compile("plain_int_ps", "ps_5_0", p[kInt]) ||
            !Compile("plain_depth_ps", "ps_5_0", pz) || !Compile("first_depth_ps", "ps_5_0", zo)) return false;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = rd.MultisampleEnable = TRUE;
        D3D11_DEPTH_STENCIL_DESC on{}, off{};
        on.DepthEnable = TRUE;
        on.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        on.DepthFunc = off.DepthFunc = D3D11_COMPARISON_ALWAYS;
        for (size_t k = 0; k < kKinds; ++k)
            if (FAILED(d->CreatePixelShader(c[k]->GetBufferPointer(), c[k]->GetBufferSize(), nullptr, &color[k])) ||
                FAILED(d->CreatePixelShader(p[k]->GetBufferPointer(), p[k]->GetBufferSize(), nullptr, &plain_color[k]))) return false;
        if (FAILED(d->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) ||
            FAILED(d->CreatePixelShader(z->GetBufferPointer(), z->GetBufferSize(), nullptr, &depth)) ||
            FAILED(d->CreatePixelShader(pz->GetBufferPointer(), pz->GetBufferSize(), nullptr, &plain_depth)) ||
            FAILED(d->CreatePixelShader(zo->GetBufferPointer(), zo->GetBufferSize(), nullptr, &depth_out)) ||
            FAILED(d->CreateRasterizerState(&rd, &raster)) || FAILED(d->CreateDepthStencilState(&on, &depth_on)) ||
            FAILED(d->CreateDepthStencilState(&off, &depth_off))) return false;
        ComPtr<ID3DBlob> so;
        if (!Compile("stencil_out_ps", "ps_5_0", so) ||
            FAILED(d->CreatePixelShader(so->GetBufferPointer(), so->GetBufferSize(), nullptr, &stencil_out))) return false;
        D3D11_DEPTH_STENCIL_DESC st{};
        st.DepthFunc = D3D11_COMPARISON_ALWAYS;
        st.StencilEnable = TRUE;
        st.StencilReadMask = st.StencilWriteMask = 0xff;
        st.FrontFace = {D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_NEVER};
        st.BackFace = st.FrontFace;
        if (FAILED(d->CreateDepthStencilState(&st, &stencil_zero))) return false;
        for (int bit = 0; bit < 8; ++bit) {
            const char name[] = {'s','t','e','n','c','i','l','_','b','i','t', char('0' + bit), '_','p','s', 0};
            ComPtr<ID3DBlob> code;
            st.StencilWriteMask = UINT8(1u << bit);
            if (!Compile(name, "ps_5_0", code) ||
                FAILED(d->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &stencil_bit[bit])) ||
                FAILED(d->CreateDepthStencilState(&st, &stencil_one[bit]))) return false;
        }
        device = d;
        return true;
    }
    // A texture like `like` (one slice of it) for its samples to be read from. A recorded list keeps the one it uses.
    ID3D11Texture2D* CopyFor(const D3D11_TEXTURE2D_DESC& like)
    {
        ++uses;
        for (auto& c : copies)
            if (Same(c.of, like) && c.of.BindFlags == like.BindFlags) { c.used = uses; return c.texture.Get(); }
        constexpr size_t kMost = 8;
        if (copies.size() >= kMost)
            copies.erase(std::min_element(copies.begin(), copies.end(), [](const Copy& a, const Copy& b) { return a.used < b.used; }));
        Copy made;
        made.of = like;
        made.used = uses;
        if (FAILED(device->CreateTexture2D(&like, nullptr, &made.texture))) return nullptr;
        copies.push_back(std::move(made));
        return copies.back().texture.Get();
    }
};
std::mutex g_shared_m;
Shared& Common() { static auto* s = new Shared(); return *s; }

} // namespace

bool CanPlace() { return Nv().Ok(); }
static std::atomic<bool> g_placing{false};
void Placing(bool now) { g_placing.store(now, std::memory_order_relaxed); }

UINT OneSample::Mask(UINT game, UINT samples)
{
    const UINT all = samples >= 32 ? ~0u : (1u << samples) - 1u;
    // A game that fades by leaving samples out keeps what most of its samples say.
    UINT kept = 0;
    for (UINT left = game & all; left; left &= left - 1) ++kept;
    return kept * 2 >= samples ? 1u : 0u;
}

uint64_t TakeCounted() { return std::exchange(t_counted, uint64_t{0}); }

bool OneSample::Spread(ID3D11DeviceContext* c, ID3D11Resource* r, DXGI_FORMAT view, bool depth, bool stencil)
{
    ComPtr<ID3D11Device> device;
    c->GetDevice(&device);
    ComPtr<ID3D11Texture2D> texture;
    if (!r || FAILED(r->QueryInterface(IID_PPV_ARGS(&texture)))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count < 2) return true;
    if (device_.Get() != device.Get()) {
        record_.Reset();
        device_ = device;
        if (FAILED(device->CreateDeferredContext(0, &record_))) { device_.Reset(); return false; }
    }
    const auto f = depth ? FormatsOf(desc.Format) : DepthFormats{};
    if (depth && !f.texture) return false;
    const DXGI_FORMAT stencil_view = depth && stencil ? StencilView(f.texture) : DXGI_FORMAT_UNKNOWN;
    const uint64_t pixels = uint64_t(desc.Width) * desc.Height;

    std::lock_guard<std::mutex> lock(g_shared_m);
    auto& s = Common();
    if (!s.Make(device.Get())) return false;
    auto like = desc;
    like.MipLevels = like.ArraySize = 1;
    like.Usage = D3D11_USAGE_DEFAULT;
    like.CPUAccessFlags = like.MiscFlags = 0;
    if (depth) view = f.view;
    // The first sample alone goes into a plain picture, where the game's texture can be read; else all samples are copied.
    ComPtr<ID3D11ShaderResourceView> first = ReadableAsIs(device.Get(), r, desc, view), from;
    ComPtr<ID3D11RenderTargetView> plain_target;
    ID3D11Texture2D* copy = nullptr;
    if (first) {
        auto plain = like;
        plain.SampleDesc = {1, 0};
        plain.Format = depth ? DXGI_FORMAT_R32_FLOAT : view;
        plain.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D* const to = s.CopyFor(plain);
        if (!to || FAILED(device->CreateShaderResourceView(to, nullptr, &from)) ||
            FAILED(device->CreateRenderTargetView(to, nullptr, &plain_target))) { first.Reset(); from.Reset(); }
    }
    if (!first) {
        like.BindFlags = D3D11_BIND_SHADER_RESOURCE | (depth ? D3D11_BIND_DEPTH_STENCIL : 0);
        if (depth) like.Format = f.texture;
        copy = s.CopyFor(like);
        if (!copy) return false;
        CD3D11_SHADER_RESOURCE_VIEW_DESC read(D3D11_SRV_DIMENSION_TEXTURE2DMS, view);
        if (FAILED(device->CreateShaderResourceView(copy, &read, &from))) {
            // A window's own picture may be drawn as sRGB though its format is not: read and write it as stored.
            read.Format = view = AsStored(view);
            if (depth || FAILED(device->CreateShaderResourceView(copy, &read, &from))) return false;
        }
    }
    const D3D11_VIEWPORT whole{0, 0, float(desc.Width), float(desc.Height), 0, 1};
    record_->RSSetViewports(1, &whole);
    record_->RSSetState(s.raster.Get());
    record_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    record_->VSSetShader(s.vs.Get(), nullptr, 0);
    if (first) {
        record_->OMSetDepthStencilState(s.depth_off.Get(), 0);
        record_->OMSetRenderTargets(1, plain_target.GetAddressOf(), nullptr);
        record_->PSSetShader(depth ? s.depth_out.Get() : s.color[KindOf(view)].Get(), nullptr, 0);
        record_->PSSetShaderResources(0, 1, first.GetAddressOf());
        record_->Draw(3, 0);
        t_counted += pixels;
    }
    // The stencil of the first sample, as a plain picture of numbers (filled for each slice below).
    ComPtr<ID3D11ShaderResourceView> stencil_from, stencil_plain;
    ComPtr<ID3D11RenderTargetView> stencil_target;
    if (stencil_view != DXGI_FORMAT_UNKNOWN) {
        const CD3D11_SHADER_RESOURCE_VIEW_DESC read(D3D11_SRV_DIMENSION_TEXTURE2DMS, stencil_view);
        auto numbers = like;
        numbers.SampleDesc = {1, 0};
        numbers.Format = DXGI_FORMAT_R8_UINT;
        numbers.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D* const to = s.CopyFor(numbers);
        if (!to || FAILED(device->CreateShaderResourceView(first ? static_cast<ID3D11Resource*>(r) : copy, &read, &stencil_from)) ||
            FAILED(device->CreateShaderResourceView(to, nullptr, &stencil_plain)) ||
            FAILED(device->CreateRenderTargetView(to, nullptr, &stencil_target))) return false;
    }
    auto& several = depth ? s.depth : s.color[KindOf(view)];
    auto& plain = depth ? s.plain_depth : s.plain_color[KindOf(view)];
    bool ok = true;
    for (UINT slice = 0; slice < desc.ArraySize && ok; ++slice) {
        ComPtr<ID3D11RenderTargetView> target;
        ComPtr<ID3D11DepthStencilView> depth_target;
        if (depth) {
            const CD3D11_DEPTH_STENCIL_VIEW_DESC to(desc.ArraySize > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS,
                                                    f.target, 0, slice, 1);
            ok = SUCCEEDED(device->CreateDepthStencilView(r, &to, &depth_target));
        } else {
            const CD3D11_RENDER_TARGET_VIEW_DESC to(desc.ArraySize > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DMS,
                                                    view, 0, slice, 1);
            ok = SUCCEEDED(device->CreateRenderTargetView(r, &to, &target));
        }
        if (!ok) break;
        ID3D11ShaderResourceView* none = nullptr;
        record_->PSSetShaderResources(0, 1, &none);
        record_->OMSetRenderTargets(0, nullptr, nullptr);
        if (copy) record_->CopySubresourceRegion(copy, 0, 0, 0, 0, r, D3D11CalcSubresource(0, slice, 1), nullptr);
        if (stencil_target) {
            record_->OMSetDepthStencilState(s.depth_off.Get(), 0);
            record_->OMSetBlendState(nullptr, nullptr, ~0u);
            record_->OMSetRenderTargets(1, stencil_target.GetAddressOf(), nullptr);
            record_->PSSetShader(s.stencil_out.Get(), nullptr, 0);
            record_->PSSetShaderResources(0, 1, stencil_from.GetAddressOf());
            record_->Draw(3, 0);
            t_counted += pixels;
            record_->PSSetShaderResources(0, 1, &none);
        }
        record_->OMSetDepthStencilState(depth ? s.depth_on.Get() : s.depth_off.Get(), 0);
        record_->OMSetBlendState(nullptr, nullptr, ~1u); // the first sample is not touched
        record_->PSSetShader(first ? plain.Get() : several.Get(), nullptr, 0);
        record_->OMSetRenderTargets(depth ? 0 : 1, depth ? nullptr : target.GetAddressOf(), depth_target.Get());
        record_->PSSetShaderResources(0, 1, from.GetAddressOf());
        record_->Draw(3, 0);
        t_counted += pixels * (desc.SampleDesc.Count - 1);
        if (stencil_target) { // the other samples' stencil: every bit to 0, then each bit to 1 where the first sample has it
            record_->OMSetDepthStencilState(s.stencil_zero.Get(), 0);
            record_->PSSetShader(nullptr, nullptr, 0);
            record_->Draw(3, 0);
            record_->PSSetShaderResources(0, 1, stencil_plain.GetAddressOf());
            for (int bit = 0; bit < 8; ++bit) {
                record_->OMSetDepthStencilState(s.stencil_one[bit].Get(), 0xff);
                record_->PSSetShader(s.stencil_bit[bit].Get(), nullptr, 0);
                record_->Draw(3, 0);
            }
        }
    }
    ComPtr<ID3D11CommandList> list;
    if (FAILED(record_->FinishCommandList(FALSE, &list)) || !ok) return false;
    coarse::Apply(c, device.Get(), 0, 0, 0, 0); // as in PlainScene::Draw
    c->ExecuteCommandList(list.Get(), TRUE);
    return true;
}

ID3D11RasterizerState* StateFor(ID3D11DeviceContext* c, ID3D11RasterizerState* game, uint32_t samples)
{
    if (!samples || !Nv().Ok()) return nullptr;
    ComPtr<ID3D11Device> device;
    c->GetDevice(&device);
    std::lock_guard<std::mutex> lock(g_m);
    if (device.Get() != g_device) { g_twins.clear(); g_device = device.Get(); }
    const std::pair<ID3D11RasterizerState*, uint32_t> key{game, samples};
    if (const auto found = g_twins.find(key); found != g_twins.end()) return found->second.state.Get();
    // The contexts keep their own references to what is bound, so an emptied table leaves them whole.
    if (g_twins.size() >= kMaxTwins) g_twins.clear();
    auto& twin = g_twins[key];
    twin.game = game;
    twin.state = Make(device.Get(), game, samples);
    return twin.state.Get();
}

void Unpack(ID3D11DeviceContext* c, ID3D11DepthStencilView* depth, uint32_t samples)
{
    if (!c || !depth || !samples || !Nv().Ok()) return;
    ID3D11RasterizerState* const centred = StateFor(c, nullptr, samples);
    if (!centred) return;
    ComPtr<ID3D11Device> device;
    c->GetDevice(&device);
    ComPtr<ID3D11RasterizerState> bound;
    c->RSGetState(&bound);
    c->RSSetState(centred); // the unpacking uses the positions that are bound
    const NvAPI_Status s = Nv().unpack(device.Get(), c, depth);
    c->RSSetState(bound.Get());
    if (s != NVAPI_OK) {
        static std::atomic<unsigned> said{0};
        if (said.fetch_add(1, std::memory_order_relaxed) < 4)
            eventlog::Emit("game_msaa", "api=dx11 depth not unpacked: status=%d deferred=%d", static_cast<int>(s),
                           c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? 1 : 0);
        Nv().Refused(); // a depth that cannot be read right is of no use
    }
}

bool PlainScene::Programs(ID3D11Device* device)
{
    if (device_.Get() != device) Release();
    if (depth_off_) return true;
    ComPtr<ID3DBlob> vs, color, first, depth;
    if (!Compile("vs", "vs_5_0", vs) || !Compile("color_ps", "ps_5_0", color) || !Compile("first_ps", "ps_5_0", first) || !Compile("depth_ps", "ps_5_0", depth)) return false;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.MultisampleEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC on{}, off{};
    on.DepthEnable = TRUE;
    on.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    on.DepthFunc = off.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) ||
        FAILED(device->CreatePixelShader(color->GetBufferPointer(), color->GetBufferSize(), nullptr, &color_ps_)) ||
        FAILED(device->CreatePixelShader(first->GetBufferPointer(), first->GetBufferSize(), nullptr, &first_ps_)) ||
        FAILED(device->CreatePixelShader(depth->GetBufferPointer(), depth->GetBufferSize(), nullptr, &depth_ps_)) ||
        FAILED(device->CreateRasterizerState(&rd, &raster_)) || FAILED(device->CreateDeferredContext(0, &record_)) ||
        FAILED(device->CreateDepthStencilState(&on, &depth_on_)) || FAILED(device->CreateDepthStencilState(&off, &depth_off_))) {
        Release();
        return false;
    }
    device_ = device;
    return true;
}

// Recorded apart and run with the game's state put back, as the depth twin's pass is (depth_reads.cpp).
bool PlainScene::Draw(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ShaderResourceView* from, ID3D11RenderTargetView* color,
                      ID3D11DepthStencilView* depth, UINT w, UINT h, UINT samples)
{
    const D3D11_VIEWPORT view{0, 0, float(w), float(h), 0, 1};
    record_->RSSetViewports(1, &view);
    record_->RSSetState(raster_.Get());
    record_->OMSetDepthStencilState(depth ? depth_on_.Get() : depth_off_.Get(), 0);
    record_->OMSetRenderTargets(color ? 1 : 0, color ? &color : nullptr, depth);
    record_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    record_->VSSetShader(vs_.Get(), nullptr, 0);
    record_->PSSetShader(ps, nullptr, 0);
    record_->PSSetShaderResources(0, 1, &from);
    record_->Draw(3, 0);
    ComPtr<ID3D11CommandList> list;
    if (FAILED(record_->FinishCommandList(FALSE, &list))) return false;
    t_counted += uint64_t(w) * h * samples;
    // A level's block shading may still be set on the game's context and would shade this pass in blocks too. The scene
    // is complete here, so it is switched off; the next draw's own check (CoarseBeforeDraw) sets what it needs.
    coarse::Apply(c, device_.Get(), 0, 0, 0, 0);
    c->ExecuteCommandList(list.Get(), TRUE);
    return true;
}

const char* PlainScene::Make(ID3D11DeviceContext* c, const SceneFrame& frame, SceneFrame& plain)
{
    ComPtr<ID3D11Device> device;
    c->GetDevice(&device);
    if (!Programs(device.Get())) return "The multisampled scene could not be made plain: its programs were not created.";
    plain = frame;
    auto* const cr = static_cast<ID3D11Resource*>(frame.color.d3d11_resource);
    auto* const dr = static_cast<ID3D11Resource*>(frame.depth.d3d11_resource);
    ComPtr<ID3D11Texture2D> color, depth;
    if (!cr || !dr || FAILED(cr->QueryInterface(IID_PPV_ARGS(&color))) || FAILED(dr->QueryInterface(IID_PPV_ARGS(&depth))))
        return "Scene textures unavailable.";
    D3D11_TEXTURE2D_DESC cd{}, dd{};
    color->GetDesc(&cd);
    depth->GetDesc(&dd);
    const bool placed = g_placing.load(std::memory_order_relaxed);
    if (cd.SampleDesc.Count > 1) {
        const DXGI_FORMAT stored = AsStored(DXGI_FORMAT(frame.color.view_format));
        if (!color_ || !Same(color_from_, cd) || color_stored_ != stored) {
            color_.Reset(); color_view_.Reset(); color_target_.Reset(); several_color_.Reset(); several_color_view_.Reset();
            auto d = cd;
            d.MipLevels = d.ArraySize = 1;
            d.SampleDesc = {1, 0};
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.CPUAccessFlags = d.MiscFlags = 0;
            const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, stored, 0, 1);
            if (FAILED(device->CreateTexture2D(&d, nullptr, &color_)) ||
                (FAILED(device->CreateShaderResourceView(color_.Get(), &view, &color_view_)) &&
                 FAILED(device->CreateShaderResourceView(color_.Get(), nullptr, &color_view_)))) {
                color_.Reset();
                return "The multisampled scene could not be made plain: no memory or format for its colour.";
            }
            color_from_ = cd;
            color_stored_ = stored;
        }
        // Placed samples all hold the same colour, so the resolve is that colour. Drawn on one sample, that sample is
        // the colour: it is read here, and the others are filled once, with the finished picture (PutBack).
        if (placed) {
            c->ResolveSubresource(color_.Get(), 0, color.Get(), D3D11CalcSubresource(0, frame.color.array_slice, 1), stored);
        } else {
            ComPtr<ID3D11ShaderResourceView> from = ReadableAsIs(device.Get(), color.Get(), cd, stored);
            if (!from) from = ReadableAsIs(device.Get(), color.Get(), cd, cd.Format); // sRGB alone, in and out alike
            if (!color_target_) {
                const CD3D11_RENDER_TARGET_VIEW_DESC to(D3D11_RTV_DIMENSION_TEXTURE2D, stored);
                if (FAILED(device->CreateRenderTargetView(color_.Get(), &to, &color_target_)) &&
                    FAILED(device->CreateRenderTargetView(color_.Get(), nullptr, &color_target_)))
                    return "The multisampled scene could not be made plain: its colour cannot be drawn.";
            }
            if (!from) {
                if (!several_color_view_) {
                    const CD3D11_SHADER_RESOURCE_VIEW_DESC read(D3D11_SRV_DIMENSION_TEXTURE2DMS, stored);
                    auto like = cd;
                    like.MipLevels = like.ArraySize = 1;
                    like.Usage = D3D11_USAGE_DEFAULT;
                    like.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    like.CPUAccessFlags = like.MiscFlags = 0;
                    if (FAILED(device->CreateTexture2D(&like, nullptr, &several_color_)) ||
                        (FAILED(device->CreateShaderResourceView(several_color_.Get(), &read, &several_color_view_)) &&
                         FAILED(device->CreateShaderResourceView(several_color_.Get(), nullptr, &several_color_view_))))
                        return "The multisampled scene could not be made plain: no memory or format for its samples.";
                }
                c->CopySubresourceRegion(several_color_.Get(), 0, 0, 0, 0, color.Get(), D3D11CalcSubresource(0, frame.color.array_slice, 1), nullptr);
                from = several_color_view_;
            }
            if (!Draw(c, first_ps_.Get(), from.Get(), color_target_.Get(), nullptr, cd.Width, cd.Height))
                return "The multisampled scene's colour could not be read.";
        }
        plain.color.d3d11_resource = color_.Get();
        plain.color.samples = 1;
        plain.color.array_slice = plain.color.mip = 0;
    }
    if (dd.SampleDesc.Count > 1) {
        const auto f = FormatsOf(dd.Format);
        if (!f.texture) return "The multisampled scene could not be made plain: its depth format is not known.";
        if (!depth_ || !Same(depth_from_, dd)) {
            depth_.Reset(); several_depth_.Reset(); several_depth_view_.Reset(); depth_target_.Reset();
            auto d = dd;
            d.MipLevels = d.ArraySize = 1;
            d.Format = f.texture;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
            d.CPUAccessFlags = d.MiscFlags = 0;
            d.SampleDesc = {1, 0};
            const CD3D11_DEPTH_STENCIL_VIEW_DESC target(D3D11_DSV_DIMENSION_TEXTURE2D, f.target);
            if (FAILED(device->CreateTexture2D(&d, nullptr, &depth_)) ||
                FAILED(device->CreateDepthStencilView(depth_.Get(), &target, &depth_target_))) {
                depth_.Reset();
                return "The multisampled scene could not be made plain: no memory or format for its depth.";
            }
            depth_from_ = dd;
        }
        if (placed) {
            const CD3D11_DEPTH_STENCIL_VIEW_DESC own(dd.ArraySize > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS,
                                                     f.target, 0, frame.depth.array_slice, 1);
            ComPtr<ID3D11DepthStencilView> packed;
            if (FAILED(device->CreateDepthStencilView(depth.Get(), &own, &packed))) return "The multisampled scene's depth could not be unpacked.";
            Unpack(c, packed.Get(), dd.SampleDesc.Count);
        }
        ComPtr<ID3D11ShaderResourceView> from = ReadableAsIs(device.Get(), depth.Get(), dd, f.view);
        if (!from) {
            if (!several_depth_view_) {
                auto like = dd;
                like.MipLevels = like.ArraySize = 1;
                like.Format = f.texture;
                like.Usage = D3D11_USAGE_DEFAULT;
                like.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
                like.CPUAccessFlags = like.MiscFlags = 0;
                const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2DMS, f.view);
                if (FAILED(device->CreateTexture2D(&like, nullptr, &several_depth_)) ||
                    FAILED(device->CreateShaderResourceView(several_depth_.Get(), &view, &several_depth_view_)))
                    return "The multisampled scene could not be made plain: no memory or format for its depth's samples.";
            }
            c->CopySubresourceRegion(several_depth_.Get(), 0, 0, 0, 0, depth.Get(), D3D11CalcSubresource(0, frame.depth.array_slice, 1), nullptr);
            from = several_depth_view_;
        }
        if (!Draw(c, depth_ps_.Get(), from.Get(), nullptr, depth_target_.Get(), dd.Width, dd.Height))
            return "The multisampled scene's depth could not be read.";
        plain.depth.d3d11_resource = depth_.Get();
        plain.depth.samples = 1;
        plain.depth.format = f.texture;
        plain.depth.array_slice = plain.depth.mip = 0;
    }
    return nullptr;
}

bool PlainScene::PutBack(ID3D11DeviceContext* c, const SceneFrame& frame)
{
    if (frame.color.samples <= 1 || !color_ || !device_) return false;
    // Its view is made for this call only, from the texture as it is now: a swap chain's buffer is never held across a
    // present, and what was remembered from an earlier texture says nothing about this one's slices.
    auto* const target = static_cast<ID3D11Resource*>(frame.color.d3d11_resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!target || FAILED(target->QueryInterface(IID_PPV_ARGS(&texture)))) return false;
    D3D11_TEXTURE2D_DESC now{};
    texture->GetDesc(&now);
    const DXGI_FORMAT format = AsStored(DXGI_FORMAT(frame.color.view_format));
    // The plain picture was made from this very texture and view (Make, this hand-over); anything else is not written.
    if (!Same(color_from_, now) || color_stored_ != format || now.SampleDesc.Count <= 1 || frame.color.array_slice >= now.ArraySize) return false;
    const CD3D11_RENDER_TARGET_VIEW_DESC view(now.ArraySize > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DMS,
                                              format, 0, frame.color.array_slice, 1);
    ComPtr<ID3D11RenderTargetView> rtv;
    // A window's own picture may refuse a view of its stored format; with one slice the view it gives by itself is that slice.
    if (FAILED(device_->CreateRenderTargetView(target, &view, &rtv)) &&
        (now.ArraySize > 1 || FAILED(device_->CreateRenderTargetView(target, nullptr, &rtv)))) return false;
    return Draw(c, color_ps_.Get(), color_view_.Get(), rtv.Get(), nullptr, now.Width, now.Height, now.SampleDesc.Count);
}

namespace { thread_local const ID3D11Resource* t_whole = nullptr; } // identity only
void Whole(const ID3D11Resource* color) { t_whole = color; }
bool TakeWhole(const ID3D11Resource* color) { return std::exchange(t_whole, nullptr) == color && color; }

void PlainScene::Release() { *this = {}; }

} // namespace na::native11::centred
