// core/world_depth.hpp on the graphics card: DX11 on the game's context, DX12 on our part of a list.
#pragma once
#include "core/shader_cache.hpp"
#include "core/world_depth.hpp"
#include "host_dx12/depth_format.hpp"
#include "host_dx12/diag/event_log.hpp"
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace na::world_depth {

template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;

inline Watch& TheWatch() { static Watch w; return w; } // one game, one answer: the copy at the clear and the pass share it
inline void Answer(const char* api, const uint32_t (&n)[8])
{
    if (!n[2]) return;
    if (TheWatch().Said(n[4] != 0))
        na::eventlog::Emit("world_depth", "api=%s kept=%d after_clear=%u before_clear=%u looked_at=%u rule=\"%s\"", api, TheWatch().Used() ? 1 : 0, n[0], n[1], n[2],
                           TheWatch().Used() ? "the game empties the depth and draws what is held in front: the world's depth is put back behind it"
                                             : "the depth is no longer emptied before what is held in front is drawn");
}

// Compiled beside the game, never on its frames.
struct Programs {
    Ptr<ID3DBlob> code[kSteps];
    std::atomic<int> state{0}; // 0 not asked, 1 compiling, 2 ready, 3 failed
};
inline const Programs* TheCode()
{
    static Programs* const p = new Programs; // outlives the thread
    int none = 0;
    if (p->state.compare_exchange_strong(none, 1))
        std::thread([] {
            Programs* const q = p;
            constexpr const char* step[kSteps] = {"0", "0", "1", "2", "3"};
            constexpr const char* empty[kSteps] = {"0", "1", "0", "0", "0"};
            bool ok = true;
            for (uint32_t i = 0; i < kSteps && ok; ++i) {
                const D3D_SHADER_MACRO m[] = {{"STEP", step[i]}, {"EMPTY", empty[i]}, {nullptr, nullptr}};
                ok = SUCCEEDED(::na::shader_cache::Compile(kHlsl, sizeof kHlsl - 1, "World depth", m, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &q->code[i], nullptr));
            }
            q->state.store(ok ? 2 : 3, std::memory_order_release);
        }).detach();
    return p->state.load(std::memory_order_acquire) == 2 ? p : nullptr;
}

inline DXGI_FORMAT CopyFormat(DXGI_FORMAT f)
{
    if (na::depth::IsDepth24(f)) return DXGI_FORMAT_R24G8_TYPELESS;
    if (f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || f == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) return DXGI_FORMAT_R32G8X24_TYPELESS;
    if (na::depth::PlaneZeroCopiesToR32F(f)) return DXGI_FORMAT_R32_TYPELESS;
    return DXGI_FORMAT_UNKNOWN; // 16-bit depth is not taken by the hand-over either
}
inline DXGI_FORMAT ReadFormat(DXGI_FORMAT copy)
{
    return copy == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : copy == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
}

class Pass11 {
public:
    // Before the game's clear of `depth`, on the same context.
    bool Keep(ID3D11DeviceContext* c, ID3D11Resource* depth, uint32_t mip, uint32_t slice)
    {
        Ptr<ID3D11Texture2D> from;
        if (!TheCode() || !depth || FAILED(depth->QueryInterface(IID_PPV_ARGS(&from)))) return false;
        D3D11_TEXTURE2D_DESC d{};
        from->GetDesc(&d);
        const DXGI_FORMAT f = CopyFormat(d.Format);
        if (f == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1 || mip >= d.MipLevels || slice >= d.ArraySize) return false;
        const uint32_t w = (std::max)(1u, d.Width >> mip), h = (std::max)(1u, d.Height >> mip);
        Ptr<ID3D11Device> device;
        c->GetDevice(&device);
        if (!kept_ || device_.Get() != device.Get() || w != w_ || h != h_ || f != format_) {
            if (device_.Get() != device.Get()) *this = Pass11{};
            kept_.Reset(); read_.Reset();
            D3D11_TEXTURE2D_DESC k{};
            k.Width = w; k.Height = h;
            k.MipLevels = k.ArraySize = k.SampleDesc.Count = 1;
            k.Format = f;
            k.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = ReadFormat(f);
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateTexture2D(&k, nullptr, &kept_)) || FAILED(device->CreateShaderResourceView(kept_.Get(), &v, &read_))) { kept_.Reset(); return false; }
            device_ = device; w_ = w; h_ = h; format_ = f;
        }
        c->CopySubresourceRegion(kept_.Get(), 0, 0, 0, 0, from.Get(), mip + slice * d.MipLevels, nullptr);
        return true;
    }
    // `depth` (R32_FLOAT, writable by shaders, of the kept picture's size) holds this picture's depth.
    void Run(ID3D11DeviceContext* c, ID3D11Texture2D* depth, bool reversed)
    {
        const Programs* code = TheCode();
        if (!code || !kept_ || !depth || !Make(code)) return;
        D3D11_TEXTURE2D_DESC d{};
        depth->GetDesc(&d);
        if (d.Width != w_ || d.Height != h_) return;
        Ptr<ID3D11UnorderedAccessView> write;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_FLOAT;
        u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(device_->CreateUnorderedAccessView(depth, &u, &write))) return;
        Read(c);
        Ptr<ID3D11ComputeShader> shader;
        Ptr<ID3D11ShaderResourceView> old_read;
        ID3D11UnorderedAccessView* old_write[2]{};
        ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES]{};
        UINT n = D3D11_SHADER_MAX_INTERFACES;
        c->CSGetShader(&shader, instances, &n);
        c->CSGetShaderResources(0, 1, &old_read);
        c->CSGetUnorderedAccessViews(0, 2, old_write);
        ID3D11ShaderResourceView* srv = read_.Get();
        ID3D11UnorderedAccessView* uav[2] = {write.Get(), numbers_view_.Get()};
        c->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
        c->CSSetShaderResources(0, 1, &srv);
        c->CSSetShader(shaders_[reversed ? 0 : 1].Get(), nullptr, 0);
        c->Dispatch(1, 1, 1);
        c->CSSetShader(shaders_[2].Get(), nullptr, 0);
        c->Dispatch((w_ + 63) / 64, (h_ + 63) / 64, 1);
        c->CSSetShader(shaders_[3].Get(), nullptr, 0);
        c->Dispatch(1, 1, 1);
        c->CSSetShader(shaders_[4].Get(), nullptr, 0);
        c->Dispatch((w_ + 7) / 8, (h_ + 7) / 8, 1);
        c->CSSetUnorderedAccessViews(0, 2, old_write, nullptr);
        srv = old_read.Get();
        c->CSSetShaderResources(0, 1, &srv);
        c->CSSetShader(shader.Get(), instances, n);
        for (auto* v : old_write) if (v) v->Release();
        for (UINT i = 0; i < n; ++i) if (instances[i]) instances[i]->Release();
        if (!waiting_[next_]) { c->CopyResource(back_[next_].Get(), numbers_.Get()); waiting_[next_] = true; next_ = (next_ + 1) % kBack; }
    }
