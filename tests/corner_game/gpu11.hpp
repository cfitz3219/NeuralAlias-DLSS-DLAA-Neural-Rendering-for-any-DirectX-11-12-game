#pragma once
#include "gpu.hpp"
#include <d3d11.h>
#include <nvapi.h>
#include <wrl/client.h>

struct Gpu11 final : Gpu {
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct Tex { Ptr<ID3D11Texture2D> t; Ptr<ID3D11ShaderResourceView> srv; Ptr<ID3D11RenderTargetView> rtv; Ptr<ID3D11DepthStencilView> dsv, dsv_read; };
    struct Buf { Ptr<ID3D11Buffer> b; Ptr<ID3D11ShaderResourceView> srv; Ptr<ID3D11UnorderedAccessView> uav; };
    Ptr<ID3D11Device> dev;
    Ptr<ID3D11DeviceContext> ctx;
    std::vector<Tex> tex;
    std::vector<Buf> buf;
    std::vector<Ptr<ID3D11DeviceChild>> shaders;
    Ptr<ID3D11Buffer> constants[2];
    Ptr<ID3D11SamplerState> samplers[4];
    Ptr<ID3D11DepthStencilState> depth_on, depth_read, depth_off;
    Ptr<ID3D11BlendState> blend_on;
    Ptr<ID3D11RasterizerState> raster;
    Ptr<ID3D11Query> count, stamps[kStamps], clock;
    bool counted = false, stamped = false;

