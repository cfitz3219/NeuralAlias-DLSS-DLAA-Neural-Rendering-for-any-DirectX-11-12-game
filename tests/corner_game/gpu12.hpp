#pragma once
#include "gpu.hpp"
#include <cstring>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <map>
#include <wrl/client.h>

struct Gpu12 final : Gpu {
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct Tex { Ptr<ID3D12Resource> r; D3D12_RESOURCE_STATES state; D3D12_CPU_DESCRIPTOR_HANDLE view{}, view_read{}; bool depth = false; };
    struct Code { char stage; std::vector<uint8_t> bytes; };
    Ptr<ID3D12Device> dev;
    Ptr<ID3D12CommandQueue> queue;
    Ptr<ID3D12CommandAllocator> alloc;
    Ptr<ID3D12GraphicsCommandList> list;
    Ptr<ID3D12RootSignature> root;
    Ptr<ID3D12DescriptorHeap> heap, rtvs, dsvs;
    Ptr<ID3D12QueryHeap> counts, stamps;
    Ptr<ID3D12Resource> upload, results;
    Ptr<ID3D12Fence> fence;
    std::vector<Ptr<ID3D12Resource>> later; // kept until the picture is done
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::vector<Tex> tex;
    std::vector<Tex> buf;
    std::vector<uint32_t> buf_count;
    std::vector<Code> shaders;
    std::map<std::string, Ptr<ID3D12PipelineState>> pipelines;
    uint64_t fence_value = 0;
    uint8_t* mapped = nullptr;
    size_t used = 0;
    uint32_t slot = 0, rtv_count = 0, dsv_count = 0, view_size = 0, rtv_size = 0, dsv_size = 0;
    D3D12_GPU_VIRTUAL_ADDRESS constants[2] = {};
    bool old_shaders, counted = false, stamped = false;
    double pipeline_ms = 0;
    static constexpr size_t kUpload = 4u << 20;
    static constexpr uint32_t kViews = 60000;

