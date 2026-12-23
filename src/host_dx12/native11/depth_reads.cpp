#include "depth_reads.hpp"
#include "core/depth_unjitter.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/scale/depth_unjitter_shader.hpp"
#include <d3dcompiler.h>
#include "core/shader_cache.hpp"
#include <cmath>

namespace na::native11 {
namespace {
using Microsoft::WRL::ComPtr;

struct Formats { DXGI_FORMAT dsv, srv; };
Formats FormatsFor(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R16_TYPELESS: return {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM};
    case DXGI_FORMAT_R24G8_TYPELESS: return {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS};
    case DXGI_FORMAT_R32_TYPELESS: return {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT};
    case DXGI_FORMAT_R32G8X24_TYPELESS: return {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS};
    default: return {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    }
}

bool Compile(const char* entry, const char* profile, bool several_samples, ComPtr<ID3DBlob>& code)
{
    const D3D_SHADER_MACRO definitions[]{{"NA_RASTER_EXPANSION", "1"}, {"NA_ACTIVE_DEPTH_RECT", "1"},
                                        {several_samples ? "NA_SEVERAL_SAMPLES" : nullptr, several_samples ? "1" : nullptr}, {nullptr, nullptr}};
    const auto& shader = na::depth::unjitter::kSource;
    return SUCCEEDED(::na::shader_cache::Compile(shader, sizeof shader - 1, "depth_unjitter", definitions, nullptr,
        entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0, &code, nullptr));
}

struct Constants {
    float jitter_x, jitter_y;
    int last_x, last_y;
    float curve, noise, inverse_width, inverse_height;
};
static_assert(sizeof(Constants) == 32);
// A level shaded in 2x2 blocks moves the picture by up to a pixel and a half (core/fold_shading.hpp); the correction
// takes whole pixels by reading on (core/depth_unjitter.hpp). Half a pixel was DLAA's range only.
constexpr float kMaxNudge = 2.0f;

}

bool DepthReadTwin::Prepare(ID3D11Resource* depth)
{
    if (source_.Get() == depth) return draw_ != nullptr;
    source_ = depth;
    twin_.Reset(); input_.Reset(); output_.Reset(); target_.Reset(); draw_.Reset();
    ComPtr<ID3D11Texture2D> original;
    if (FAILED(depth->QueryInterface(IID_PPV_ARGS(&original)))) {
        reason_ = "scene depth is not a 2D texture";
        return false;
    }
    original->GetDesc(&desc_);
    if (desc_.MipLevels != 1 || desc_.ArraySize != 1) { reason_ = "depth with several slices or mips"; return false; }
    const auto formats = FormatsFor(desc_.Format);
    if (formats.dsv == DXGI_FORMAT_UNKNOWN ||
        (desc_.BindFlags & (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)) !=
            (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE)) {
        reason_ = "scene depth has no compatible depth-plane shader view";
        return false;
    }
    const bool several = desc_.SampleDesc.Count > 1;
    if (!raster_) {
        ComPtr<ID3DBlob> vertex;
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(Constants);
        buffer.Usage = D3D11_USAGE_DEFAULT;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_DEPTH_STENCIL_DESC state{};
        state.DepthEnable = TRUE;
        state.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        state.DepthFunc = D3D11_COMPARISON_ALWAYS;
        state.FrontFace = state.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP,
                                           D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.DepthClipEnable = TRUE;
        if (!Compile("vs", "vs_5_0", false, vertex) ||
            FAILED(device_->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, vs_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateBuffer(&buffer, nullptr, constants_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateDepthStencilState(&state, depth_state_.ReleaseAndGetAddressOf())) ||
            FAILED(device_->CreateRasterizerState(&raster, raster_.ReleaseAndGetAddressOf()))) {
            reason_ = "depth correction programs unavailable";
            return false;
        }
    }
    if (!ps_ || ps_several_samples_ != several) {
        ComPtr<ID3DBlob> pixel;
        ps_.Reset();
        if (!Compile("ps", "ps_5_0", several, pixel) ||
            FAILED(device_->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &ps_))) {
            reason_ = "depth correction programs unavailable";
            return false;
        }
        ps_several_samples_ = several;
    }
    D3D11_TEXTURE2D_DESC twin_desc = desc_;
    twin_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    twin_desc.Usage = D3D11_USAGE_DEFAULT;
    twin_desc.CPUAccessFlags = twin_desc.MiscFlags = 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = formats.srv;
    srv.ViewDimension = several ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
    if (!several) srv.Texture2D.MipLevels = 1;
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = formats.dsv;
    dsv.ViewDimension = several ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11Texture2D> twin;
    if (FAILED(device_->CreateTexture2D(&twin_desc, nullptr, &twin)) ||
        FAILED(device_->CreateShaderResourceView(depth, &srv, &input_)) ||
        FAILED(device_->CreateShaderResourceView(twin.Get(), &srv, &output_)) ||
        FAILED(device_->CreateDepthStencilView(twin.Get(), &dsv, &target_))) {
        reason_ = "could not create the corrected depth texture and views";
        return false;
    }
    // Record the isolated pass once per depth allocation. Execute with state
    // restoration so neither a compute consumer's UAVs nor a lighting draw's
    // render targets, predication and shader stages are disturbed.
    ComPtr<ID3D11DeviceContext> record;
    if (FAILED(device_->CreateDeferredContext(0, &record))) {
        reason_ = "could not create the private depth correction context";
        return false;
    }
    const D3D11_VIEWPORT viewport{0, 0, float(desc_.Width), float(desc_.Height), 0, 1};
    record->RSSetViewports(1, &viewport);
    record->RSSetState(raster_.Get());
    record->OMSetRenderTargets(0, nullptr, target_.Get());
    record->OMSetDepthStencilState(depth_state_.Get(), 0);
    record->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    record->VSSetShader(vs_.Get(), nullptr, 0);
    record->PSSetShader(ps_.Get(), nullptr, 0);
    record->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
    record->PSSetShaderResources(0, 1, input_.GetAddressOf());
    record->Draw(3, 0);
    if (FAILED(record->FinishCommandList(FALSE, &draw_))) {
        reason_ = "could not record the private depth correction";
        return false;
    }
    twin_ = std::move(twin);
    view_format_ = formats.srv;
    return true;
}

bool DepthReadTwin::Refresh(ID3D11DeviceContext* context, ID3D11Resource* depth, float jitter_x, float jitter_y,
                            float border, UINT active_width, UINT active_height)
{
    if (!context || !depth || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
        !std::isfinite(jitter_x) || !std::isfinite(jitter_y) || std::fabs(jitter_x) > kMaxNudge || std::fabs(jitter_y) > kMaxNudge) {
        reason_ = "unqualified context or raster sample";
        return false;
    }
    ComPtr<ID3D11Device> owner;
    context->GetDevice(&owner);
    if (device_.Get() != owner.Get()) {
        device_ = owner;
        vs_.Reset(); ps_.Reset(); constants_.Reset(); depth_state_.Reset(); raster_.Reset();
        source_.Reset(); draw_.Reset();
    }
    // A debug or proxy device may return wrapped resources to the underlying
    // context's detours. Only use private resources on the device's own context.
    ComPtr<ID3D11DeviceContext> immediate;
    owner->GetImmediateContext(&immediate);
    if (immediate.Get() != context) {
        reason_ = "wrapped device and context use different resource interfaces";
        return false;
    }
    if (!Prepare(depth)) return false;
    // VARIANT: referee/centred-samples: one depth per pixel holds only while the samples are drawn at its centre.
    if (desc_.SampleDesc.Count > 1 && !game_msaa::InForce(desc_.SampleDesc.Count)) { reason_ = "multisampled depth"; return false; }
    if (!active_width || active_width > desc_.Width || !active_height || active_height > desc_.Height) {
        reason_ = "depth raster footprint outside the texture";
        return false;
    }
    const na::depth::unjitter::Params defaults;
    const Constants args{jitter_x, jitter_y, static_cast<int>(active_width) - 1, static_cast<int>(active_height) - 1,
        defaults.curve, defaults.noise, 2.f * border / float(active_width), 2.f * border / float(active_height)}; // W + 2 border pixels across
    context->UpdateSubresource(constants_.Get(), 0, nullptr, &args, 0, 0);
    context->ExecuteCommandList(draw_.Get(), TRUE);
    reason_ = "current scene depth corrected";
    return true;
}

ID3D11ShaderResourceView* DepthReadTwin::ViewFor(ID3D11ShaderResourceView* original) const
{
    if (!original || !twin_) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    original->GetDesc(&desc);
    if (desc.Format != view_format_) return nullptr;
    if (desc_.SampleDesc.Count > 1) {
        if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS) return nullptr;
    } else if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Texture2D.MostDetailedMip != 0 ||
               (desc.Texture2D.MipLevels != 1 && desc.Texture2D.MipLevels != UINT(-1))) return nullptr;
    ComPtr<ID3D11Resource> resource;
    original->GetResource(&resource);
    return resource.Get() == source_.Get() ? output_.Get() : nullptr;
}

ID3D11Resource* DepthReadTwin::SourceForCopy(ID3D11Resource* destination) const
{
    if (!twin_ || !destination || (desc_.Format != DXGI_FORMAT_R32_TYPELESS && desc_.Format != DXGI_FORMAT_R16_TYPELESS))
        return nullptr;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(destination->QueryInterface(IID_PPV_ARGS(&texture)))) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.BindFlags != D3D11_BIND_SHADER_RESOURCE || desc.Usage != D3D11_USAGE_DEFAULT ||
        desc.CPUAccessFlags || desc.MiscFlags || desc.Format != desc_.Format || desc.Width != desc_.Width ||
        desc.Height != desc_.Height || desc.ArraySize != 1 || desc.MipLevels != 1 ||
        desc.SampleDesc.Count != desc_.SampleDesc.Count || desc.SampleDesc.Quality != desc_.SampleDesc.Quality) return nullptr;
    return twin_.Get();
}
} // namespace na::native11
