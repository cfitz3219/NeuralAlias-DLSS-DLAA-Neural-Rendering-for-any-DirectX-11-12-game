#pragma once
// One camera, uploaded in more than one place (DX11). A game may write its view-projection twice: in a small block of 16
// constants (vertex slot 0, offset 0) and inside a larger one of 80 (vertex slot 2, offset 160), and put them in another buffer
// object as pictures go by.
//   camera2=turns  both copies, both in another buffer on every picture; most draws read the larger one. On every third picture
//                  the light's numbers (slot 3) stand in the buffer that holds the camera on the next one. A list of last
//                  picture's buffers then holds the camera on one picture of three: found by looking everywhere, found, lost.
//   camera2=thirds both copies, the smaller one in another buffer on every third picture only: found twice in the same buffer, lost.
//   camera2=swap   the small block only, in two buffers that change places on every picture: one holds the camera (slot 0), the
//                  other the light's numbers (slot 3). A list of last picture's buffers always holds the camera, but it is never
//                  in the buffer it was in before.
//   camera2=one    the small block only, always in the same buffer: the ordinary case, to compare with.
//   withinverse    the inverse stands beside the matrix in both blocks (without it: the matrix alone).
//   secondview     a smaller picture of the same shape is drawn first, through another lens from another place (a mirror).
//   turnat=<n>     the view stands still until picture n and turns slowly from there.
//   jumpat=<n>     from picture n on the camera stands somewhere else and looks another way: one real cut.
// Sixty thin upright rods stand in the front rows: they are what breaks when a still view is told that it moves.
namespace cam2 {
enum class Kind { Off, Turns, Thirds, Swap, One };
inline Kind g_kind = Kind::Off;
inline UINT64 g_turn_at = 0, g_jump_at = 0;
inline bool g_inverse = false, g_second = false;

inline bool Word(const std::string& a)
{
    if (a == "camera2=turns") g_kind = Kind::Turns;
    else if (a == "camera2=thirds") g_kind = Kind::Thirds;
    else if (a == "camera2=swap") g_kind = Kind::Swap;
    else if (a == "camera2=one") g_kind = Kind::One;
    else if (a == "withinverse") g_inverse = true;
    else if (a == "secondview") g_second = true;
    else if (a.rfind("turnat=", 0) == 0) g_turn_at = strtoull(a.c_str() + 7, nullptr, 10);
    else if (a.rfind("jumpat=", 0) == 0) g_jump_at = strtoull(a.c_str() + 7, nullptr, 10);
    else return false;
    return true;
}
inline bool On() { return g_kind != Kind::Off; }
inline bool Both() { return g_kind == Kind::Turns || g_kind == Kind::Thirds; }

// The picture's camera: standing still, turning from g_turn_at, somewhere else from g_jump_at.
inline FrameCB View(UINT64 frame, double t)
{
    if (!On()) return Camera(t);
    FrameCB f = Camera(!g_turn_at ? t : frame < g_turn_at ? 0.0 : double(frame - g_turn_at) / 120.0);
    if (g_jump_at && frame >= g_jump_at) {
        const XMMATRIX view = XMLoadFloat4x4(&f.view) * XMMatrixRotationY(1.2f) * XMMatrixTranslation(4, -0.5f, 0);
        XMStoreFloat4x4(&f.view, view);
        XMStoreFloat4x4(&f.viewproj, view * XMLoadFloat4x4(&f.proj));
        XMStoreFloat4(&f.eye, XMMatrixInverse(nullptr, view).r[3]);
    }
    return f;
}
inline FrameCB SecondView(const FrameCB& f)
{
    FrameCB o = f;
    const XMMATRIX view = XMMatrixLookToLH(XMVectorSet(9, 5, -3, 1), XMVectorSet(-0.6f, -0.2f, 1, 0), XMVectorSet(0, 1, 0, 0));
    XMStoreFloat4x4(&o.view, view);
    XMStoreFloat4x4(&o.viewproj, view * (g_o.revz ? XMMatrixPerspectiveFovLH(0.7f, float(W) / H, 200, 0.1f) : XMMatrixPerspectiveFovLH(0.7f, float(W) / H, 0.1f, 200)));
    return o;
}

inline const char* const kShader = R"(
cbuffer Small:register(b0){ row_major float4x4 svp; row_major float4x4 sinv; float4 srest[8]; };
cbuffer Object:register(b1){ row_major float4x4 world; float4 tint; };
cbuffer Large:register(b2){ float4 eye; float4 sun; float4 lrest[8]; row_major float4x4 lvp; row_major float4x4 linv; float4 lmore[62]; };
cbuffer Light:register(b3){ float4 light[16]; };
struct VI{ float3 p:POSITION; float3 n:NORMAL; };
struct VO{ float4 p:SV_Position; float3 n:NORMAL; float3 w:WORLDPOS; };
VO make(VI i, float4x4 vp){ VO o; float4 w=mul(float4(i.p,1),world); o.w=w.xyz; o.n=mul(i.n,(float3x3)world)+light[15].xyz; o.p=mul(w,vp); o.p.x+=sun.w*o.p.w; return o; }
VO smallvs(VI i){ return make(i,svp); }
VO largevs(VI i){ return make(i,lvp); }
float4 litps(VO i):SV_Target{ float3 n=normalize(i.n); float3 k=floor(i.w*2.0+0.001); float chk=frac((k.x+k.y+k.z)*0.5)*2;
  float3 h=normalize(sun.xyz+normalize(eye.xyz-i.w)); return float4(tint.rgb*lerp(0.55,1.0,chk)*(saturate(dot(n,sun.xyz))*0.9+0.25)+pow(saturate(dot(n,h)),40)*0.35,1); }
)";

