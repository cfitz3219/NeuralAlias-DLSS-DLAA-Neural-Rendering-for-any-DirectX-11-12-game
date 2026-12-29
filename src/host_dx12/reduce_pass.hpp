// A picture into a smaller one: every new pixel is the mean of the ones it covers. For games drawing above 100 % whose
// own temporal pass also brings the picture down to the screen's size: DLAA works at the size drawn, its picture is brought
// down here and goes into that pass's output. Both APIs, the same program.
#pragma once
#include "core/shader_cache.hpp"
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::reduce {

constexpr char kSource[] = R"(
Texture2D<float4> from : register(t0);
RWTexture2D<float4> to : register(u0);
[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID)
{
    uint2 a, b;
    from.GetDimensions(a.x, a.y);
    to.GetDimensions(b.x, b.y);
    if (any(id.xy >= b)) return;
    const float2 lo = float2(id.xy) * float2(a) / float2(b), hi = float2(id.xy + 1) * float2(a) / float2(b);
    const int2 first = int2(lo), last = min(int2(ceil(hi - 0.001)), int2(a)) - 1;
    float4 sum = 0;
    float weight = 0;
    [loop] for (int y = first.y; y <= last.y; ++y)
        [loop] for (int x = first.x; x <= last.x; ++x)
        {
            const float2 part = saturate(min(hi, float2(x, y) + 1) - max(lo, float2(x, y))); // the share of this pixel covered
            const float w = part.x * part.y;
            sum += from.Load(int3(x, y, 0)) * w;
            weight += w;
        }
    to[id.xy] = sum / max(weight, 1e-6);
}
)";
inline bool Compile(Microsoft::WRL::ComPtr<ID3DBlob>& code)
{
    return SUCCEEDED(::na::shader_cache::Compile(kSource, sizeof kSource - 1, "Picture brought down", nullptr, nullptr, "main", "cs_5_0",
                                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr));
}

// DX11: the full-size picture DLAA is to write into, and the small one made from it on the game's context.
class Pass11 {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
public:
    bool Ready(ID3D11Device* device, uint32_t w, uint32_t h, uint32_t to_w, uint32_t to_h, DXGI_FORMAT format)
    {
        if (full_ && device_.Get() == device && w == w_ && h == h_ && to_w == to_w_ && to_h == to_h_ && format == format_) return true;
        if (device_.Get() != device) { shader_.Reset(); device_ = device; }
        full_.Reset(); small_.Reset(); read_.Reset(); write_.Reset();
        if (!device) return false;
        if (!shader_) {
            Ptr<ID3DBlob> code;
            if (!Compile(code) || FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader_))) return false;
        }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = format;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        Ptr<ID3D11Texture2D> full;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &full)) || FAILED(device->CreateShaderResourceView(full.Get(), nullptr, &read_))) return false;
        d.Width = to_w;
        d.Height = to_h;
        d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &small_)) || FAILED(device->CreateUnorderedAccessView(small_.Get(), nullptr, &write_))) return false;
        full_ = full;
        w_ = w; h_ = h; to_w_ = to_w; to_h_ = to_h; format_ = format;
        return true;
    }
    ID3D11Texture2D* Full() const { return full_.Get(); }
    ID3D11Texture2D* Small() const { return small_.Get(); }
    void Run(ID3D11DeviceContext* c) const // the game's bindings come back
    {
        Ptr<ID3D11ComputeShader> shader;
        Ptr<ID3D11ShaderResourceView> read;
        Ptr<ID3D11UnorderedAccessView> write;
        ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES]{};
        UINT n = D3D11_SHADER_MAX_INTERFACES;
        c->CSGetShader(&shader, instances, &n);
        c->CSGetShaderResources(0, 1, &read);
        c->CSGetUnorderedAccessViews(0, 1, &write);
        ID3D11ShaderResourceView* srv = read_.Get();
        ID3D11UnorderedAccessView* uav = write_.Get();
        c->CSSetShader(shader_.Get(), nullptr, 0);
        c->CSSetShaderResources(0, 1, &srv);
        c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        c->Dispatch((to_w_ + 7) / 8, (to_h_ + 7) / 8, 1);
        srv = read.Get();
        uav = write.Get();
        c->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        c->CSSetShaderResources(0, 1, &srv);
        c->CSSetShader(shader.Get(), instances, n);
        for (UINT i = 0; i < n; ++i) if (instances[i]) instances[i]->Release();
    }
private:
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11ComputeShader> shader_;
    Ptr<ID3D11Texture2D> full_, small_;
    Ptr<ID3D11ShaderResourceView> read_;
    Ptr<ID3D11UnorderedAccessView> write_;
    uint32_t w_ = 0, h_ = 0, to_w_ = 0, to_h_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

// DX12: on our own part of a list, whose state is put back afterwards by the caller. The small picture rests in
// UNORDERED_ACCESS. The caller has waited for earlier uses before Ready makes another size.
class Pass12 {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
public:
    bool Fits(uint32_t to_w, uint32_t to_h, DXGI_FORMAT format) const { return small_ && to_w == to_w_ && to_h == to_h_ && format == format_; }
    bool Made() const { return small_ != nullptr; }
    bool Ready(ID3D12Device* device, uint32_t to_w, uint32_t to_h, DXGI_FORMAT format, uint32_t slots)
    {
        if (Fits(to_w, to_h, format)) return true;
        small_.Reset();
        if (!pipeline_) {
            D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable = {2, ranges};
            D3D12_ROOT_SIGNATURE_DESC rd{1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
            Ptr<ID3DBlob> blob, code;
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
            if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
                FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_.ReleaseAndGetAddressOf()))) ||
                FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap_.ReleaseAndGetAddressOf()))) || !Compile(code)) return false;
            D3D12_COMPUTE_PIPELINE_STATE_DESC cp{};
            cp.pRootSignature = root_.Get();
            cp.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            if (FAILED(device->CreateComputePipelineState(&cp, IID_PPV_ARGS(&pipeline_)))) return false;
            stride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            device_ = device;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = to_w;
        d.Height = to_h;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Format = format;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&small_)))) return false;
        to_w_ = to_w; to_h_ = to_h; format_ = format;
        return true;
    }
    // `full` is readable by compute, of the format the small picture was made in; a barrier on Small() must follow.
    void Run(ID3D12GraphicsCommandList* l, ID3D12Resource* full, uint32_t slot) const
    {
        auto cpu = heap_->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(slot) * 2 * stride_;
        gpu.ptr += UINT64(slot) * 2 * stride_;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format_;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        device_->CreateShaderResourceView(full, &srv, cpu);
        cpu.ptr += stride_;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = format_;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(small_.Get(), nullptr, &uav, cpu);
        ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetComputeRootSignature(root_.Get());
        l->SetPipelineState(pipeline_.Get());
        l->SetComputeRootDescriptorTable(0, gpu);
        l->Dispatch((to_w_ + 7) / 8, (to_h_ + 7) / 8, 1);
    }
    ID3D12Resource* Small() const { return small_.Get(); }
private:
    Ptr<ID3D12Device> device_;
    Ptr<ID3D12RootSignature> root_;
    Ptr<ID3D12PipelineState> pipeline_;
    Ptr<ID3D12DescriptorHeap> heap_;
    Ptr<ID3D12Resource> small_;
    UINT stride_ = 0;
    uint32_t to_w_ = 0, to_h_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

} // namespace na::reduce