    explicit Gpu11(bool debug)
    {
        D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
        Must(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, debug ? D3D11_CREATE_DEVICE_DEBUG : 0, &want, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx), "D3D11CreateDevice");
        for (int i = 0; i < 2; ++i) {
            D3D11_BUFFER_DESC d{i ? 16u : 512u, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            Must(dev->CreateBuffer(&d, nullptr, &constants[i]), "constants");
        }
        for (int i = 0; i < 4; ++i) {
            D3D11_SAMPLER_DESC s{};
            s.Filter = i == 0 ? D3D11_FILTER_MIN_MAG_MIP_POINT : i == 3 ? D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            s.AddressU = s.AddressV = s.AddressW = i == 2 ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
            s.ComparisonFunc = i == 3 ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_NEVER;
            s.MaxLOD = D3D11_FLOAT32_MAX;
            s.MaxAnisotropy = 1;
            Must(dev->CreateSamplerState(&s, &samplers[i]), "sampler");
        }
        D3D11_DEPTH_STENCIL_DESC z{};
        z.DepthEnable = TRUE; z.DepthFunc = D3D11_COMPARISON_LESS_EQUAL; z.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dev->CreateDepthStencilState(&z, &depth_on);
        z.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dev->CreateDepthStencilState(&z, &depth_read);
        z.DepthEnable = FALSE;
        dev->CreateDepthStencilState(&z, &depth_off);
        D3D11_BLEND_DESC b{};
        b.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15};
        dev->CreateBlendState(&b, &blend_on);
        D3D11_RASTERIZER_DESC r{};
        r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.DepthClipEnable = TRUE;
        dev->CreateRasterizerState(&r, &raster);
        D3D11_QUERY_DESC q{D3D11_QUERY_OCCLUSION, 0};
        dev->CreateQuery(&q, &count);
        q.Query = D3D11_QUERY_TIMESTAMP;
        for (auto& s : stamps) dev->CreateQuery(&q, &s);
        q.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        dev->CreateQuery(&q, &clock);
    }
    const char* Name() const override { return "DX11"; }
    const char* ShaderKind() const override { return ".11"; }
    std::string Card() const override
    {
        Ptr<IDXGIDevice> g; Ptr<IDXGIAdapter> a; DXGI_ADAPTER_DESC d{};
        if (SUCCEEDED(dev.As(&g)) && SUCCEEDED(g->GetAdapter(&a))) a->GetDesc(&d);
        char s[128]; std::snprintf(s, sizeof s, "%ls", d.Description); return s;
    }
    void Make(Picture& p) override
    {
        const bool depth = p.format == DXGI_FORMAT_D32_FLOAT, content = !p.levels.empty();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = p.w; d.Height = p.h; d.ArraySize = 1; d.SampleDesc.Count = 1;
        d.MipLevels = content ? static_cast<UINT>(p.levels.size()) : 1;
        d.Format = depth ? DXGI_FORMAT_R32_TYPELESS : p.format;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (depth ? D3D11_BIND_DEPTH_STENCIL : content ? 0 : D3D11_BIND_RENDER_TARGET);
        std::vector<D3D11_SUBRESOURCE_DATA> in;
        for (size_t i = 0; i < p.levels.size(); ++i) in.push_back({p.levels[i].data(), static_cast<UINT>((p.w >> i) * 4), 0});
        Tex t;
        Must(dev->CreateTexture2D(&d, content ? in.data() : nullptr, &t.t), p.name);
        D3D11_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = depth ? DXGI_FORMAT_R32_FLOAT : p.format; s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; s.Texture2D.MipLevels = d.MipLevels;
        Must(dev->CreateShaderResourceView(t.t.Get(), &s, &t.srv), p.name);
        if (depth) {
            D3D11_DEPTH_STENCIL_VIEW_DESC v{};
            v.Format = DXGI_FORMAT_D32_FLOAT; v.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            Must(dev->CreateDepthStencilView(t.t.Get(), &v, &t.dsv), p.name);
            v.Flags = D3D11_DSV_READ_ONLY_DEPTH;
            Must(dev->CreateDepthStencilView(t.t.Get(), &v, &t.dsv_read), p.name);
        } else if (!content) Must(dev->CreateRenderTargetView(t.t.Get(), nullptr, &t.rtv), p.name);
        p.id = static_cast<int>(tex.size());
        tex.push_back(t);
    }
    void Make(Table& b) override
    {
        D3D11_BUFFER_DESC d{b.count * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4};
        Buf n;
        Must(dev->CreateBuffer(&d, nullptr, &n.b), "table");
        Must(dev->CreateShaderResourceView(n.b.Get(), nullptr, &n.srv), "table");
        Must(dev->CreateUnorderedAccessView(n.b.Get(), nullptr, &n.uav), "table");
        b.id = static_cast<int>(buf.size());
        buf.push_back(n);
    }
    int Shader(char stage, const std::vector<uint8_t>& c) override
    {
        Ptr<ID3D11DeviceChild> out;
        HRESULT hr = E_FAIL;
        if (stage == 'V') { Ptr<ID3D11VertexShader> s; hr = dev->CreateVertexShader(c.data(), c.size(), nullptr, &s); out = s; }
        else if (stage == 'P') { Ptr<ID3D11PixelShader> s; hr = dev->CreatePixelShader(c.data(), c.size(), nullptr, &s); out = s; }
        else { Ptr<ID3D11ComputeShader> s; hr = dev->CreateComputeShader(c.data(), c.size(), nullptr, &s); out = s; }
        if (FAILED(hr)) return -1;
        shaders.push_back(out);
        return static_cast<int>(shaders.size()) - 1;
    }
    void Constants(int slot, const void* data, size_t) override { ctx->UpdateSubresource(constants[slot].Get(), 0, nullptr, data, 0, 0); }
    void Clear(Picture& p, const float c[4]) override
    {
        if (tex[p.id].dsv) ctx->ClearDepthStencilView(tex[p.id].dsv.Get(), D3D11_CLEAR_DEPTH, c[0], 0);
        else ctx->ClearRenderTargetView(tex[p.id].rtv.Get(), c);
    }
    void Common()
    {
        ID3D11Buffer* c[2] = {constants[0].Get(), constants[1].Get()};
        ID3D11SamplerState* s[4] = {samplers[0].Get(), samplers[1].Get(), samplers[2].Get(), samplers[3].Get()};
        ctx->VSSetConstantBuffers(0, 2, c); ctx->PSSetConstantBuffers(0, 2, c); ctx->CSSetConstantBuffers(0, 2, c);
        ctx->PSSetSamplers(0, 4, s); ctx->CSSetSamplers(0, 4, s);
    }
    void Draw(const Drawing& d, int vs, int ps) override
    {
        Common();
        ID3D11RenderTargetView* rt[4] = {};
        for (size_t i = 0; i < d.targets.size(); ++i) rt[i] = tex[d.targets[i]->id].rtv.Get();
        ID3D11ShaderResourceView* in[8] = {};
        for (int i = 0; i < 8; ++i) if (d.reads[i]) in[i] = tex[d.reads[i]->id].srv.Get();
        if (d.table) in[7] = buf[d.table->id].srv.Get();
        ctx->OMSetRenderTargets(static_cast<UINT>(d.targets.size()), rt, d.depth ? (d.depth_write ? tex[d.depth->id].dsv : tex[d.depth->id].dsv_read).Get() : nullptr);
        ctx->OMSetDepthStencilState((d.depth ? d.depth_write ? depth_on : depth_read : depth_off).Get(), 0);
        ctx->OMSetBlendState(d.blend ? blend_on.Get() : nullptr, nullptr, ~0u);
        ctx->RSSetState(raster.Get());
        D3D11_VIEWPORT v{d.x, d.y, d.w, d.h, 0, 1};
        ctx->RSSetViewports(1, &v);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(static_cast<ID3D11VertexShader*>(shaders[vs].Get()), nullptr, 0);
        ctx->PSSetShader(ps < 0 ? nullptr : static_cast<ID3D11PixelShader*>(shaders[ps].Get()), nullptr, 0);
        ctx->PSSetShaderResources(0, 8, in);
        ctx->DrawInstanced(d.vertices, d.instances, 0, 0);
        ID3D11ShaderResourceView* none[8] = {};
        ctx->PSSetShaderResources(0, 8, none);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    void Compute(int cs, Picture* const reads[8], Table& out, uint32_t x, uint32_t y) override
    {
        Common();
        ID3D11ShaderResourceView* in[8] = {};
        for (int i = 0; i < 8; ++i) if (reads[i]) in[i] = tex[reads[i]->id].srv.Get();
        ID3D11UnorderedAccessView* u = buf[out.id].uav.Get();
        ctx->CSSetShader(static_cast<ID3D11ComputeShader*>(shaders[cs].Get()), nullptr, 0);
        ctx->CSSetShaderResources(0, 8, in);
        ctx->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        ctx->Dispatch(x, y, 1);
        ID3D11ShaderResourceView* none[8] = {}; ID3D11UnorderedAccessView* nou = nullptr;
        ctx->CSSetShaderResources(0, 8, none);
        ctx->CSSetUnorderedAccessViews(0, 1, &nou, nullptr);
    }
    void Copy(Picture& to, Picture& from) override { ctx->CopyResource(tex[to.id].t.Get(), tex[from.id].t.Get()); }
    void CountBegin() override { ctx->Begin(count.Get()); }
    void CountEnd() override { ctx->End(count.Get()); counted = true; }
    // The same NVIDIA driver calls as the program's own src/host_dx12/native11/coarse11.cpp.
    Ptr<ID3D11NvShadingRateResourceView> rate_view;
    NvAPI_Status(__cdecl* set_view)(IUnknown*, ID3D11NvShadingRateResourceView*) = nullptr;
    NvAPI_Status(__cdecl* set_rates)(IUnknown*, NV_D3D11_VIEWPORTS_SHADING_RATE_DESC*) = nullptr;
    bool rates_asked = false;
    bool Blocks(int wide, int high) override
    {
        if (!rates_asked) {
            rates_asked = true;
            const HMODULE nv = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            const auto query = nv ? reinterpret_cast<void*(__cdecl*)(unsigned int)>(GetProcAddress(nv, "nvapi_QueryInterface")) : nullptr;
            const auto init = query ? reinterpret_cast<NvAPI_Status(__cdecl*)()>(query(0x0150e828)) : nullptr;
            if (!init || init() != NVAPI_OK) return false;
            const auto create = reinterpret_cast<NvAPI_Status(__cdecl*)(ID3D11Device*, ID3D11Resource*, NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC*, ID3D11NvShadingRateResourceView**)>(query(0x99ca2dff));
            D3D11_TEXTURE2D_DESC d{};
            d.Width = d.Height = 512; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R8_UINT; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const std::vector<uint8_t> zeros(512 * 512, 0);
            const D3D11_SUBRESOURCE_DATA in{zeros.data(), 512, 0};
            Ptr<ID3D11Texture2D> t;
            if (!create || FAILED(dev->CreateTexture2D(&d, &in, &t))) return false;
            NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC v{};
            v.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER; v.Format = DXGI_FORMAT_R8_UINT; v.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
            if (create(dev.Get(), t.Get(), &v, &rate_view) != NVAPI_OK) return false;
            set_view = reinterpret_cast<decltype(set_view)>(query(0x1b0c2f83));
            set_rates = reinterpret_cast<decltype(set_rates)>(query(0x34f7938f));
        }
        if (!rate_view || !set_view || !set_rates) return false;
        NV_D3D11_VIEWPORT_SHADING_RATE_DESC one{};
        NV_D3D11_VIEWPORTS_SHADING_RATE_DESC all{};
        all.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER; all.pViewports = &one;
        if (wide == 2) {
            one.enableVariablePixelShadingRate = true;
            for (auto& r : one.shadingRateTable) r = high == 2 ? NV_PIXEL_X1_PER_2X2_RASTER_PIXELS : NV_PIXEL_X1_PER_2X1_RASTER_PIXELS;
            all.numViewports = 1;
            if (set_view(ctx.Get(), rate_view.Get()) != NVAPI_OK) return false;
        }
        return set_rates(ctx.Get(), &all) == NVAPI_OK;
    }
    void Stamp(int i) override { if (i == 0) { ctx->Begin(clock.Get()); stamped = true; } ctx->End(stamps[i].Get()); }
    template <class T> void Get(ID3D11Query* q, T& v) { while (ctx->GetData(q, &v, sizeof v, 0) == S_FALSE) Sleep(0); }
    void Finish(uint64_t& n, std::vector<double>& ms) override
    {
        if (stamped) ctx->End(clock.Get());
        ctx->Flush();
        n = 0;
        if (counted) Get(count.Get(), n);
        ms.clear();
        if (stamped) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT c{}; uint64_t t[kStamps] = {};
            Get(clock.Get(), c);
            for (int i = 0; i < kStamps; ++i) Get(stamps[i].Get(), t[i]);
            if (!c.Disjoint) for (int i = 1; i < kStamps; ++i) ms.push_back(static_cast<double>(t[i] - t[i - 1]) * 1000.0 / static_cast<double>(c.Frequency));
        }
        counted = stamped = false;
    }
    std::vector<float> Read(Picture& p) override
    {
        D3D11_TEXTURE2D_DESC d{};
        tex[p.id].t->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
        Ptr<ID3D11Texture2D> s;
        Must(dev->CreateTexture2D(&d, nullptr, &s), "read back");
        ctx->CopyResource(s.Get(), tex[p.id].t.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        Must(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m), "read back");
        std::vector<float> out(static_cast<size_t>(p.w) * p.h * 4);
        for (int y = 0; y < p.h; ++y) for (int x = 0; x < p.w; ++x)
            Unpack(p.format, static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch + static_cast<size_t>(x) * PixelBytes(p.format), &out[(static_cast<size_t>(y) * p.w + x) * 4]);
        ctx->Unmap(s.Get(), 0);
        return out;
    }
};