struct SmallBlock { XMFLOAT4X4 vp, inverse; XMFLOAT4 rest[8]; };
struct LargeBlock { XMFLOAT4 eye, sun, rest[8]; XMFLOAT4X4 vp, inverse; XMFLOAT4 more[62]; };
static_assert(sizeof(SmallBlock) == 16 * 16 && sizeof(LargeBlock) == 80 * 16 && offsetof(LargeBlock, vp) == 160);

struct Draw11 {
    ComPtr<ID3D11VertexShader> small_vs, large_vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> smalls[3], larges[2], mirror;
    ComPtr<ID3D11RenderTargetView> mirror_rtv;
    ComPtr<ID3D11DepthStencilView> mirror_dsv;
    UINT at = 0;

    template <class Buffer> void Make(ID3D11Device* dev, const Buffer& buffer, DXGI_FORMAT color)
    {
        auto b = C(kShader, "smallvs", "vs_5_0"); CK(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &small_vs));
        b = C(kShader, "largevs", "vs_5_0"); CK(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &large_vs));
        b = C(kShader, "litps", "ps_5_0"); CK(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps));
        const auto constants = [&](UINT size) { return buffer(size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr); };
        for (auto& x : smalls) x = constants(sizeof(SmallBlock));
        for (auto& x : larges) x = constants(sizeof(LargeBlock));
        if (!g_second) return;
        mirror = constants(sizeof(SmallBlock));
        ComPtr<ID3D11Texture2D> t, z;
        D3D11_TEXTURE2D_DESC d{W / 2, H / 2, 1, 1, color, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        CK(dev->CreateTexture2D(&d, nullptr, &t)); CK(dev->CreateRenderTargetView(t.Get(), nullptr, &mirror_rtv));
        d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        CK(dev->CreateTexture2D(&d, nullptr, &z)); CK(dev->CreateDepthStencilView(z.Get(), nullptr, &mirror_dsv));
    }
    // After the scene's targets and buffers are bound. `objects`: the buffer at slot 1.
    template <class Write> void Begin(ID3D11DeviceContext* c, const FrameCB& f, UINT64 frame, ID3D11Buffer* objects, const Write& write)
    {
        SmallBlock a{}; a.vp = f.viewproj;
        LargeBlock b{}; b.eye = f.eye; b.sun = f.sun;
        if (g_inverse) a.inverse = InverseOf(f);
        if (Both()) { b.vp = a.vp; b.inverse = a.inverse; }
        auto& l = larges[frame % 2];
        write(l.Get(), &b, sizeof b);
        c->VSSetConstantBuffers(2, 1, l.GetAddressOf()); c->PSSetConstantBuffers(2, 1, l.GetAddressOf());
        c->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* none = nullptr; c->PSSetConstantBuffers(0, 1, &none); // the scene's usual frame block holds the camera too
        if (g_second) Mirror(c, f, objects, write);
        at = g_kind == Kind::Turns ? UINT(frame % 3) : g_kind == Kind::Thirds ? UINT(frame / 3 % 3) : g_kind == Kind::Swap ? UINT(frame % 2) : 0;
        write(smalls[at].Get(), &a, sizeof a);
        XMFLOAT4 light[16]{}; for (int i = 0; i < 15; ++i) light[i] = {0.3f + 0.01f * float(i), 0.7f, 0.1f * float(i), 1};
        const UINT other = g_kind == Kind::Swap ? 1 - at : g_kind == Kind::One ? 2 : 1;
        ID3D11Buffer* const lit = g_kind == Kind::Thirds || (g_kind == Kind::Turns && at) ? nullptr : smalls[other].Get(); // without it the block reads as zero
        if (lit) write(lit, light, sizeof light);
        c->VSSetConstantBuffers(3, 1, &lit);
    }
    // Before scene draw `i`: which copy it reads.
    void Next(ID3D11DeviceContext* c, size_t i)
    {
        const bool by_small = !Both() || i % 3 == 0;
        c->VSSetShader(by_small ? small_vs.Get() : large_vs.Get(), nullptr, 0);
        c->VSSetConstantBuffers(0, 1, smalls[at].GetAddressOf());
    }

