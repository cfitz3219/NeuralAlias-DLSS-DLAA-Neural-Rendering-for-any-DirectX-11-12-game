#include "host_dx12/native11/centred_samples.hpp"

#include "core/shader_cache.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/native11/coarse11.hpp"
#include "host_dx12/native11/input_provider.hpp"

#include <d3d11_1.h>
#include <nvapi.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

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
        HMODULE nv = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto query = nv ? reinterpret_cast<QueryFn>(GetProcAddress(nv, "nvapi_QueryInterface")) : nullptr;
        const auto init = query ? reinterpret_cast<InitFn>(query(0x0150e828)) : nullptr;
        if (init && init() == NVAPI_OK) {
            create = reinterpret_cast<CreateStateFn>(query(0xdb8d28af));
            unpack = reinterpret_cast<UnpackFn>(query(0x3a94e822));
        }
        const bool ok = create && unpack;
        if (!ok) game_msaa::Impossible();
        eventlog::Emit("game_msaa", "api=dx11 %s", ok ? "NVIDIA's driver can place samples: the game's MSAA can be turned off"
                       : "placing samples in DirectX 11 needs an NVIDIA card and driver: the game's MSAA stays on");
    }
    bool Ok() const { return create && unpack; }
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
        game_msaa::Impossible();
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
           a.SampleDesc.Quality == b.SampleDesc.Quality;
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
)";
bool Compile(const char* entry, const char* target, ComPtr<ID3DBlob>& code)
{
    return SUCCEEDED(::na::shader_cache::Compile(kShaders, sizeof kShaders - 1, "Centred samples", nullptr, nullptr, entry, target,
                                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr));
}

} // namespace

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
        game_msaa::Impossible(); // a depth that cannot be read right is worse than the game's own anti-aliasing
    }
}

bool PlainScene::Programs(ID3D11Device* device)
{
    if (device_.Get() != device) Release();
    if (depth_off_) return true;
    ComPtr<ID3DBlob> vs, color, depth;
    if (!Compile("vs", "vs_5_0", vs) || !Compile("color_ps", "ps_5_0", color) || !Compile("depth_ps", "ps_5_0", depth)) return false;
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
                      ID3D11DepthStencilView* depth, UINT w, UINT h)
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
    if (cd.SampleDesc.Count > 1) {
        if (!color_ || !Same(color_from_, cd)) {
            color_.Reset(); color_view_.Reset();
            auto d = cd;
            d.MipLevels = d.ArraySize = 1;
            d.SampleDesc = {1, 0};
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.CPUAccessFlags = d.MiscFlags = 0;
            const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, AsStored(DXGI_FORMAT(frame.color.view_format)), 0, 1);
            if (FAILED(device->CreateTexture2D(&d, nullptr, &color_)) ||
                (FAILED(device->CreateShaderResourceView(color_.Get(), &view, &color_view_)) &&
                 FAILED(device->CreateShaderResourceView(color_.Get(), nullptr, &color_view_)))) {
                color_.Reset();
                return "The multisampled scene could not be made plain: no memory or format for its colour.";
            }
            color_from_ = cd;
        }
        // Every sample holds the same colour, so the resolve is that colour.
        c->ResolveSubresource(color_.Get(), 0, color.Get(), D3D11CalcSubresource(0, frame.color.array_slice, 1), AsStored(DXGI_FORMAT(frame.color.view_format)));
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
            auto one = d;
            one.SampleDesc = {1, 0};
            const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2DMS, f.view);
            const CD3D11_DEPTH_STENCIL_VIEW_DESC target(D3D11_DSV_DIMENSION_TEXTURE2D, f.target);
            if (FAILED(device->CreateTexture2D(&d, nullptr, &several_depth_)) || FAILED(device->CreateTexture2D(&one, nullptr, &depth_)) ||
                FAILED(device->CreateShaderResourceView(several_depth_.Get(), &view, &several_depth_view_)) ||
                FAILED(device->CreateDepthStencilView(depth_.Get(), &target, &depth_target_))) {
                depth_.Reset();
                return "The multisampled scene could not be made plain: no memory or format for its depth.";
            }
            depth_from_ = dd;
        }
        const CD3D11_DEPTH_STENCIL_VIEW_DESC own(dd.ArraySize > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS,
                                                 f.target, 0, frame.depth.array_slice, 1);
        ComPtr<ID3D11DepthStencilView> packed;
        if (FAILED(device->CreateDepthStencilView(depth.Get(), &own, &packed))) return "The multisampled scene's depth could not be unpacked.";
        Unpack(c, packed.Get(), dd.SampleDesc.Count);
        c->CopySubresourceRegion(several_depth_.Get(), 0, 0, 0, 0, depth.Get(), D3D11CalcSubresource(0, frame.depth.array_slice, 1), nullptr);
        if (!Draw(c, depth_ps_.Get(), several_depth_view_.Get(), nullptr, depth_target_.Get(), dd.Width, dd.Height))
            return "The multisampled scene's depth could not be read.";
        plain.depth.d3d11_resource = depth_.Get();
        plain.depth.samples = 1;
        plain.depth.format = f.texture;
        plain.depth.array_slice = plain.depth.mip = 0;
    }
    return nullptr;
}

void PlainScene::PutBack(ID3D11DeviceContext* c, const SceneFrame& frame)
{
    if (frame.color.samples <= 1 || !color_ || !device_) return;
    // Its view is made for this call only: a swap chain's buffer is never held across a present.
    const DXGI_FORMAT format = AsStored(DXGI_FORMAT(frame.color.view_format));
    const bool several = color_from_.ArraySize > 1;
    const CD3D11_RENDER_TARGET_VIEW_DESC view(several ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DMS,
                                              format, 0, frame.color.array_slice, 1);
    auto* const target = static_cast<ID3D11Resource*>(frame.color.d3d11_resource);
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device_->CreateRenderTargetView(target, &view, &rtv)) && FAILED(device_->CreateRenderTargetView(target, nullptr, &rtv))) return;
    Draw(c, color_ps_.Get(), color_view_.Get(), rtv.Get(), nullptr, color_from_.Width, color_from_.Height);
}

void PlainScene::Release() { *this = {}; }

} // namespace na::native11::centred