private:
    static constexpr uint32_t kBack = 6;
    bool Make(const Programs* code)
    {
        if (numbers_view_) return true;
        for (uint32_t i = 0; i < kSteps; ++i)
            if (!shaders_[i] && FAILED(device_->CreateComputeShader(code->code[i]->GetBufferPointer(), code->code[i]->GetBufferSize(), nullptr, &shaders_[i]))) return false;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = kNumbersBytes;
        b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        const uint32_t zero[kNumbersBytes / 4]{};
        const D3D11_SUBRESOURCE_DATA start{zero, 0, 0};
        if (FAILED(device_->CreateBuffer(&b, &start, &numbers_))) return false;
        D3D11_BUFFER_DESC r{};
        r.ByteWidth = kNumbersBytes;
        r.Usage = D3D11_USAGE_STAGING;
        r.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& x : back_) if (FAILED(device_->CreateBuffer(&r, nullptr, &x))) return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = kNumbersBytes / 4;
        u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        return SUCCEEDED(device_->CreateUnorderedAccessView(numbers_.Get(), &u, &numbers_view_));
    }
    void Read(ID3D11DeviceContext* c) // whatever has arrived; never waits
    {
        for (uint32_t i = 0; i < kBack; ++i) {
            if (!waiting_[i]) continue;
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = c->Map(back_[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
            waiting_[i] = false;
            if (FAILED(hr)) continue;
            uint32_t n[kNumbersBytes / 4];
            std::memcpy(n, m.pData, sizeof n);
            c->Unmap(back_[i].Get(), 0);
            Answer("dx11", n);
        }
    }
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11Texture2D> kept_;
    Ptr<ID3D11ShaderResourceView> read_;
    Ptr<ID3D11ComputeShader> shaders_[kSteps];
    Ptr<ID3D11Buffer> numbers_, back_[kBack];
    Ptr<ID3D11UnorderedAccessView> numbers_view_;
    bool waiting_[kBack]{};
    uint32_t next_ = 0, w_ = 0, h_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

// The kept picture rests in NON_PIXEL_SHADER_RESOURCE and the numbers in UNORDERED_ACCESS. Everything runs on the game's
// queue in its order, so one kept picture serves every frame in flight. What is replaced lives on for a while.
class Pass12 {
public:
    // On the recording that is about to clear `depth` (which is therefore in DEPTH_WRITE, by the API's own rule).
    bool Keep(ID3D12Device* device, ID3D12GraphicsCommandList* l, ID3D12Resource* depth, uint32_t sub)
    {
        if (!TheCode() || !device || !depth) return false;
        const D3D12_RESOURCE_DESC d = depth->GetDesc();
        const DXGI_FORMAT f = CopyFormat(d.Format);
        if (f == DXGI_FORMAT_UNKNOWN || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1) return false;
        const uint32_t mips = (std::max<uint32_t>)(1u, d.MipLevels), mip = sub % mips;
        const uint32_t w = (std::max)(1u, uint32_t(d.Width >> mip)), h = (std::max)(1u, d.Height >> mip);
        if (device_.Get() != device) { *this = Pass12{}; device_ = device; }
        if (!kept_ || w != w_ || h != h_ || f != format_) {
            if (kept_) old_.push_back({kept_, 0});
            kept_.Reset();
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC k = d;
            k.Alignment = 0;
            k.Width = w; k.Height = h;
            k.DepthOrArraySize = k.MipLevels = 1;
            k.Format = f;
            k.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; // as MsaaResolve's copy: both planes, readable by shaders
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &k, kRead, nullptr, IID_PPV_ARGS(&kept_)))) return false;
            kept_->SetName(L"NeuralAlias world depth");
            w_ = w; h_ = h; format_ = f;
        }
        D3D12_RESOURCE_BARRIER b[2] = {Move(depth, sub, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE), Move(kept_.Get(), 0, kRead, D3D12_RESOURCE_STATE_COPY_DEST)};
        l->ResourceBarrier(2, b);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.Type = to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.pResource = depth; from.SubresourceIndex = sub;
        to.pResource = kept_.Get();
        l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        l->ResourceBarrier(2, b);
        return true;
    }
    // `depth` (R32_FLOAT) is in UNORDERED_ACCESS and stays there. `slot` (< slots) is not used by work in flight. The
    // caller puts the list's heaps, root signature and pipeline back.
    void Run(ID3D12GraphicsCommandList* l, ID3D12Resource* depth, bool reversed, uint32_t slot, uint32_t slots)
    {
        const Programs* code = TheCode();
        if (!code || !kept_ || !Make(code, slots) || slot >= slots_) return;
        const D3D12_RESOURCE_DESC d = depth->GetDesc();
        if (d.Width != w_ || d.Height != h_) return;
        if (waiting_[slot]) {
            waiting_[slot] = false;
            uint32_t* p = nullptr;
            const D3D12_RANGE range{slot * kNumbersBytes, (slot + 1) * kNumbersBytes}, none{0, 0};
            if (SUCCEEDED(back_->Map(0, &range, reinterpret_cast<void**>(&p)))) {
                uint32_t n[kNumbersBytes / 4];
                std::memcpy(n, reinterpret_cast<const uint8_t*>(p) + slot * kNumbersBytes, sizeof n);
                back_->Unmap(0, &none);
                Answer("dx12", n);
            }
        }
        for (size_t i = 0; i < old_.size();) if (++old_[i].uses > 240) { old_[i] = old_.back(); old_.pop_back(); } else ++i;
        auto cpu = heap_->GetCPUDescriptorHandleForHeapStart();
        auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(slot) * 3 * stride_;
        gpu.ptr += UINT64(slot) * 3 * stride_;
        D3D12_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = ReadFormat(format_);
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        s.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(kept_.Get(), &s, cpu);
        cpu.ptr += stride_;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_FLOAT;
        u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(depth, nullptr, &u, cpu);
        cpu.ptr += stride_;
        u = {};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = kNumbersBytes / 4;
        u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(numbers_.Get(), nullptr, &u, cpu);
        ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetComputeRootSignature(root_.Get());
        l->SetComputeRootDescriptorTable(0, gpu);
        D3D12_RESOURCE_BARRIER wait{};
        wait.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // of every resource: the numbers, and the depth just written
        const auto step = [&](uint32_t program, UINT x, UINT y) {
            l->ResourceBarrier(1, &wait);
            l->SetPipelineState(pipelines_[program].Get());
            l->Dispatch(x, y, 1);
        };
        step(reversed ? 0 : 1, 1, 1);
        step(2, (w_ + 63) / 64, (h_ + 63) / 64);
        step(3, 1, 1);
        step(4, (w_ + 7) / 8, (h_ + 7) / 8);
        auto b = Move(numbers_.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        l->ResourceBarrier(1, &b);
        l->CopyBufferRegion(back_.Get(), UINT64(slot) * kNumbersBytes, numbers_.Get(), 0, kNumbersBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        waiting_[slot] = true;
    }
private:
    static constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static D3D12_RESOURCE_BARRIER Move(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {r, sub, from, to};
        return b;
    }
    bool Make(const Programs* code, uint32_t slots)
    {
        if (made_) return true;
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1}};
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {2, ranges};
        const D3D12_ROOT_SIGNATURE_DESC rd{1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        Ptr<ID3DBlob> blob;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
            FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root_.ReleaseAndGetAddressOf()))) ||
            FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(heap_.ReleaseAndGetAddressOf())))) return false;
        for (uint32_t i = 0; i < kSteps; ++i) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC cp{};
            cp.pRootSignature = root_.Get();
            cp.CS = {code->code[i]->GetBufferPointer(), code->code[i]->GetBufferSize()};
            if (FAILED(device_->CreateComputePipelineState(&cp, IID_PPV_ARGS(pipelines_[i].ReleaseAndGetAddressOf())))) return false;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = kNumbersBytes;
        b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        b.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(numbers_.ReleaseAndGetAddressOf())))) return false;
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        b.Width = UINT64(slots) * kNumbersBytes;
        b.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(back_.ReleaseAndGetAddressOf())))) return false;
        stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        waiting_.assign(slots, false);
        slots_ = slots;
        return made_ = true;
    }
    struct Old { Ptr<ID3D12Resource> texture; uint32_t uses = 0; };
    Ptr<ID3D12Device> device_;
    Ptr<ID3D12Resource> kept_, numbers_, back_;
    Ptr<ID3D12RootSignature> root_;
    Ptr<ID3D12DescriptorHeap> heap_;
    Ptr<ID3D12PipelineState> pipelines_[kSteps];
    std::vector<Old> old_;
    std::vector<bool> waiting_;
    uint32_t w_ = 0, h_ = 0, slots_ = 0;
    UINT stride_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool made_ = false;
};

} // namespace na::world_depth
