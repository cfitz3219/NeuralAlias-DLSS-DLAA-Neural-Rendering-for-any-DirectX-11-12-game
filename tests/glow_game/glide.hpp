// Names, markers and badges as a strategy game places them (2026-12-29): each belongs to a place in the world, is put on whole
// units of the interface (1.5 pixels here) and drawn onto the finished picture, while the view pans and zooms and comes to rest.
// A row of pieces that belong to the screen stands above them. All of it is a function of the picture number, so the true place
// of every piece is known; its drawn place is measured as the middle of its light, on black.
// Words: glide=1 the place is in the matrix, glide=2 it is in the vertices; glideunit=1.5; glideown: every fourth piece also wanders by itself.
#pragma once
int g_glide = 0; float g_glideunit = 1.5f; bool g_glideown = false;
namespace gld {
constexpr UINT64 kAt = 1500; constexpr int kN = 520, kFast = 100, kStop = 400; constexpr float PX0 = 200, PY0 = 250, PX1 = 1400, PY1 = 650, PWD = 60, PHT = 24, CX = 800, CY = 450;
struct Spot { float x, y; int kind; }; // kind 0 pinned, 1 on the screen, 2 wanders by itself
inline int N(UINT64 frame) { return frame < kAt ? 0 : int(std::min<UINT64>(frame - kAt, kN)); }
struct View { double x = 0, y = 0, zoom = 1; };
inline const View& At(int n)
{
    static std::vector<View> v; if (v.empty()) { v.resize(kN + 1); for (int i = 1; i <= kN; ++i) { v[i] = v[i - 1]; if (i > kStop) continue; const double s = i < kFast ? 1 : std::exp(-(i - kFast) / 40.); v[i].x += 5.3 * s; v[i].y += 2.1 * s; v[i].zoom += .0022 * s; } } return v[n];
}
inline std::vector<Spot> True(int n)
{
    static std::vector<Spot> world; if (world.empty()) for (int j = 0; j < 26; ++j) for (int i = 0; i < 16; ++i) { const uint32_t h = rib::Hash(uint32_t(j * 91 + i * 17 + 5)); world.push_back({float(i * 150 + 40 + int(h % 50)) + float(h % 97) / 97, float(j * 50 + 120 + int(h / 64 % 14)) + float(h % 89) / 89, g_glideown && h % 4 == 0 ? 2 : 0}); }
    std::vector<Spot> o; for (int i = 0; i < 6; ++i) o.push_back({PX0 + 40 + i * 190.f, PY0 + 9, 1}); const View& v = At(n);
    int k = 0; for (const auto& w : world) { ++k; Spot s{float(CX + (w.x - v.x - CX) * v.zoom), float(CY + (w.y - v.y - CY) * v.zoom), w.kind}; if (s.kind == 2) { s.x += 9 * float(std::sin(n * .11 + k)); s.y += 5 * float(std::cos(n * .07 + 2 * k)); }
        // left out where a part would leave the black, and always put into the same place of the list
        const bool in = s.x > PX0 + 6 && s.x + PWD < PX1 - 6 && s.y > PY0 + 45 && s.y + PHT < PY1 - 6; o.push_back(in ? s : Spot{-1000, 0, s.kind}); }
    return o;
}
inline Spot Snap(Spot s) { s.x = std::floor(s.x / g_glideunit + .5f) * g_glideunit; s.y = std::floor(s.y / g_glideunit + .5f) * g_glideunit; return s; }
struct Put { float m[16]; float look[4]; Vtx v[4]; };
// One rectangle at x, y: its size sits in the vertices, its place in the matrix or, with glide=2, in the vertices as well.
inline Put Make(float x, float y, float w, float h, float white)
{
    Put p{}; const bool vs = g_glide == 2; const float ox = vs ? 0 : x, oy = vs ? 0 : y, ax = vs ? x : 0, ay = vs ? y : 0;
    const float m[16]{2.f / W, 0, 0, 2 * ox / W - 1, 0, -2.f / H, 0, 1 - 2 * oy / H, 0, 0, 1, 0, 0, 0, 0, 1}; memcpy(p.m, m, 64); p.look[0] = white; p.look[1] = w; p.look[2] = h;
    for (int i = 0; i < 4; ++i) { const float u = float(i & 1), t = float(i >> 1); p.v[i] = {XMFLOAT3(ax + u * w, ay + t * h, 0), {u, t, 0}}; } return p;
}
inline std::vector<Put> Frame(UINT64 frame) { std::vector<Put> o{Make(PX0, PY0, PX1 - PX0, PY1 - PY0, 0)}; for (const auto& s : True(N(frame))) if (s.x > -900) { const Spot a = s.kind == 1 ? s : Snap(s); o.push_back(Make(a.x, a.y, PWD, PHT, 1)); } return o; }
const char* kSrc = R"(cbuffer G:register(b3){ row_major float4x4 m; float4 look; }; struct O{ float4 p:SV_Position; float2 u:TEXCOORD0; };
O vs(float3 p:POSITION,float3 n:NORMAL){ O o; o.p=mul(m,float4(p,1)); o.u=n.xy; return o; }
float4 ps(O i):SV_Target{ if(look.x==0) return float4(0,0,0,1); float2 q=i.u*look.yz, d=min(q,look.yz-q); float2 a=saturate(d-1); return float4(1,1,1,a.x*a.y); })"; // clear for a pixel at its edge, as the letters in a texture are
struct Meter {
    std::vector<Spot> last_true, last_seen; double jump[3]{}, game[3]{}; int count[3]{}; float hud = 0, rest = 0, away = 0, own = 0; std::vector<Spot> last_snap; std::string csv;
    void Read(const uint8_t* p, UINT pitch, UINT64 frame)
    {
        if (frame < kAt || frame >= kAt + kN) return; const int n = N(frame); auto t = True(n); std::vector<Spot> seen(t.size(), {-1000, 0, 0}), snap(t);
        for (size_t i = 0; i < t.size(); ++i) { if (t[i].x < -900) continue; snap[i] = t[i].kind == 1 ? t[i] : Snap(t[i]); double sum = 0, sx = 0, sy = 0; for (int y = int(t[i].y) - 4; y < int(t[i].y + PHT) + 5; ++y) for (int x = int(t[i].x) - 4; x < int(t[i].x + PWD) + 5; ++x) { const double g = p[size_t(y) * pitch + size_t(x) * 4 + 1]; sum += g; sx += g * (x + .5); sy += g * (y + .5); } if (sum > 1000) seen[i] = {float(sx / sum - PWD / 2), float(sy / sum - PHT / 2), t[i].kind}; }
        const int part = n < kFast ? 0 : n < kStop ? 1 : 2; if (!last_true.empty()) for (size_t i = 0; i < t.size(); ++i) { if (seen[i].x < -900 || last_seen[i].x < -900) continue; const auto off = [&](const std::vector<Spot>& a, const std::vector<Spot>& b) { return std::hypot((a[i].x - b[i].x) - (t[i].x - last_true[i].x), (a[i].y - b[i].y) - (t[i].y - last_true[i].y)); };
            const float d = std::hypot(seen[i].x - snap[i].x, seen[i].y - snap[i].y); if (t[i].kind == 1) { hud = std::max(hud, d); continue; } if (t[i].kind == 2) { own = std::max(own, d); continue; } if (n < 3) continue;
            jump[part] += off(seen, last_seen); game[part] += off(snap, last_snap); ++count[part]; away = std::max(away, float(std::hypot(seen[i].x - t[i].x, seen[i].y - t[i].y))); if (n > kStop + 60) rest = std::max(rest, d); }
        if (n >= 100 && n < 480) for (size_t i = 100; i < t.size(); ++i) if (t[i].x > 700 && t[i].kind == 0) { static size_t one = 0; if (!one) one = i; if (i != one) continue; char b[160]; sprintf_s(b, "%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n", n, t[i].x, t[i].y, snap[i].x, snap[i].y, seen[i].x, seen[i].y); csv += b; }
        if (n == 260 || n == 470) SaveJpg(n == 260 ? "glide-moving.jpg" : "glide-resting.jpg", p + size_t(PY0) * pitch + size_t(PX0) * 4, int(PX1 - PX0), int(PY1 - PY0), pitch, true, .9f, true);
        last_true.swap(t); last_seen.swap(seen); last_snap.swap(snap);
    }
    void Print()
    {
        const char* part[3]{"moving", "slowing", "resting"}; for (int k = 0; k < 3; ++k) printf("GLIDE %s pieces=%d jump_px drawn=%.3f game_asks=%.3f\n", part[k], count[k], count[k] ? jump[k] / count[k] : 0., count[k] ? game[k] / count[k] : 0.);
        printf("GLIDE farthest_from_true=%.2f at_rest_from_game_place=%.3f screen_pieces_moved=%.3f own_way_moved=%.3f unit=%.2f\n", away, rest, hud, own, g_glideunit); if (FILE* f = nullptr; !fopen_s(&f, "glide-track.csv", "w")) { fputs("n,true_x,true_y,game_x,game_y,drawn_x,drawn_y\n", f); fputs(csv.c_str(), f); fclose(f); }
    }
};
Meter g_read;
struct Draw11 {
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11InputLayout> il; ComPtr<ID3D11Buffer> cb, vb, fixed; ComPtr<ID3D11BlendState> over; ComPtr<ID3D11DepthStencilState> off; ComPtr<ID3D11RasterizerState> rs;
    void Draw(ID3D11DeviceContext* c, UINT64 frame)
    {
        if (!vs) { ComPtr<ID3D11Device> d; c->GetDevice(&d); auto b = C(kSrc, "vs", "vs_5_0"); CK(d->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs)); const D3D11_INPUT_ELEMENT_DESC e[]{{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}}; CK(d->CreateInputLayout(e, 2, b->GetBufferPointer(), b->GetBufferSize(), &il)); b = C(kSrc, "ps", "ps_5_0"); CK(d->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps));
            D3D11_BUFFER_DESC bd{80, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0}; CK(d->CreateBuffer(&bd, nullptr, &cb)); bd.ByteWidth = 4 * sizeof(Vtx); bd.BindFlags = D3D11_BIND_VERTEX_BUFFER; CK(d->CreateBuffer(&bd, nullptr, &vb));
            D3D11_BLEND_DESC bl{}; bl.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15}; CK(d->CreateBlendState(&bl, &over)); D3D11_DEPTH_STENCIL_DESC z{}; CK(d->CreateDepthStencilState(&z, &off)); const D3D11_RASTERIZER_DESC r{D3D11_FILL_SOLID, D3D11_CULL_NONE}; CK(d->CreateRasterizerState(&r, &rs)); }
        const D3D11_VIEWPORT v{0, 0, float(W), float(H), 0, 1}; c->RSSetViewports(1, &v); c->RSSetState(rs.Get()); c->OMSetDepthStencilState(off.Get(), 0); c->OMSetBlendState(over.Get(), nullptr, ~0u); c->IASetInputLayout(il.Get()); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); c->VSSetShader(vs.Get(), nullptr, 0); c->PSSetShader(ps.Get(), nullptr, 0); c->VSSetConstantBuffers(3, 1, cb.GetAddressOf()); c->PSSetConstantBuffers(3, 1, cb.GetAddressOf()); const UINT st = sizeof(Vtx), zero = 0; c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &st, &zero);
        for (const auto& p : Frame(frame)) { D3D11_MAPPED_SUBRESOURCE m; CK(c->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); memcpy(m.pData, p.m, 80); c->Unmap(cb.Get(), 0); CK(c->Map(vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); memcpy(m.pData, p.v, sizeof p.v); c->Unmap(vb.Get(), 0); c->Draw(4, 0); }
        c->OMSetBlendState(nullptr, nullptr, ~0u); c->IASetInputLayout(nullptr); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
};
inline Draw11 g_draw;
struct Draw12 {
    ComPtr<ID3D12RootSignature> root; ComPtr<ID3D12PipelineState> pso; ComPtr<ID3D12Resource> up; uint8_t* map = nullptr; static constexpr UINT MAX = 512, STEP = 512;
    void Draw(ID3D12GraphicsCommandList* l, UINT64 frame)
    {
        if (!pso) { ComPtr<ID3D12Device> d; CK(l->GetDevice(IID_PPV_ARGS(&d))); D3D12_ROOT_PARAMETER rp{}; rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp.Descriptor.ShaderRegister = 3; const D3D12_ROOT_SIGNATURE_DESC rd{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}; ComPtr<ID3DBlob> sb, eb; CK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sb, &eb)); CK(d->CreateRootSignature(0, sb->GetBufferPointer(), sb->GetBufferSize(), IID_PPV_ARGS(&root)));
            auto a = C(kSrc, "vs", "vs_5_0"), b = C(kSrc, "ps", "ps_5_0"); const D3D12_INPUT_ELEMENT_DESC e[]{{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
            D3D12_GRAPHICS_PIPELINE_STATE_DESC g{}; g.pRootSignature = root.Get(); g.VS = {a->GetBufferPointer(), a->GetBufferSize()}; g.PS = {b->GetBufferPointer(), b->GetBufferSize()}; g.InputLayout = {e, 2}; auto& t = g.BlendState.RenderTarget[0]; t.BlendEnable = TRUE; t.SrcBlend = D3D12_BLEND_SRC_ALPHA; t.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; t.BlendOp = t.BlendOpAlpha = D3D12_BLEND_OP_ADD; t.SrcBlendAlpha = D3D12_BLEND_ONE; t.DestBlendAlpha = D3D12_BLEND_ZERO; t.RenderTargetWriteMask = 15;
            g.SampleMask = ~0u; g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; g.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; g.NumRenderTargets = 1; g.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; g.SampleDesc.Count = 1; CK(d->CreateGraphicsPipelineState(&g, IID_PPV_ARGS(&pso)));
            up = rib::Draw12::Res(d.Get(), D3D12_HEAP_TYPE_UPLOAD, rib::Draw12::Buf(UINT64(4) * MAX * STEP), D3D12_RESOURCE_STATE_GENERIC_READ); CK(up->Map(0, nullptr, (void**)&map)); }
        l->SetGraphicsRootSignature(root.Get()); l->SetPipelineState(pso.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); UINT k = 0; const UINT64 from = (frame % 4) * MAX * STEP;
        for (const auto& p : Frame(frame)) { if (k >= MAX) break; const UINT64 at = from + UINT64(k++) * STEP; memcpy(map + at, p.m, 80); memcpy(map + at + 256, p.v, sizeof p.v); const auto va = up->GetGPUVirtualAddress() + at; const D3D12_VERTEX_BUFFER_VIEW v{va + 256, sizeof p.v, sizeof(Vtx)}; l->SetGraphicsRootConstantBufferView(0, va); l->IASetVertexBuffers(0, 1, &v); l->DrawInstanced(4, 1, 0, 0); }
    }
};
inline Draw12 g_draw12;
} // namespace gld
