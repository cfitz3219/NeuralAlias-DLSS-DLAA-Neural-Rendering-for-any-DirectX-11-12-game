// Test only. Dispatch the DirectX shader that the current Vulkan shader was ported from.
// Keep the reference independent of subsequent changes to the DirectX sharpening filter.
// Both outputs use RGBA16F. Readback and waiting occur only in the test executable.
#pragma once
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include "host_dx12/settings.hpp"

inline bool CompareVulkanSharpenReference(uint32_t w, uint32_t h, const void* input, const void* depth,
                                 const void* vk_output, uint32_t percent)
{
    using Microsoft::WRL::ComPtr;
    const char shader[] =
#include "vulkan_sharpen_reference.inc"
    ;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &d, nullptr, &ctx))) return false;
    ComPtr<ID3DBlob> bytecode, errors;
    if (FAILED(D3DCompile(shader, sizeof shader - 1, nullptr, nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bytecode, &errors))) return false;
    ComPtr<ID3D11ComputeShader> cs;
    if (FAILED(d->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &cs))) return false;
    D3D11_TEXTURE2D_DESC image{};
    image.Width = w; image.Height = h; image.MipLevels = image.ArraySize = image.SampleDesc.Count = 1;
    image.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; image.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{input, w * 8, 0};
    ComPtr<ID3D11Texture2D> color, z, out, staging;
    if (FAILED(d->CreateTexture2D(&image, &init, &color))) return false;
    image.Format = DXGI_FORMAT_R32_FLOAT; init = {depth, w * 4, 0};
    if (FAILED(d->CreateTexture2D(&image, &init, &z))) return false;
    image.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; image.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(d->CreateTexture2D(&image, nullptr, &out))) return false;
    image.BindFlags = 0; image.Usage = D3D11_USAGE_STAGING; image.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(d->CreateTexture2D(&image, nullptr, &staging))) return false;
    ComPtr<ID3D11ShaderResourceView> srv[2];
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(d->CreateShaderResourceView(color.Get(), nullptr, &srv[0])) ||
        FAILED(d->CreateShaderResourceView(z.Get(), nullptr, &srv[1])) ||
        FAILED(d->CreateUnorderedAccessView(out.Get(), nullptr, &uav))) return false;
    const auto strength = na::settings::SharpenStrength(percent);
    const auto detail = na::settings::ClarityDetailStrength(strength);
    const float upper = detail > 100 ? float(detail - 100) / 50 : 0.f;
    struct Constants { float maximum; uint32_t w,h; float halo; uint32_t depth,reversed,zw,zh; float color; uint32_t unorm; float gain,wide; };
    const Constants constants{65504.f,w,h,strength > 100 ? float(strength - 100)/100 : 0.f,1,0,w,h,
        float(strength)/na::settings::kMaxSharpenStrength,0,
        std::exp2((float(detail)-100)/50)*(1+.30f*upper*upper),float(detail)/na::settings::kMaxSharpenStrength};
    static_assert(sizeof(Constants) == 48);
    D3D11_BUFFER_DESC desc{}; desc.ByteWidth = sizeof(constants); desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    init = {&constants,0,0};
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(d->CreateBuffer(&desc,&init,&cb))) return false;
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER; sd.MaxAnisotropy = 1;
    ComPtr<ID3D11SamplerState> sampler;
    if (FAILED(d->CreateSamplerState(&sd,&sampler))) return false;
    ID3D11ShaderResourceView* srvs[]{srv[0].Get(),srv[1].Get()};
    ctx->CSSetShader(cs.Get(),nullptr,0); ctx->CSSetShaderResources(0,2,srvs);
    ctx->CSSetSamplers(0,1,sampler.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0,1,uav.GetAddressOf(),nullptr);
    ctx->CSSetConstantBuffers(0,1,cb.GetAddressOf()); ctx->Dispatch((w+15)/16,(h+15)/16,1);
    ctx->CopyResource(staging.Get(),out.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped))) return false;
    uint32_t changed=0, differing=0, worst=0, alpha_errors=0;
    for (uint32_t y=0;y<h;++y) {
        const auto* dx = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(mapped.pData)+y*mapped.RowPitch);
        const auto* vk = static_cast<const uint16_t*>(vk_output)+size_t(y)*w*4;
        const auto* before = static_cast<const uint16_t*>(input)+size_t(y)*w*4;
        for (uint32_t x=0;x<w*4;++x) {
            const auto difference = static_cast<uint32_t>(std::abs(int(dx[x])-int(vk[x])));
            worst = std::max(worst,difference); differing += difference != 0; changed += before[x]!=vk[x];
            if ((x&3)==3 && (dx[x]!=before[x] || vk[x]!=before[x])) ++alpha_errors;
        }
    }
    ctx->Unmap(staging.Get(),0);
    std::printf("sharpen %u: %u channels, %u changed by Vulkan, %u differ from the reference, maximum %u half-float steps, %u alpha errors\n",
                percent,w*h*4,changed,differing,worst,alpha_errors);
    return changed && worst <= 2 && !alpha_errors;
}