private:
    template <class Write> void Mirror(ID3D11DeviceContext* c, const FrameCB& f, ID3D11Buffer* objects, const Write& write)
    {
        SmallBlock m{}; const FrameCB other = SecondView(f); m.vp = other.viewproj;
        if (g_inverse) m.inverse = InverseOf(other);
        write(mirror.Get(), &m, sizeof m);
        ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11DepthStencilView> dsv; UINT n = 1; D3D11_VIEWPORT full{};
        c->OMGetRenderTargets(1, &rtv, &dsv); c->RSGetViewports(&n, &full);
        const D3D11_VIEWPORT half{0, 0, float(W / 2), float(H / 2), 0, 1}; const float sky[4]{0.2f, 0.3f, 0.5f, 1};
        c->ClearRenderTargetView(mirror_rtv.Get(), sky); c->ClearDepthStencilView(mirror_dsv.Get(), D3D11_CLEAR_DEPTH, g_o.revz ? 0.f : 1.f, 0);
        c->OMSetRenderTargets(1, mirror_rtv.GetAddressOf(), mirror_dsv.Get()); c->RSSetViewports(1, &half);
        c->VSSetShader(small_vs.Get(), nullptr, 0); c->VSSetConstantBuffers(0, 1, mirror.GetAddressOf());
        for (size_t i = 0; i < 80; ++i) {
            const Object& o = g_objects[i]; const Mesh& mesh = g_mesh[o.mesh];
            write(objects, &o.cb, sizeof o.cb); c->DrawIndexed(mesh.count, mesh.first, mesh.base);
        }
        c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get()); c->RSSetViewports(1, &full);
    }
};

inline void Rods()
{
    for (int i = 1; i < 60; ++i)
        XMStoreFloat4x4(&g_objects[i].cb.world, XMMatrixScaling(0.012f, 2.2f, 0.012f) * XMMatrixTranslation(-6.f + 0.2f * float(i), 2.4f, 7));
}
}