    D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE t) { return {t, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1}; }
    D3D12_RESOURCE_DESC Bytes(uint64_t n, D3D12_RESOURCE_FLAGS f = D3D12_RESOURCE_FLAG_NONE)
    {
        return {D3D12_RESOURCE_DIMENSION_BUFFER, 0, n, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, f};
    }
    Ptr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE t, uint64_t n, D3D12_RESOURCE_STATES s, D3D12_RESOURCE_FLAGS f = D3D12_RESOURCE_FLAG_NONE)
    {
        const auto h = Heap(t); const auto d = Bytes(n, f);
        Ptr<ID3D12Resource> r;
        Must(dev->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, s, nullptr, IID_PPV_ARGS(&r)), "buffer");
        return r;
    }
    Gpu12(bool debug, bool old_form) : old_shaders(old_form)
    {
        if (debug) { Ptr<ID3D12Debug> d; if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) d->EnableDebugLayer(); else std::printf("no debug layer here\n"); }
        Must(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC q{};
        Must(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue");
        Must(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "allocator");
        Must(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)), "list");
        Must(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        const auto views = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n, Ptr<ID3D12DescriptorHeap>& h) {
            D3D12_DESCRIPTOR_HEAP_DESC d{t, n, t == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            Must(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)), "views");
            return dev->GetDescriptorHandleIncrementSize(t);
        };
        view_size = views(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews, heap);
        rtv_size = views(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 256, rtvs);
        dsv_size = views(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 64, dsvs);
        D3D12_QUERY_HEAP_DESC h{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1, 0};
        Must(dev->CreateQueryHeap(&h, IID_PPV_ARGS(&counts)), "counts");
        h = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kStamps, 0};
        Must(dev->CreateQueryHeap(&h, IID_PPV_ARGS(&stamps)), "stamps");
        upload = Buffer(D3D12_HEAP_TYPE_UPLOAD, kUpload, D3D12_RESOURCE_STATE_GENERIC_READ);
        upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        results = Buffer(D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 8, 0, 0, 0}, uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER p[4]{};
        for (UINT i = 0; i < 2; ++i) { p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[i].Descriptor.ShaderRegister = i; }
        p[2].ParameterType = p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable = {1, &srv};
        p[3].DescriptorTable = {1, &uav};
        D3D12_STATIC_SAMPLER_DESC s[4]{};
        for (UINT i = 0; i < 4; ++i) {
            s[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT : i == 3 ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            s[i].AddressU = s[i].AddressV = s[i].AddressW = i == 2 ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            s[i].ComparisonFunc = i == 3 ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_NEVER;
            s[i].MaxLOD = D3D12_FLOAT32_MAX;
            s[i].MaxAnisotropy = 1;
            s[i].ShaderRegister = i;
        }
        D3D12_ROOT_SIGNATURE_DESC d{4, p, 4, s, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Ptr<ID3DBlob> blob, error;
        Must(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error), "root signature");
        Must(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "root signature");
    }
    const char* Name() const override { return old_shaders ? "DX12 with older shaders (5.1)" : "DX12"; }
    const char* ShaderKind() const override { return old_shaders ? ".12old" : ".12"; }
    std::string Card() const override
    {
        Ptr<IDXGIFactory4> f; Ptr<IDXGIAdapter> a; DXGI_ADAPTER_DESC d{};
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumAdapterByLuid(dev->GetAdapterLuid(), IID_PPV_ARGS(&a)))) a->GetDesc(&d);
        char s[128]; std::snprintf(s, sizeof s, "%ls", d.Description); return s;
    }
    void Go(Tex& t, D3D12_RESOURCE_STATES to)
    {
        if (t.state == to) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {t.r.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t.state, to};
        list->ResourceBarrier(1, &b);
        t.state = to;
    }
    void Submit()
    {
        Must(list->Close(), "the command list");
        ID3D12CommandList* l = list.Get();
        queue->ExecuteCommandLists(1, &l);
        queue->Signal(fence.Get(), ++fence_value);
        fence->SetEventOnCompletion(fence_value, event);
        WaitForSingleObject(event, INFINITE);
        Must(dev->GetDeviceRemovedReason(), "the card was lost");
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        later.clear();
        used = 0;
        slot = 0;
    }
    void Make(Picture& p) override
    {
        const bool depth = p.format == DXGI_FORMAT_D32_FLOAT, content = !p.levels.empty();
        D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, static_cast<UINT64>(p.w), static_cast<UINT>(p.h), 1, static_cast<UINT16>(content ? p.levels.size() : 1),
            depth ? DXGI_FORMAT_R32_TYPELESS : p.format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
            depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : content ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        const auto h = Heap(D3D12_HEAP_TYPE_DEFAULT);
        Tex t;
        t.depth = depth;
        t.state = content ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
        Must(dev->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, t.state, nullptr, IID_PPV_ARGS(&t.r)), p.name);
        if (depth) {
            D3D12_DEPTH_STENCIL_VIEW_DESC v{};
            v.Format = DXGI_FORMAT_D32_FLOAT; v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            t.view = dsvs->GetCPUDescriptorHandleForHeapStart(); t.view.ptr += size_t{dsv_count++} * dsv_size;
            dev->CreateDepthStencilView(t.r.Get(), &v, t.view);
            v.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
            t.view_read = dsvs->GetCPUDescriptorHandleForHeapStart(); t.view_read.ptr += size_t{dsv_count++} * dsv_size;
            dev->CreateDepthStencilView(t.r.Get(), &v, t.view_read);
        } else if (!content) {
            t.view = rtvs->GetCPUDescriptorHandleForHeapStart(); t.view.ptr += size_t{rtv_count++} * rtv_size;
            dev->CreateRenderTargetView(t.r.Get(), nullptr, t.view);
        }
        for (UINT i = 0; i < p.levels.size(); ++i) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT f{}; UINT64 total = 0;
            dev->GetCopyableFootprints(&d, i, 1, 0, &f, nullptr, nullptr, &total);
            auto u = Buffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
            uint8_t* m = nullptr; u->Map(0, nullptr, reinterpret_cast<void**>(&m));
            const int w = p.w >> i, hh = p.h >> i;
            for (int y = 0; y < hh; ++y) std::memcpy(m + static_cast<size_t>(y) * f.Footprint.RowPitch, &p.levels[i][static_cast<size_t>(y) * w], static_cast<size_t>(w) * 4);
            u->Unmap(0, nullptr);
            D3D12_TEXTURE_COPY_LOCATION to{t.r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, from{u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            to.SubresourceIndex = i; from.PlacedFootprint = f;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            later.push_back(u);
        }
        p.id = static_cast<int>(tex.size());
        tex.push_back(t);
    }
    void Make(Table& b) override
    {
        Tex t;
        t.state = D3D12_RESOURCE_STATE_COMMON;
        t.r = Buffer(D3D12_HEAP_TYPE_DEFAULT, b.count * 4, t.state, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        b.id = static_cast<int>(buf.size());
        buf.push_back(t);
        buf_count.push_back(b.count);
    }
    int Shader(char stage, const std::vector<uint8_t>& c) override { shaders.push_back({stage, c}); return static_cast<int>(shaders.size()) - 1; }
    void Constants(int s, const void* data, size_t bytes) override
    {
        if (used + 512 > kUpload) Stop("the constants ran out");
        std::memcpy(mapped + used, data, bytes);
        constants[s] = upload->GetGPUVirtualAddress() + used;
        used += (bytes + 255) & ~size_t{255};
    }
    void Clear(Picture& p, const float c[4]) override
    {
        Tex& t = tex[p.id];
        if (t.depth) { Go(t, D3D12_RESOURCE_STATE_DEPTH_WRITE); list->ClearDepthStencilView(t.view, D3D12_CLEAR_FLAG_DEPTH, c[0], 0, 0, nullptr); }
        else { Go(t, D3D12_RESOURCE_STATE_RENDER_TARGET); list->ClearRenderTargetView(t.view, c, 0, nullptr); }
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Views(Picture* const reads[8], const Table* table, const Table* out)
    {
        if (slot + 9 > kViews) Stop("the views ran out");
        D3D12_CPU_DESCRIPTOR_HANDLE c = heap->GetCPUDescriptorHandleForHeapStart(); c.ptr += size_t{slot} * view_size;
        D3D12_GPU_DESCRIPTOR_HANDLE g = heap->GetGPUDescriptorHandleForHeapStart(); g.ptr += UINT64{slot} * view_size;
        slot += 9;
        for (int i = 0; i < 9; ++i, c.ptr += view_size) {
            if (i == 8) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
                u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; u.Format = out ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_UINT;
                if (out) { u.Buffer.NumElements = buf_count[out->id]; u.Buffer.StructureByteStride = 4; } else u.Buffer.NumElements = 1;
                dev->CreateUnorderedAccessView(out ? buf[out->id].r.Get() : nullptr, nullptr, &u, c);
                continue;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (i == 7 && table) {
                s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; s.Buffer.NumElements = buf_count[table->id]; s.Buffer.StructureByteStride = 4;
                dev->CreateShaderResourceView(buf[table->id].r.Get(), &s, c);
                continue;
            }
            const Tex* t = reads[i] ? &tex[reads[i]->id] : nullptr;
            s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            s.Format = !t ? DXGI_FORMAT_R8G8B8A8_UNORM : t->depth ? DXGI_FORMAT_R32_FLOAT : t->r->GetDesc().Format;
            s.Texture2D.MipLevels = ~0u;
            dev->CreateShaderResourceView(t ? t->r.Get() : nullptr, &s, c);
        }
        return g;
    }
    ID3D12PipelineState* Pipeline(const std::string& key, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* g, const D3D12_COMPUTE_PIPELINE_STATE_DESC* c)
    {
        auto& p = pipelines[key];
        if (!p) {
            LARGE_INTEGER a, b, f; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
            const HRESULT hr = g ? dev->CreateGraphicsPipelineState(g, IID_PPV_ARGS(&p)) : dev->CreateComputePipelineState(c, IID_PPV_ARGS(&p));
            Must(hr, ("the card's driver refused a pipeline: " + key).c_str());
            QueryPerformanceCounter(&b);
            pipeline_ms += static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
        }
        return p.Get();
    }
    void Common(bool compute, D3D12_GPU_DESCRIPTOR_HANDLE views)
    {
        ID3D12DescriptorHeap* h = heap.Get();
        list->SetDescriptorHeaps(1, &h);
        D3D12_GPU_DESCRIPTOR_HANDLE out = views; out.ptr += UINT64{8} * view_size;
        if (compute) {
            list->SetComputeRootSignature(root.Get());
            for (UINT i = 0; i < 2; ++i) if (constants[i]) list->SetComputeRootConstantBufferView(i, constants[i]);
            list->SetComputeRootDescriptorTable(2, views); list->SetComputeRootDescriptorTable(3, out);
        } else {
            list->SetGraphicsRootSignature(root.Get());
            for (UINT i = 0; i < 2; ++i) if (constants[i]) list->SetGraphicsRootConstantBufferView(i, constants[i]);
            list->SetGraphicsRootDescriptorTable(2, views); list->SetGraphicsRootDescriptorTable(3, out);
        }
    }
    static constexpr D3D12_RESOURCE_STATES kRead = static_cast<D3D12_RESOURCE_STATES>(0x40 | 0x80); // read by pixel and by other shaders
    void Draw(const Drawing& d, int vs, int ps) override
    {
        for (int i = 0; i < 8; ++i) if (d.reads[i]) Go(tex[d.reads[i]->id], d.reads[i] == d.depth ? static_cast<D3D12_RESOURCE_STATES>(kRead | D3D12_RESOURCE_STATE_DEPTH_READ) : kRead);
        if (d.table) Go(buf[d.table->id], kRead);
        D3D12_CPU_DESCRIPTOR_HANDLE rt[4] = {}, z{};
        for (size_t i = 0; i < d.targets.size(); ++i) { Go(tex[d.targets[i]->id], D3D12_RESOURCE_STATE_RENDER_TARGET); rt[i] = tex[d.targets[i]->id].view; }
        if (d.depth) {
            Tex& t = tex[d.depth->id];
            if (d.depth_write) Go(t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            else if (!(t.state & D3D12_RESOURCE_STATE_DEPTH_READ)) Go(t, static_cast<D3D12_RESOURCE_STATES>(kRead | D3D12_RESOURCE_STATE_DEPTH_READ));
            z = d.depth_write ? t.view : t.view_read;
        }
        std::string key = std::to_string(vs) + "/" + std::to_string(ps) + (d.depth ? d.depth_write ? "/w" : "/r" : "/-") + (d.blend ? "b" : "-");
        for (const Picture* p : d.targets) key += "," + std::to_string(static_cast<int>(p->format));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC g{};
        g.pRootSignature = root.Get();
        g.VS = {shaders[vs].bytes.data(), shaders[vs].bytes.size()};
        if (ps >= 0) g.PS = {shaders[ps].bytes.data(), shaders[ps].bytes.size()};
        for (auto& b : g.BlendState.RenderTarget) b = {d.blend, FALSE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, 15};
        g.SampleMask = ~0u;
        g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; g.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; g.RasterizerState.DepthClipEnable = TRUE;
        g.DepthStencilState.DepthEnable = d.depth != nullptr;
        g.DepthStencilState.DepthWriteMask = d.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        g.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        g.NumRenderTargets = static_cast<UINT>(d.targets.size());
        for (size_t i = 0; i < d.targets.size(); ++i) g.RTVFormats[i] = d.targets[i]->format;
        g.DSVFormat = d.depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
        g.SampleDesc.Count = 1;
        list->SetPipelineState(Pipeline(key, &g, nullptr));
        Common(false, Views(d.reads, d.table, nullptr));
        list->OMSetRenderTargets(static_cast<UINT>(d.targets.size()), d.targets.empty() ? nullptr : rt, FALSE, d.depth ? &z : nullptr);
        const D3D12_VIEWPORT v{d.x, d.y, d.w, d.h, 0, 1};
        const D3D12_RECT r{0, 0, 16384, 16384};
        list->RSSetViewports(1, &v); list->RSSetScissorRects(1, &r);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(d.vertices, d.instances, 0, 0);
    }
    void Compute(int cs, Picture* const reads[8], Table& out, uint32_t x, uint32_t y) override
    {
        for (int i = 0; i < 8; ++i) if (reads[i]) Go(tex[reads[i]->id], kRead);
        Go(buf[out.id], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_COMPUTE_PIPELINE_STATE_DESC c{};
        c.pRootSignature = root.Get();
        c.CS = {shaders[cs].bytes.data(), shaders[cs].bytes.size()};
        list->SetPipelineState(Pipeline("c" + std::to_string(cs), nullptr, &c));
        Common(true, Views(reads, nullptr, &out));
        list->Dispatch(x, y, 1);
    }
    void Copy(Picture& to, Picture& from) override
    {
        Go(tex[from.id], D3D12_RESOURCE_STATE_COPY_SOURCE); Go(tex[to.id], D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(tex[to.id].r.Get(), tex[from.id].r.Get());
    }
    void CountBegin() override { list->BeginQuery(counts.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0); }
    void CountEnd() override { list->EndQuery(counts.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0); counted = true; }
    bool Blocks(int wide, int high) override
    {
        Ptr<ID3D12GraphicsCommandList5> l;
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o{};
        if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o, sizeof o)) || o.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED || FAILED(list.As(&l))) return false;
        l->RSSetShadingRate(wide == 2 ? high == 2 ? D3D12_SHADING_RATE_2X2 : D3D12_SHADING_RATE_2X1 : D3D12_SHADING_RATE_1X1, nullptr);
        return true;
    }
    void Stamp(int i) override { list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(i)); stamped = true; }
    void Finish(uint64_t& n, std::vector<double>& ms) override
    {
        if (counted) list->ResolveQueryData(counts.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, results.Get(), 0);
        if (stamped) list->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, kStamps, results.Get(), 8);
        Submit();
        uint64_t* r = nullptr; UINT64 f = 1;
        results->Map(0, nullptr, reinterpret_cast<void**>(&r));
        queue->GetTimestampFrequency(&f);
        n = counted ? r[0] : 0;
        ms.clear();
        if (stamped) for (int i = 1; i < kStamps; ++i) ms.push_back(static_cast<double>(r[1 + i] - r[i]) * 1000.0 / static_cast<double>(f));
        results->Unmap(0, nullptr);
        counted = stamped = false;
    }
    std::vector<float> Read(Picture& p) override
    {
        auto d = tex[p.id].r->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT f{}; UINT64 total = 0;
        dev->GetCopyableFootprints(&d, 0, 1, 0, &f, nullptr, nullptr, &total);
        auto b = Buffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
        Go(tex[p.id], D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{tex[p.id].r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, to{b.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        to.PlacedFootprint = f;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        Submit();
        const uint8_t* m = nullptr;
        b->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&m)));
        std::vector<float> out(static_cast<size_t>(p.w) * p.h * 4);
        for (int y = 0; y < p.h; ++y) for (int x = 0; x < p.w; ++x)
            Unpack(p.format, m + static_cast<size_t>(y) * f.Footprint.RowPitch + static_cast<size_t>(x) * PixelBytes(p.format), &out[(static_cast<size_t>(y) * p.w + x) * 4]);
        b->Unmap(0, nullptr);
        return out;
    }
};
