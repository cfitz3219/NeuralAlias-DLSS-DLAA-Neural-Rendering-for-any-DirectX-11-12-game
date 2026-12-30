#include <atomic>
// A small multisampled "game": msaa_game.exe <11|12> <samples 1|4> <seconds>
// ~200 indexed draws a frame with a perspective camera into its own colour + depth, resolve, tone pass to the back
// buffer, a 2D bar, present. On two frames near the end it counts, before its own resolve, the pixels whose colour
// or depth samples differ. Writes backbuffer.bmp (what it presents) and screen.bmp (what is on the monitor).
// Build: cl /std:c++20 /EHsc /O2 msaa_game.cpp d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib winmm.lib
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <timeapi.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using Microsoft::WRL::ComPtr;
using namespace DirectX;
#include "presentstack.hpp"
#include "picture.hpp"
#include "sampler.hpp"
#include "trace.hpp"
#include <intrin.h>
#include "trace11.hpp"
UINT W = 1600, H = 900; constexpr UINT OBJECTS = 200;

struct Options { int fmt = 0, seq = 0, mode = 0; bool nodebug = false, defer = false, a2c = false, query = false, front = false; bool often = false; std::string adapter; bool revz = false, still = false, one = false, dread = false, cbvp = false, cols = false, mover = false, nocap = false, times = false, trace = false, nosrv = false, after = false, movers = false, denysrv = false, stencil = false, midread = false, trans = false, trans7 = false, gbv = false; UINT64 resize = 0, watch = 0; bool common = false; int own = 0, tparts = 15, mid = 0; int truth = 0; } g_o; float g_shift[2]{}; int g_disturb = 0; bool g_arrows = false, g_arrowmove = false, g_fullpasses = false, g_plaincopy = false, g_nolights = false; int g_labels = 0; extern bool g_ribbon; bool g_glow = false, g_place = false, g_crops = false; std::vector<std::pair<UINT64, float>> g_place_v; struct ScreenRow { UINT64 f; float mean, tile, away, level; }; std::vector<ScreenRow> g_screen_v; std::vector<uint8_t> g_worst[2]; float g_worst_tile = 0; UINT64 g_worst_frame = 0; std::vector<UINT> g_sum; int g_sums = 0; UINT g_n = 1;
float g_pan = 0, g_zoom = 0; UINT64 g_lie = 0, g_now = 0; std::vector<double> g_each; struct Input { UINT64 frame; char kind; int x, y; }; std::vector<Input> g_input; // k: key, c: click, m: move, g: save what is on the monitor
const char* kShaders = R"(
#ifdef CBVP
cbuffer Frame:register(b0){ MJ float4x4 viewproj; float4 eye; float4 sun; };
#else
cbuffer Frame:register(b0){
#ifdef SHIFT
float4 shifted;
#endif
MJ float4x4 view; MJ float4x4 proj; MJ float4x4 viewproj; float4 eye; float4 sun; };
#endif
cbuffer Object:register(b1){ MJ float4x4 world; float4 tint; };
struct VI{ float3 p:POSITION; float3 n:NORMAL; };
struct VO{ float4 p:SV_Position; float3 n:NORMAL; float3 w:WORLDPOS; };
VO vs(VI i){ VO o; float4 w=mul(float4(i.p,1),world); o.w=w.xyz; o.n=mul(i.n,(float3x3)world); o.p=mul(w,viewproj); o.p.x+=sun.w*o.p.w; return o; }
float4 ps(VO i):SV_Target{ float3 n=normalize(i.n); float3 c=tint.rgb;
  float3 k=floor((tint.a>1.5?i.w-mul(float4(0,0,0,1),world).xyz:i.w)*2.0+0.001); float chk=frac((k.x+k.y+k.z)*0.5)*2; c*=lerp(0.55,1.0,chk);
#ifdef RIB
  float2 gq=i.w.xz*14, gi=floor(gq), gf=gq-gi; gf=gf*gf*(3-2*gf); float4 gh=frac(sin(float4(dot(gi,float2(12.9,78.2)),dot(gi+float2(1,0),float2(12.9,78.2)),dot(gi+float2(0,1),float2(12.9,78.2)),dot(gi+1,float2(12.9,78.2))))*437.5); c*=0.75+0.5*lerp(lerp(gh.x,gh.y,gf.x),lerp(gh.z,gh.w,gf.x),gf.y);
#endif
  float l=saturate(dot(n,sun.xyz))*0.9+0.25; float3 h=normalize(sun.xyz+normalize(eye.xyz-i.w));
  return float4(c*l+pow(saturate(dot(n,h)),40)*0.35,1); }
float4 leafps(VO i):SV_Target{ float4 c=ps(i); float s=sin(i.w.x*9)*sin(i.w.y*9)*sin(i.w.z*9+1); c.a=saturate(0.5+s*4); return c; }
Texture2D<float4> src:register(t0); SamplerState smp:register(s0);
struct FO{ float4 p:SV_Position; float2 uv:TEXCOORD; };
FO full(uint id:SV_VertexID){ FO o; o.uv=float2((id<<1)&2,id&2); o.p=float4(o.uv*float2(2,-2)+float2(-1,1),0,1); return o; }
float4 tonea(FO i):SV_Target{ return float4(src.SampleLevel(smp,i.uv,0).aaa,1); }
float4 tone(FO i):SV_Target{ float3 c=src.SampleLevel(smp,i.uv,0).rgb; c=c*(1+c*0.15)/(1+c*0.35); return float4(pow(saturate(c),0.9),1); }
cbuffer Mark:register(b2){ row_major float4x4 inv; };
#ifdef MSD
Texture2DMS<float> gd:register(t1);
#define READ(p) gd.Load(p,0)
#else
Texture2D<float> gd:register(t1);
#define READ(p) gd.Load(int3(p,0))
#endif
float4 mark(FO i):SV_Target{ int2 p=int2(i.p.xy); float d=READ(p); float2 ndc=float2((p.x+0.5)/1600*2-1,1-(p.y+0.5)/900*2);
  float4 w=mul(float4(ndc,d,1),inv); w/=w.w; bool on=abs(w.y)<0.05&&(abs(w.z-30)<0.5||abs(w.z-50)<0.5||abs(w.x-6)<0.5); if(!on) discard; return float4(1,0,1,1); }
FO bar(uint id:SV_VertexID){ FO o; o.uv=float2(id&1,id>>1); o.p=float4(lerp(-0.95,-0.45,o.uv.x),lerp(-0.90,-0.84,o.uv.y),0,1); return o; }
float4 barps(FO i):SV_Target{ return i.uv.x<0.7?float4(0.9,0.15,0.1,0.9):float4(0.05,0.05,0.05,0.7); }
)";
const char* kArrow = R"(
cbuffer A:register(b3){ float4 a; float4 z; };
struct AO{ float4 p:SV_Position; float2 uv:TEXCOORD0; };
AO arrowvs(uint v:SV_VertexID){ float2 q=float2(v&1,v>>1)*2-1; float2 l=float2(q.x*a.z,q.y*a.z*(q.x>0?0.12:0.6)); float s=sin(a.w),c=cos(a.w); float2 px=a.xy+float2(l.x*c-l.y*s,l.x*s+l.y*c); AO o; o.p=float4(px.x*2/z.x-1,1-px.y*2/z.y,0.5,1); o.uv=q*0.5+0.5; return o; }
AO full4vs(uint v:SV_VertexID){ float2 q=float2(v&1,v>>1); AO o; o.uv=q; o.p=float4(q.x*2-1,1-q.y*2,0.5,1); return o; }
Texture2D<float4> t:register(t0); SamplerState smp:register(s0);
float4 arrowps(AO i):SV_Target{ return float4(t.Sample(smp,i.uv).rgb*z.w,1); }
float4 samepx(float4 p:SV_Position):SV_Target{ return t.Load(int3(p.xy,0)); }
)";
std::vector<double> g_cost; struct Arrow { float x, y, r, a; };
Arrow ArrowAt(int i, unsigned long long f, unsigned w, unsigned h) { const float m = g_arrowmove && f > 1300 ? 0.3f * float(f - 1300) : 0.f; return {w * (0.16f + 0.10f * float(i % 7)) + 3.37f * float(i) + m, h * (i < 7 ? 0.45f : 0.66f) + 7.31f * float(i % 5), 20.f + 20.f * float(i % 7) / 6.f, 0.31f + 0.43f * float(i)}; }
struct ArrowMeter { static constexpr unsigned long long kAt = 1500; static constexpr int kN = 40; std::vector<float> last[14]; double step[14]{}, sum[14]{}, count[14]{}, worst[14]{}; std::vector<uint32_t> mean; int pictures = 0; } g_am;
const char* kGlow = R"(
cbuffer Frame:register(b0){ row_major float4x4 view; row_major float4x4 proj; row_major float4x4 viewproj; float4 eye; float4 sun; };
struct LO{ float4 p:SV_Position; float4 c:COLOR; };
LO lightvs(uint v:SV_VertexID){ uint i=v/6,k=v%6; float2 q=float2(k==1||k==3||k==4,k==2||k==4||k==5); float px=1+i%3; float3 w=float3((float(i%20)-9.5)*1.3+frac(i*0.618034)*0.9,0.05,5+float(i/20)*1.7+frac(i*0.7548777)*1.2);
  LO o; o.p=mul(float4(w,1),viewproj); o.p.xy+=(q-0.5)*px*2/float2(1600,900)*o.p.w; o.c=float4(6,4.6,2.6,1); return o; }
float4 lightps(LO i):SV_Target{ return i.c; }
Texture2D<float4> a:register(t0); Texture2D<float4> b:register(t1); SamplerState smp:register(s0);
struct FO{ float4 p:SV_Position; float2 uv:TEXCOORD; };
float4 copyps(FO i):SV_Target{ return a.SampleLevel(smp,i.uv,0); }
float4 brightps(FO i):SV_Target{ float3 c=a.SampleLevel(smp,i.uv,0).rgb; return float4(max(c-1,0),1); }
float4 row(FO i,float2 d){ float3 s=0; float t=0; for(int k=-6;k<=6;++k){ float w=exp(-k*k/12.0); s+=w*a.SampleLevel(smp,i.uv+d*k,0).rgb; t+=w; } return float4(s/t,1); }
float4 hps(FO i):SV_Target{ return row(i,float2(1.0/400,0)); }
float4 vps(FO i):SV_Target{ return row(i,float2(0,1.0/225)); }
float4 lumps(FO i):SV_Target{ float s=0; for(int y=0;y<8;++y) for(int x=0;x<8;++x) s+=dot(a.SampleLevel(smp,(float2(x,y)+.5)/8,0).rgb,float3(.3,.6,.1)); return s/64; }
float4 lastps(FO i):SV_Target{ float3 c=a.SampleLevel(smp,i.uv,0).rgb+b.SampleLevel(smp,i.uv,0).rgb*1.5; c=c*(1+c*0.15)/(1+c*0.35); return float4(pow(saturate(c),0.9),1); }
)";
struct GlowMeter { static constexpr UINT64 kAt = 1500; static constexpr int kN = 40; std::vector<std::array<double,3>> v[240]; double exposure = 0; bool On(UINT64 f) const { return g_glow && !g_place && f >= kAt && f < kAt + kN; } } g_meter;
const char* kCount = R"(
Texture2DMS<float4> c:register(t0); Texture2DMS<float> d:register(t1); RWByteAddressBuffer o:register(u0);
[numthreads(8,8,1)] void cs(uint3 id:SV_DispatchThreadID){ uint w,h,n; c.GetDimensions(w,h,n); if(id.x>=w||id.y>=h) return;
  float4 c0=c.Load(id.xy,0); float d0=d.Load(id.xy,0); bool cd=false,dd=false; uint x; float lo=d0,hi=d0;
  for(uint s=1;s<n;++s){ if(any(c.Load(id.xy,s)!=c0)) cd=true; float v=d.Load(id.xy,s); if(v!=d0) dd=true; lo=min(lo,v); hi=max(hi,v); }
  if(cd) o.InterlockedAdd(0,1,x); if(dd) o.InterlockedAdd(4,1,x); if(d0<1) o.InterlockedAdd(8,1,x);
  o.InterlockedMax(12,uint(min(hi-lo,1.0)*4000000000.0),x); }
)";
const char* kSten = R"(Texture2DMS<uint2> st:register(t0); RWByteAddressBuffer o:register(u0);
[numthreads(8,8,1)] void cs(uint3 id:SV_DispatchThreadID){ uint w,h,n,x; st.GetDimensions(w,h,n); if(id.x>=w||id.y>=h) return; uint a=st.Load(id.xy,0).g; bool d=false; for(uint s=1;s<n;++s) d=d||st.Load(id.xy,s).g!=a; if(d) o.InterlockedAdd(0,1,x); if(a==7) o.InterlockedAdd(4,1,x); else if(a!=0) o.InterlockedAdd(8,1,x); })";
const char* kDepths = R"(Texture2DMS<float> sh:register(t0); Texture2D<float> one:register(t0); Texture2DMS<float> d:register(t1); RWByteAddressBuffer o:register(u0);
[numthreads(8,8,1)] void shadow(uint3 id:SV_DispatchThreadID){ uint w,h,n,x; sh.GetDimensions(w,h,n); if(id.x>=w||id.y>=h) return; uint k=id.x*31+id.y*17+1; o.InterlockedAdd(0,asuint(sh.Load(id.xy,0))*k,x); o.InterlockedAdd(4,asuint(sh.Load(id.xy,1))*k,x); }
[numthreads(8,8,1)] void resolved(uint3 id:SV_DispatchThreadID){ uint w,h,x; one.GetDimensions(w,h); if(id.x>=w||id.y>=h) return; float a=one.Load(int3(id.xy,0)); uint p=asuint(a), q=asuint(d.Load(id.xy,0)); if(p!=q) o.InterlockedAdd(8,1,x); o.InterlockedMax(12,p>q?p-q:q-p,x); })";
static bool g_moved = false;
ComPtr<ID3DBlob> C(const char* s, const char* e, const char* t)
{
    ComPtr<ID3DBlob> b, err;
    std::vector<D3D_SHADER_MACRO> d; d.push_back({"MJ", g_o.cols ? "column_major" : "row_major"}); if (g_o.cbvp) d.push_back({"CBVP", "1"}); if (g_n > 1) d.push_back({"MSD", "1"}); if (g_moved) d.push_back({"SHIFT", "1"}); if (g_ribbon) d.push_back({"RIB", "1"}); d.push_back({nullptr, nullptr});
    if (FAILED(D3DCompile(s, strlen(s), nullptr, d.data(), nullptr, e, t, 0, 0, &b, &err))) { printf("compile %s: %s\n", e, err ? (char*)err->GetBufferPointer() : "?"); exit(2); }
    return b;
}
#define CK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED line %d hr=0x%08X\n", __LINE__, (unsigned)hr_); fflush(stdout); exit(3); } } while (0)

struct Vtx { XMFLOAT3 p, n; };
struct Mesh { UINT first, count; int base; UINT vertices; };
struct FrameCB { XMFLOAT4X4 view, proj, viewproj; XMFLOAT4 eye, sun; };
struct ObjectCB { XMFLOAT4X4 world; XMFLOAT4 tint; };
std::vector<Vtx> g_v; std::vector<uint16_t> g_i; Mesh g_mesh[3];
struct Object { int mesh; ObjectCB cb; }; std::vector<Object> g_objects;

void BuildScene()
{
    auto surface = [](int m, UINT nu, UINT nv, auto f) {
        Mesh& x = g_mesh[m]; x.first = (UINT)g_i.size(); x.base = (int)g_v.size();
        for (UINT v = 0; v <= nv; ++v) for (UINT u = 0; u <= nu; ++u) g_v.push_back(f(float(u) / nu, float(v) / nv));
        for (UINT v = 0; v < nv; ++v) for (UINT u = 0; u < nu; ++u) {
            const uint16_t a = uint16_t(v * (nu + 1) + u), b = uint16_t(a + 1), c = uint16_t(a + nu + 1), d = uint16_t(c + 1);
            for (uint16_t i : std::vector<uint16_t>{a, b, c, b, d, c}) g_i.push_back(i);
        }
        x.count = (UINT)g_i.size() - x.first; x.vertices = (UINT)g_v.size() - x.base;
    };
    surface(0, 28, 16, [](float u, float v) { const float a = u * XM_2PI, b = v * XM_PI; XMFLOAT3 n{sinf(b) * cosf(a), cosf(b), sinf(b) * sinf(a)}; return Vtx{n, n}; });
    surface(1, 32, 14, [](float u, float v) { const float a = u * XM_2PI, b = v * XM_2PI; XMFLOAT3 n{cosf(b) * cosf(a), sinf(b), cosf(b) * sinf(a)};
        return Vtx{{(0.8f + 0.25f * cosf(b)) * cosf(a), 0.25f * sinf(b), (0.8f + 0.25f * cosf(b)) * sinf(a)}, n}; });
    surface(2, 40, 40, [](float u, float v) { return Vtx{{u * 2 - 1, 0, v * 2 - 1}, {0, 1, 0}}; });
    auto add = [](int mesh, XMMATRIX w, XMFLOAT4 tint) { Object o{mesh}; XMStoreFloat4x4(&o.cb.world, g_o.cols ? XMMatrixTranspose(w) : w); o.cb.tint = tint; g_objects.push_back(o); };
    add(2, XMMatrixScaling(60, 1, 60), {0.45f, 0.5f, 0.42f, 1});
    srand(7); auto r = [] { return rand() / float(RAND_MAX); };
    for (UINT i = 1; i < OBJECTS; ++i) {
        const float x = (float(i % 20) - 9.5f) * 2.6f + r(), z = float(i / 20) * 3.4f + 4 + r(), s = 0.5f + r() * 0.7f;
        add(i % 2, XMMatrixScaling(s, s * (1 + r()), s) * XMMatrixRotationRollPitchYaw(r() * 3, r() * 3, r() * 3) * XMMatrixTranslation(x, 0.8f + r() * 2.2f, z),
            {0.3f + r() * 0.7f, 0.3f + r() * 0.7f, 0.3f + r() * 0.7f, 1});
    }
    UINT total = 0; for (auto& o : g_objects) total += g_mesh[o.mesh].vertices;
    printf("scene draws=%zu vertices_per_frame=%u indices=%zu\n", g_objects.size(), total, g_i.size());
}
size_t FrameBytes(const FrameCB& given, void* out) { FrameCB f = given; if (g_o.cols) for (XMFLOAT4X4* m : {&f.view, &f.proj, &f.viewproj}) XMStoreFloat4x4(m, XMMatrixTranspose(XMLoadFloat4x4(m))); if (!g_o.cbvp) { memcpy(out, &f, sizeof f); return sizeof f; } memcpy(out, &f.viewproj, 64); memcpy((char*)out + 64, &f.eye, 32); return 96; }
XMFLOAT4X4 InverseOf(const FrameCB& f) { XMFLOAT4X4 o; XMStoreFloat4x4(&o, XMMatrixInverse(nullptr, XMLoadFloat4x4(&f.viewproj))); return o; }
FrameCB Camera(double t)
{
    if (g_o.mover) { // object 10, in the front row, swings sideways by itself: up to about 2.4 pixels a frame
        XMFLOAT4X4& w = g_objects[10].cb.world; float& x = g_o.cols ? w._14 : w._41; static const float home = x; x = home + 1.5f * sinf(float(t) * 2);
    }
    if (g_o.movers) { // four balls, their pattern on them, at 0.5, 1, 2 and 6 pixels a frame sideways; the first three rows are cleared for them
        static const float px[5]{0.5f, 1, 2, 6, 4.5f}, home[5]{0.6f, 5.6f, 10.6f, 15.6f, 6.7f}, up[5]{1.5f, 1.5f, 1.5f, 1.5f, 0.9f}, deep[5]{6, 6, 6, 6, 2}; const double fr = t * 120;
        for (int i = 1; i < 60; ++i) { XMMATRIX m = XMMatrixTranslation(0, -50, 0); Object& o = g_objects[i]; const int b = i % 2 == 0 && i <= 10 ? i / 2 - 1 : -1;
            if (b >= 0) { const double q = fmod(fr * px[b] / 77.7 / 1.5, 4.0), tri = q < 2 ? q - 1 : 3 - q; m = XMMatrixScaling(0.9f, 0.9f, 0.9f) * XMMatrixTranslation(home[b] + float(1.5 * tri), up[b], deep[b]); o.cb.tint = {0.85f, 0.75f, 0.6f, 2}; }
            XMStoreFloat4x4(&o.cb.world, g_o.cols ? XMMatrixTranspose(m) : m); }
    }
    if (g_ribbon) for (int i = 1; i < 60; ++i) XMStoreFloat4x4(&g_objects[i].cb.world, XMMatrixTranslation(0, -50, 0));
    if (g_o.still) t = 7.3;
    FrameCB f; const float at = std::min(std::max(float(t), 5.f), 7.4f), fov = 1.05f * (1 - g_zoom * sinf(3.14159f * (at - 5) / 2.4f)); const float yaw = 0.35f * sinf(float(t) * 0.35f), x = 5.0f * sinf(float(t) * 0.22f) + g_pan * (at - 6.2f);
    const XMVECTOR eye = XMVectorSet(x, 3.4f, -4, 1), dir = XMVectorSet(sinf(yaw), -0.12f, cosf(yaw), 0);
    const XMMATRIX v = XMMatrixLookToLH(eye, dir, XMVectorSet(0, 1, 0, 0)), p = (g_o.revz ? XMMatrixPerspectiveFovLH(fov, float(W) / H, 200, 0.1f) : XMMatrixPerspectiveFovLH(fov, float(W) / H, 0.1f, 200)) * XMMatrixTranslation(0, 0, 0); XMMATRIX ps = p; ps.r[2] = XMVectorAdd(p.r[2], XMVectorSet(2 * g_shift[0] / W, -2 * g_shift[1] / H, 0, 0)); XMStoreFloat4x4(&f.view, v); XMStoreFloat4x4(&f.proj, ps); XMStoreFloat4x4(&f.viewproj, v * ps); XMStoreFloat4(&f.eye, eye);

    XMStoreFloat4(&f.sun, XMVector3Normalize(XMVectorSet(0.4f, 0.8f, -0.45f, 0))); f.sun.w = 0; if (g_lie && g_now >= g_lie) { const int k = int(g_now - g_lie) % 240, tri = k < 120 ? k : 240 - k; f.sun.w = 2.f * 4 * tri / W; } return f;
}
const float kSky[4]{0.32f, 0.5f, 0.78f, 1};

bool g_quit = false; HWND g_wnd;
// follow: the game takes the size its window messages tell it. remake=N: at frame N it lets go of its picture and makes a new one on the same window.
UINT g_rw = 1280, g_rh = 720; bool g_follow = false, g_have = false; UINT64 g_remake = 0; UINT g_edges = 0, g_edge_reads = 0, g_edge_msgs = 0, g_edge_pic = 0; UINT g_w0 = 0, g_h0 = 0;
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM a, LPARAM b) { if (g_follow && m == WM_SIZE && a != SIZE_MINIMIZED && LOWORD(b) && HIWORD(b)) { if (LOWORD(b) != W || HIWORD(b) != H) { g_rw = LOWORD(b); g_rh = HIWORD(b); g_have = true; } }
    if (m == WM_MOUSEMOVE) { RECT r{}; GetClientRect(w, &r); if (short(LOWORD(b)) >= r.right - 1) ++g_edge_msgs; }
    if (m == WM_CLOSE || m == WM_DESTROY) { g_quit = true; return 0; } return DefWindowProcW(w, m, a, b); }
void MakeWindow(const char* title)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW c{}; c.lpfnWndProc = Proc; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"NaMsaaTestGame"; c.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW); RegisterClassW(&c);
    RECT r{0, 0, (LONG)W, (LONG)H}; const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU; AdjustWindowRect(&r, style, FALSE);
    g_wnd = CreateWindowExW(g_o.front ? WS_EX_TOPMOST : WS_EX_NOACTIVATE, c.lpszClassName, L"NeuralAlias MSAA test game", style, g_o.front ? 60 : -12000, 60, r.right - r.left, r.bottom - r.top, nullptr, nullptr, c.hInstance, nullptr);
    g_w0 = W; g_h0 = H;
    if (g_o.front) { ShowWindow(g_wnd, SW_SHOW); SetForegroundWindow(g_wnd); } else { ShowWindow(g_wnd, SW_SHOWNOACTIVATE); SetWindowPos(g_wnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); } (void)title;
}
bool Pump() { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } return !g_quit; }
static UINT64 g_mode = 0; static UINT g_heavy = 0, g_pool = 0;
bool WantSize(UINT64 frame) { if (g_mode && (frame == g_mode || frame == g_mode + 480)) { static RECT old{}; const bool full = frame == g_mode; MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTOPRIMARY), &mi); if (full) GetWindowRect(g_wnd, &old); const RECT to = full ? mi.rcMonitor : old; SetWindowLongPtrW(g_wnd, GWL_STYLE, full ? WS_POPUP | WS_VISIBLE : WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE); SetWindowPos(g_wnd, nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_FRAMECHANGED); printf("MODE frame=%llu %s\n", frame, full ? "full screen" : "window"); } if (g_o.resize && frame == g_o.resize) return true; if (!g_have) return false; g_have = false; return g_rw != W || g_rh != H; }
void EdgeCheck(); void SizeWindow() { if (g_follow) return; RECT r{0, 0, (LONG)W, (LONG)H}; AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE); SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); }
double Now() { static LARGE_INTEGER f, s; LARGE_INTEGER n; if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&s); } QueryPerformanceCounter(&n); return double(n.QuadPart - s.QuadPart) / f.QuadPart; }
// Times of the last 40 % of the frames: the whole frame, and on the card (own timestamps) the scene, what lies between the scene's end and the picture's end, and the rest.
struct Times { std::vector<double> frame, present, wait, scene, mid, post; double last = 0; bool on = false;
    static void Say(const char* k, std::vector<double> v) { if (v.empty()) return; double t = 0; for (double x : v) t += x; const double mean = t / v.size(); std::sort(v.begin(), v.end()); printf("TIME %-28s mean=%7.3f median=%7.3f p95=%7.3f ms n=%zu\n", k, mean, v[v.size() / 2], v[v.size() * 95 / 100], v.size()); }
    void Print() { if (!on) return; { auto v = g_each; if (v.size() > 400) { v.erase(v.begin(), v.begin() + 300); std::sort(v.begin(), v.end()); const double md = v[v.size() / 2]; printf("LONG frames after 300 (median %.1f):", md); for (size_t i = 300; i < g_each.size(); ++i) if (g_each[i] > 1.35 * md) printf(" %zu=%.1f", i, g_each[i]); puts(""); } } Say("frame", frame); Say("cpu_in_present", present); Say("cpu_waiting_for_card", wait); Say("card_scene", scene); Say("card_between_scene_and_post", mid); Say("card_post", post); }
    void Frame(bool keep) { const double n = Now(); if (keep && last) frame.push_back((n - last) * 1000); g_each.push_back(last ? (n - last) * 1000 : 0); ++g_now; last = n; } } g_t;
double g_cap = 120; UINT g_vsync = 0; UINT64 g_free = 0, g_caps = 0; void Cap() { if (g_o.nocap || (g_free && ++g_caps > g_free)) return; static double next = Now(); next += 1.0 / g_cap; double n = Now(); if (n > next + 0.1) next = n; while ((n = Now()) < next) Sleep(next - n > 0.002 ? 1 : 0); }

void SaveBmp(const char* path, const uint8_t* rgba, UINT pitch, bool bgra)
{
    { std::string j = path; j.replace(j.size() - 3, 3, "jpg"); if (!SaveJpg(j.c_str(), rgba, W, H, pitch, !bgra)) printf("cannot write %s\n", j.c_str()); return; }
    BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{sizeof ih, (LONG)W, -(LONG)H, 1, 32, BI_RGB};
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + W * H * 4;
    FILE* f = nullptr; if (fopen_s(&f, path, "wb") || !f) { printf("cannot write %s\n", path); return; }
    fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f); std::vector<uint8_t> row(W * 4);
    for (UINT y = 0; y < H; ++y) { const uint8_t* s = rgba + size_t(y) * pitch; for (UINT x = 0; x < W; ++x) { row[x * 4] = s[x * 4 + (bgra ? 0 : 2)]; row[x * 4 + 1] = s[x * 4 + 1]; row[x * 4 + 2] = s[x * 4 + (bgra ? 2 : 0)]; row[x * 4 + 3] = 255; } fwrite(row.data(), row.size(), 1, f); }
    fclose(f);
}
extern UINT g_w0, g_h0;
void SaveScreen()
{
    struct Full { UINT w = W, h = H; Full() { if (g_w0) { W = g_w0; H = g_h0; } } ~Full() { W = w; H = h; } } full; // the whole window, also when the game was told a smaller one
    POINT o{0, 0}; ClientToScreen(g_wnd, &o); HDC s = GetDC(nullptr), m = CreateCompatibleDC(s); BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), (LONG)W, -(LONG)H, 1, 32, BI_RGB};
    void* bits = nullptr; HBITMAP b = CreateDIBSection(s, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); HGDIOBJ old = SelectObject(m, b);
    PrintWindow(g_wnd, m, 3); GdiFlush(); SaveBmp("screen.bmp", (uint8_t*)bits, W * 4, true);
    SelectObject(m, old); DeleteObject(b); DeleteDC(m); ReleaseDC(nullptr, s);
}
void Report(const char* api, UINT n, UINT64 frame, const UINT* r)
{
    printf("%s samples=%u frame=%llu colour_samples_differ=%u depth_samples_differ=%u covered=%u largest_depth_spread=%g\n", api, n, frame, r[0], r[1], r[2], r[3] / 4e9); fflush(stdout);
}
// truth=F: the picture of frame F without NeuralAlias, 256 places inside each pixel averaged.
// laps=S: from frame S the same path of 288 frames is flown again and again. Lap 0 settles, 1 and 2 are plain, 3 draws another depth after the scene, 4 also takes the scene depth out and back first.
UINT64 g_laps = 0; constexpr UINT LAP = 288; struct Snap { int lap, at; std::vector<uint8_t> px; XMFLOAT3 ball[5]; }; std::vector<Snap> g_snaps;
int Lap(UINT64 f) { return !g_laps || f < g_laps ? -1 : int((f - g_laps) / LAP); } bool SnapAt(UINT64 f) { const int k = Lap(f); return k >= 1 && k <= 4 && (f - g_laps) % LAP >= 150 && ((f - g_laps) % LAP - 150) % 17 == 0; }
void KeepSnap(UINT64 f, const uint8_t* m, UINT pitch, const FrameCB& cam) { Snap s; s.lap = Lap(f); s.at = int((f - g_laps) % LAP); s.px.resize(size_t(W) * H * 4); for (UINT y = 0; y < H; ++y) memcpy(&s.px[size_t(y) * W * 4], m + size_t(y) * pitch, W * 4);
    for (int b = 0; b < 5; ++b) { const XMFLOAT4X4& w = g_objects[2 + 2 * b].cb.world; const XMVECTOR c = XMVectorSet(w._41, w._42, w._43, 1), q = XMVector4Transform(c, XMLoadFloat4x4(&cam.viewproj)); const float d = XMVectorGetW(q); s.ball[b] = {(XMVectorGetX(q) / d + 1) * W / 2, (1 - XMVectorGetY(q) / d) * H / 2, 0.95f * 1.732f * H / 2 / d}; } g_snaps.push_back(std::move(s)); }
void CompareLaps() { auto cmp = [&](const char* what, int A, int B) { double all = 0, sum = 0; long c1 = 0, c3 = 0, c9 = 0, c17 = 0, c33 = 0, edge = 0, ball = 0, far_ = 0, near_ = 0; int top = 0, n = 0; long worst = -1; int worstat = 0;
        for (auto& a : g_snaps) if (a.lap == A) for (auto& b : g_snaps) if (b.lap == B && b.at == a.at) { ++n; long here = 0; for (UINT y = 1; y + 1 < H; ++y) for (UINT x = 1; x + 1 < W; ++x) { const size_t i = (size_t(y) * W + x) * 4; int d = 0; for (int k = 0; k < 3; ++k) d = std::max(d, abs(int(a.px[i + k]) - int(b.px[i + k]))); ++all; if (!d) continue; ++c1; sum += d; top = std::max(top, d); c3 += d > 2; c9 += d > 8; c17 += d > 16; c33 += d > 32; if (d > 8) { ++here;
                bool in = false; if (g_o.movers) for (auto& c : a.ball) in |= (x - c.x) * (x - c.x) + (y - c.y) * (y - c.y) < c.z * c.z; int lo = 255, hi = 0; for (int v = -1; v <= 1; ++v) for (int u = -1; u <= 1; ++u) { const int g = a.px[(size_t(y + v) * W + x + u) * 4 + 1]; lo = std::min(lo, g); hi = std::max(hi, g); } if (in) ++ball; else if (hi - lo > 40) ++edge; else if (y < H * 0.55) ++far_; else ++near_; } } if (here > worst) { worst = here; worstat = a.at; } }
        if (n) printf("LAPS %-26s pictures=%d any=%.0f over2=%.0f over8=%.0f over16=%.0f over32=%.0f a picture, mean of the differing=%.2f largest=%d | over8: balls=%.0f edges=%.0f far=%.0f near=%.0f | worst at %d with %ld\n", what, n, double(c1) / n, double(c3) / n, double(c9) / n, double(c17) / n, double(c33) / n, c1 ? sum / c1 : 0, top, double(ball) / n, double(edge) / n, double(far_) / n, double(near_) / n, worstat, worst); };
    cmp("plain/plain", 1, 2); cmp("plain/other depth", 2, 3); cmp("plain/first+other depth", 1, 3); cmp("plain/out and back first", 2, 4); for (auto& s : g_snaps) { char n[40]; sprintf_s(n, "lap%d-%d.raw", s.lap, s.at); FILE* f = nullptr; fopen_s(&f, n, "wb"); if (f) { fwrite(s.px.data(), 1, s.px.size(), f); fclose(f); } } }
double FrameTime(UINT64 frame) { if (g_laps && frame >= g_laps) return (600 + (frame - g_laps) % LAP) / 120.0; if (!g_o.truth) return frame / 120.0; const UINT k = UINT(frame % 256); g_shift[0] = (k % 16 + 0.5f) / 16 - 0.5f; g_shift[1] = (k / 16 + 0.5f) / 16 - 0.5f; return g_o.truth / 120.0; }
void AddTruth(const uint8_t* rgba, UINT pitch) { if (g_sums >= 256) return; if (g_sum.empty()) g_sum.assign(W * H * 4, 0); for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W * 4; ++x) g_sum[size_t(y) * W * 4 + x] += rgba[size_t(y) * pitch + x]; if (++g_sums == 256) { std::vector<uint8_t> o(W * H * 4); for (size_t i = 0; i < o.size(); ++i) o[i] = uint8_t((g_sum[i] + 128) / 256); SaveBmp("truth.bmp", o.data(), W * 4, false); puts("truth saved"); } }
// Everything runs on the frame number (120 a second), so that two runs draw the same pictures. Counted frames: 240 and 120
// before the end; the pictures 180 before the end; the `seq` consecutive pictures start 100 before the end.
struct Plan {
    UINT64 end; bool Count(UINT64 f) const { return f == end - 240 || f == end - 120 || (g_o.often && f && f % 120 == 0) || (g_o.watch && f >= g_o.watch && f < g_o.watch + 40); } bool Shot(UINT64 f) const { return f == end - 180; }
    bool Seq(UINT64 f) const { return g_o.seq && f >= end - 100 && f < end - 100 + g_o.seq; }
};
std::vector<uint8_t> g_lo, g_hi, g_ever, g_always; int g_pictures = 0; std::vector<UINT> g_teeth; UINT CountTeeth(const uint8_t* rgba, UINT pitch, UINT* edges);
void Accumulate(const uint8_t* rgba, UINT pitch)
{
    { UINT e; g_teeth.push_back(CountTeeth(rgba, pitch, &e)); }
    if (!g_pictures++) { g_lo.assign(W * H, 255); g_hi.assign(W * H, 0); g_ever.assign(W * H, 0); g_always.assign(W * H, 1); }
    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) { const uint8_t* p = rgba + size_t(y) * pitch + x * 4; const size_t i = size_t(y) * W + x; const uint8_t l = uint8_t((p[0] * 2 + p[1] * 5 + p[2]) / 8);
        g_lo[i] = std::min(g_lo[i], l); g_hi[i] = std::max(g_hi[i], l); const bool m = p[0] > 200 && p[2] > 200 && p[1] < 60; g_ever[i] |= uint8_t(m); g_always[i] &= uint8_t(m); }
}
void ReportSequence()
{
    if (!g_pictures) return; { double t = 0; for (UINT x : g_teeth) t += x; const auto [lo, hi] = std::minmax_element(g_teeth.begin(), g_teeth.end()); printf("RAGGED average=%.0f lowest=%u highest=%u over %zu pictures\n", t / g_teeth.size(), *lo, *hi, g_teeth.size()); } UINT ever = 0, always = 0, moved = 0; double sum = 0;
    for (size_t i = 0; i < g_lo.size(); ++i) { ever += g_ever[i]; always += g_always[i]; if (!g_ever[i]) { const int r = g_hi[i] - g_lo[i]; sum += r; moved += r > 16; } }
    printf("sequence pictures=%d mark_pixels_ever=%u always=%u flickering=%u (%.1f%%) | rest of picture: mean_range=%.3f pixels_changing_over_16=%u\n", g_pictures, ever, always, ever - always, ever ? 100.0 * (ever - always) / ever : 0.0, sum / (W * H), moved);
}
// Raggedness: floor pixels that stick out of their row by one pixel (both neighbours alike, this one not).
UINT CountTeeth(const uint8_t* rgba, UINT pitch, UINT* out_edges)
{
    auto lum = [&](UINT x, UINT y) { const uint8_t* p = rgba + size_t(y) * pitch + x * 4; return (p[0] * 2 + p[1] * 5 + p[2]) / 8; }; UINT teeth = 0, edges = 0;
    for (UINT y = H * 2 / 3; y < std::min(820u, H - 10); ++y) for (UINT x = 1; x + 1 < W; ++x) { const int a = lum(x - 1, y), b = lum(x, y), c = lum(x + 1, y), u = lum(x, y - 1); edges += abs(b - u) > 16; teeth += abs(b - a) > 12 && abs(b - c) > 12 && ((b > a) == (b > c)) && abs(a - c) < 10; }
    *out_edges = edges; return teeth;
}
void Teeth(const uint8_t* rgba, UINT pitch) { UINT edges = 0; const UINT teeth = CountTeeth(rgba, pitch, &edges); printf("ragged floor pixels=%u edge_pixels=%u\n", teeth, edges); }
// A pointer that exists only inside this process: GetCursorPos and GetAsyncKeyState are answered from here, before NeuralAlias
// puts its own hooks on them. The real pointer is never read or moved.
POINT g_fake{-1, -1}; std::atomic<bool> g_fake_down{false}, g_fake_on{false};
BOOL WINAPI FakePos(LPPOINT p) { POINT q = g_fake; if (g_fake_on) { ClientToScreen(g_wnd, &q); *p = q; } else *p = {-30000, -30000}; return TRUE; }
SHORT WINAPI FakeKey(int vk) { return vk == VK_LBUTTON && g_fake_down ? SHORT(0x8000) : 0; }
HWND WINAPI FakeFront() { return g_wnd; }
void PatchFn(const char* name, void* to)
{
    auto* at = (uint8_t*)GetProcAddress(GetModuleHandleA("user32.dll"), name); uint8_t* stub = nullptr;
    for (uintptr_t d = 0x10000; d < 0x70000000 && !stub; d += 0x10000) stub = (uint8_t*)VirtualAlloc((void*)(((uintptr_t)at & ~uintptr_t(0xFFFF)) - d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    const uint8_t j[6] = {0xFF, 0x25, 0, 0, 0, 0}; memcpy(stub, j, 6); memcpy(stub + 6, &to, 8);
    DWORD old; VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old); const int32_t rel = int32_t(stub - (at + 5)); at[0] = 0xE9; memcpy(at + 1, &rel, 4); VirtualProtect(at, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), at, 5);
}
void Drive(UINT64 frame)
{
    for (auto& i : g_input) if (i.frame == frame) {
        if (i.kind == 'k') { PostMessageW(g_wnd, WM_KEYDOWN, i.x, 1); PostMessageW(g_wnd, WM_KEYUP, i.x, LPARAM(0xC0000001)); }
        if (i.kind == 'm' || i.kind == 'c') { g_fake = {i.x, i.y}; g_fake_on = true; g_fake_down = i.kind == 'c'; }
        if (i.kind == 'u') g_fake_down = false;
        if (i.kind == 'g') { SaveScreen(); char n[64]; sprintf_s(n, "grab-%llu.bmp", frame); MoveFileExA("screen.bmp", n, MOVEFILE_REPLACE_EXISTING); }
    }
}

// The mouse rests at three quarters of the window: a game that scrolls at its edge must never see it there.
void EdgeCheck() { if (!g_follow || !g_fake_on) return; RECT r{}; GetClientRect(g_wnd, &r); POINT o{}, p{}; ClientToScreen(g_wnd, &o); GetCursorPos(&p); ++g_edge_reads; if (p.x - o.x >= LONG(W) - 1) ++g_edge_pic; if (p.x - o.x >= r.right - 1) ++g_edges; PostMessageW(g_wnd, WM_MOUSEMOVE, 0, MAKELPARAM(g_fake.x, g_fake.y)); }
ComPtr<IDXGIAdapter1> Pick();
void ArrowRead(const uint8_t* pData, size_t rowPitch, unsigned long long frame) {
                const auto px = [&](int x, int y, int k) { x = std::clamp(x, 0, int(W) - 1); y = std::clamp(y, 0, int(H) - 1); return float(((const uint8_t*)pData)[size_t(y) * rowPitch + size_t(x) * 4 + k]); };
                const auto at = [&](float x, float y) { x -= .5f; y -= .5f; const int xi = int(std::floor(x)), yi = int(std::floor(y)); const float fx = x - xi, fy = y - yi; return (px(xi, yi, 1) * (1 - fx) + px(xi + 1, yi, 1) * fx) * (1 - fy) + (px(xi, yi + 1, 1) * (1 - fx) + px(xi + 1, yi + 1, 1) * fx) * fy; };
                if (g_arrows) for (int k = 0; k < 14; ++k) { const Arrow a = ArrowAt(k, frame, W, H); const float s = std::sin(a.a), co = std::cos(a.a); XMFLOAT2 q[4]{{-a.r, -a.r * .6f}, {a.r, -a.r * .12f}, {a.r, a.r * .12f}, {-a.r, a.r * .6f}}; std::vector<float> now;
                    for (int e = 0; e < 4; ++e) { const XMFLOAT2 u = q[e], v = q[(e + 1) % 4]; const float dx = v.x - u.x, dy = v.y - u.y, l = std::sqrt(dx * dx + dy * dy); for (float t = 2; t < l - 2; t += 1) for (float o = -1.5f; o < 2; o += 1) { const float lx = u.x + dx * t / l - dy / l * o, ly = u.y + dy * t / l + dx / l * o; now.push_back(at(a.x + lx * co - ly * s, a.y + lx * s + ly * co)); } }
                    double st = 0, su = 0; for (size_t i = 0; i < now.size(); ++i) { su += now[i]; if (!g_am.last[k].empty()) st += std::fabs(now[i] - g_am.last[k][i]); } g_am.sum[k] += su; g_am.count[k] += double(now.size()); if (!g_am.last[k].empty()) { g_am.step[k] += st; g_am.worst[k] = std::max(g_am.worst[k], st / double(now.size())); } g_am.last[k].swap(now); }
                if (g_am.mean.empty()) g_am.mean.assign(size_t(W) * H * 4, 0); for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W * 4; ++x) g_am.mean[size_t(y) * W * 4 + x] += ((const uint8_t*)pData)[size_t(y) * rowPitch + x]; ++g_am.pictures;
                if (g_crops && frame < g_am.kAt + 6) { constexpr int CW = 180, CH = 120; const Arrow a = ArrowAt(3, g_am.kAt, W, H); BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + CW * CH * 4; ih.biSize = sizeof ih; ih.biWidth = CW; ih.biHeight = -CH; ih.biPlanes = 1; ih.biBitCount = 32; char nm[64]; sprintf_s(nm, "crop-%d.jpg", int(frame - g_am.kAt)); SaveJpg(nm, (const uint8_t*)pData + size_t(int(a.y) - CH / 2) * rowPitch + size_t(int(a.x) - CW / 2) * 4, CW, CH, UINT(rowPitch), true, 0.98f); FILE* cf = nullptr; if (cf) { fwrite(&fh, sizeof fh, 1, cf); fwrite(&ih, sizeof ih, 1, cf); for (int y = 0; y < CH; ++y) for (int x = 0; x < CW; ++x) { const int sx = int(a.x) - CW / 2 + x, sy = int(a.y) - CH / 2 + y; const uint8_t bgra[4]{uint8_t(px(sx, sy, 2)), uint8_t(px(sx, sy, 1)), uint8_t(px(sx, sy, 0)), 255}; fwrite(bgra, 4, 1, cf); } fclose(cf); } }
}
struct SameMeter; void SameReport();
void ArrowReport() { SameReport();
    if (g_am.pictures) { std::vector<double> v; for (int k = 0; k < 14 && g_arrows; ++k) v.push_back(100 * (g_am.step[k] / (g_am.count[k] * (g_am.kN - 1) / g_am.kN)) / (g_am.sum[k] / g_am.count[k])); std::sort(v.begin(), v.end()); if (g_arrows) { printf("ARROWS edge change a picture %%: median %.3f lowest %.3f highest %.3f | each", v[6] / 2 + v[7] / 2, v.front(), v.back()); for (int k = 0; k < 14; ++k) printf(" %.2f", 100 * (g_am.step[k] / (g_am.count[k] * (g_am.kN - 1) / g_am.kN)) / (g_am.sum[k] / g_am.count[k])); puts(""); }
        std::vector<uint8_t> o(size_t(W) * H * 4); for (size_t i = 0; i < o.size(); ++i) o[i] = uint8_t((g_am.mean[i] + g_am.pictures / 2) / g_am.pictures); SaveBmp("mean.bmp", o.data(), W * 4, false); }
    if (g_labels && !g_cost.empty()) { std::sort(g_cost.begin(), g_cost.end()); printf("LABELS %d game thread ms a picture: median %.3f p10 %.3f p90 %.3f over %zu pictures\n", g_labels, g_cost[g_cost.size() / 2], g_cost[g_cost.size() / 10], g_cost[g_cost.size() * 9 / 10], g_cost.size()); }
}
#include "heads.hpp"
#include "ribbon.hpp"
#include "glide.hpp"
void Dx11(UINT n, double seconds)
{
    ComPtr<IDXGIFactory2> fac; CK(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> c; D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
    const auto chosen = Pick(); CK(D3D11CreateDevice(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, g_o.nodebug ? 0 : D3D11_CREATE_DEVICE_DEBUG, &want, 1, D3D11_SDK_VERSION, &dev, nullptr, &c));
    DXGI_SWAP_CHAIN_DESC1 sd{W, H, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0};
    ComPtr<IDXGISwapChain1> sc; CK(fac->CreateSwapChainForHwnd(dev.Get(), g_wnd, &sd, nullptr, nullptr, &sc));
    auto vsb = C(kShaders, "vs", "vs_5_0"), psb = C(kShaders, "ps", "ps_5_0"), fb = C(kShaders, "full", "vs_5_0"), tb = C(kShaders, g_ribalpha ? "tonea" : "tone", "ps_5_0"), bb = C(kShaders, "bar", "vs_5_0"), bp = C(kShaders, "barps", "ps_5_0"), cb = C(kCount, "cs", "cs_5_0");
    ComPtr<ID3D11VertexShader> vs, full, bar; ComPtr<ID3D11PixelShader> ps, tone, barps; ComPtr<ID3D11ComputeShader> cs;
    CK(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs)); CK(dev->CreateVertexShader(fb->GetBufferPointer(), fb->GetBufferSize(), nullptr, &full)); CK(dev->CreateVertexShader(bb->GetBufferPointer(), bb->GetBufferSize(), nullptr, &bar));
    CK(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps)); CK(dev->CreatePixelShader(tb->GetBufferPointer(), tb->GetBufferSize(), nullptr, &tone)); CK(dev->CreatePixelShader(bp->GetBufferPointer(), bp->GetBufferSize(), nullptr, &barps));
    CK(dev->CreateComputeShader(cb->GetBufferPointer(), cb->GetBufferSize(), nullptr, &cs));
    const D3D11_INPUT_ELEMENT_DESC il[]{{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    ComPtr<ID3D11InputLayout> layout; CK(dev->CreateInputLayout(il, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout));
    auto buffer = [&](UINT size, D3D11_USAGE u, UINT bind, UINT cpu, UINT misc, const void* data) { ComPtr<ID3D11Buffer> b; D3D11_BUFFER_DESC d{size, u, bind, cpu, misc, 0}; D3D11_SUBRESOURCE_DATA s{data}; CK(dev->CreateBuffer(&d, data ? &s : nullptr, &b)); return b; };
    auto vb = buffer(UINT(g_v.size() * sizeof(Vtx)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, g_v.data()), ib = buffer(UINT(g_i.size() * 2), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, g_i.data());
    auto fcb = buffer(sizeof(FrameCB), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr), ocb = buffer(sizeof(ObjectCB), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr);
    auto ub = buffer(16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, nullptr), rb = buffer(16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, nullptr);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer = {0, 4, D3D11_BUFFER_UAV_FLAG_RAW};
    ComPtr<ID3D11UnorderedAccessView> uav; CK(dev->CreateUnorderedAccessView(ub.Get(), &ud, &uav));
    auto tex = [&](DXGI_FORMAT f, UINT s, UINT bind, D3D11_USAGE u = D3D11_USAGE_DEFAULT, UINT cpu = 0) { ComPtr<ID3D11Texture2D> t; D3D11_TEXTURE2D_DESC d{W, H, 1, 1, f, {s, 0}, u, bind, cpu, 0}; CK(dev->CreateTexture2D(&d, nullptr, &t)); return t; };
    const DXGI_FORMAT sf = g_o.fmt == 16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; const UINT readable = g_o.nosrv ? 0u : UINT(D3D11_BIND_SHADER_RESOURCE); auto scene = tex(sf, n, D3D11_BIND_RENDER_TARGET | readable), depth = tex(DXGI_FORMAT_R24G8_TYPELESS, n, D3D11_BIND_DEPTH_STENCIL | readable), plain = tex(sf, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE), stage = tex(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11DepthStencilView> dsv; ComPtr<ID3D11ShaderResourceView> csrv, dsrv, post;
    CK(dev->CreateRenderTargetView(scene.Get(), nullptr, &rtv)); if (!g_o.nosrv) CK(dev->CreateShaderResourceView(scene.Get(), nullptr, &csrv)); CK(dev->CreateShaderResourceView(n > 1 ? plain.Get() : scene.Get(), nullptr, &post));
    D3D11_DEPTH_STENCIL_VIEW_DESC dd{}; dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dd.ViewDimension = n > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D; CK(dev->CreateDepthStencilView(depth.Get(), &dd, &dsv));
    D3D11_SHADER_RESOURCE_VIEW_DESC rd{}; rd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; rd.ViewDimension = n > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D; if (n == 1) rd.Texture2D.MipLevels = 1; if (!g_o.nosrv) CK(dev->CreateShaderResourceView(depth.Get(), &rd, &dsrv));
    ComPtr<ID3D11RasterizerState> rs, rs2; D3D11_RASTERIZER_DESC rz{D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, n > 1, FALSE}; CK(dev->CreateRasterizerState(&rz, &rs)); rz.MultisampleEnable = FALSE; CK(dev->CreateRasterizerState(&rz, &rs2));
    ComPtr<ID3D11DepthStencilState> on, off; D3D11_DEPTH_STENCIL_DESC ds{}; ds.DepthFunc = D3D11_COMPARISON_LESS; CK(dev->CreateDepthStencilState(&ds, &off)); ds.DepthEnable = TRUE; ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; if (g_o.stencil) { ds.StencilEnable = TRUE; ds.StencilReadMask = ds.StencilWriteMask = 255; ds.FrontFace = ds.BackFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS}; } if (g_o.revz) ds.DepthFunc = D3D11_COMPARISON_GREATER; CK(dev->CreateDepthStencilState(&ds, &on));
    ComPtr<ID3D11BlendState> blend; D3D11_BLEND_DESC bd{}; bd.RenderTarget[0] = {TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15}; CK(dev->CreateBlendState(&bd, &blend));
    ComPtr<ID3D11SamplerState> smp; D3D11_SAMPLER_DESC sm{}; sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sm.MaxLOD = 100; CK(dev->CreateSamplerState(&sm, &smp));
    auto write = [&](ID3D11Buffer* b, const void* p, size_t s) { D3D11_MAPPED_SUBRESOURCE m; CK(c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); memcpy(m.pData, p, s); c->Unmap(b, 0); };
    D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1}; ID3D11ShaderResourceView* none[2]{};
    ComPtr<ID3D11ComputeShader> stencs; if (g_o.stencil) { auto b = C(kSten, "cs", "cs_5_0"); CK(dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &stencs)); } ComPtr<ID3D11Query> occE, occS; { D3D11_QUERY_DESC q{D3D11_QUERY_OCCLUSION, 0}; CK(dev->CreateQuery(&q, &occE)); CK(dev->CreateQuery(&q, &occS)); }
    auto resize = [&](UINT w, UINT h) { W = w; H = h; c->ClearState(); scene.Reset(); depth.Reset(); plain.Reset(); stage.Reset(); rtv.Reset(); dsv.Reset(); csrv.Reset(); dsrv.Reset(); post.Reset(); SizeWindow(); CK(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_UNKNOWN, 0));
        scene = tex(sf, n, D3D11_BIND_RENDER_TARGET | readable); depth = tex(DXGI_FORMAT_R24G8_TYPELESS, n, D3D11_BIND_DEPTH_STENCIL | readable); plain = tex(sf, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE); stage = tex(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
        CK(dev->CreateRenderTargetView(scene.Get(), nullptr, &rtv)); CK(dev->CreateShaderResourceView(scene.Get(), nullptr, &csrv)); CK(dev->CreateShaderResourceView(n > 1 ? plain.Get() : scene.Get(), nullptr, &post)); CK(dev->CreateDepthStencilView(depth.Get(), &dd, &dsv)); CK(dev->CreateShaderResourceView(depth.Get(), &rd, &dsrv)); vp = {0, 0, (float)W, (float)H, 0, 1}; printf("resized to %ux%u\n", W, H); }; const double start = Now(); const Plan plan{UINT64(seconds * 120)}; UINT64 frame = 0;
    ComPtr<ID3D11InfoQueue> info; dev.As(&info); printf("DX11 debug layer=%s\n", info ? "on" : "off"); if (info) info->SetMessageCountLimit(4096); std::map<int, std::pair<std::string, UINT64>> said;
    auto drain = [&] { if (!info) return; for (UINT64 i = 0, k = info->GetNumStoredMessages(); i < k; ++i) { SIZE_T z = 0; info->GetMessage(i, nullptr, &z); std::vector<char> b(z); auto* m = (D3D11_MESSAGE*)b.data(); if (FAILED(info->GetMessage(i, m, &z)) || m->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue; auto& s = said[int(m->ID)]; if (!s.second++) s.first = std::string(m->Severity == 0 ? "CORRUPTION: " : m->Severity == 1 ? "ERROR: " : "WARNING: ") + m->pDescription; } info->ClearStoredMessages(); };
    ComPtr<ID3D11VertexShader> lightvs; ComPtr<ID3D11PixelShader> lightps, copyps, brightps, hps, vps, lumps, lastps; struct GT { ComPtr<ID3D11Texture2D> t; ComPtr<ID3D11RenderTargetView> r; ComPtr<ID3D11ShaderResourceView> s; UINT w, h; } half1, half2, qa, qb, one; ComPtr<ID3D11Texture2D> hstage, gstage;
    if (g_glow) { auto b = C(kGlow, "lightvs", "vs_5_0"); CK(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &lightvs)); const auto p = [&](const char* e, ComPtr<ID3D11PixelShader>& o) { auto x = C(kGlow, e, "ps_5_0"); CK(dev->CreatePixelShader(x->GetBufferPointer(), x->GetBufferSize(), nullptr, &o)); }; p("lightps", lightps); p("copyps", copyps); p("brightps", brightps); p("hps", hps); p("vps", vps); p("lumps", lumps); p("lastps", lastps);
        const auto mk = [&](GT& g, UINT w, UINT h, DXGI_FORMAT f) { g.w = w; g.h = h; D3D11_TEXTURE2D_DESC d{w, h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0}; CK(dev->CreateTexture2D(&d, nullptr, &g.t)); CK(dev->CreateRenderTargetView(g.t.Get(), nullptr, &g.r)); CK(dev->CreateShaderResourceView(g.t.Get(), nullptr, &g.s)); };
        mk(half1, W / 2, H / 2, DXGI_FORMAT_R16G16B16A16_FLOAT); mk(half2, W / 2, H / 2, DXGI_FORMAT_R16G16B16A16_FLOAT); mk(qa, W / 4, H / 4, DXGI_FORMAT_R16G16B16A16_FLOAT); mk(qb, W / 4, H / 4, DXGI_FORMAT_R16G16B16A16_FLOAT); mk(one, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT);
        D3D11_TEXTURE2D_DESC d{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0}; CK(dev->CreateTexture2D(&d, nullptr, &hstage)); d.Width = W / 2; d.Height = H / 2; CK(dev->CreateTexture2D(&d, nullptr, &gstage)); }
    ComPtr<ID3D11DeviceContext> im = c, rec; if (g_o.defer) CK(dev->CreateDeferredContext(0, &rec)); auto lb = C(kShaders, "leafps", "ps_5_0"); ComPtr<ID3D11PixelShader> leaf; CK(dev->CreatePixelShader(lb->GetBufferPointer(), lb->GetBufferSize(), nullptr, &leaf));
    ComPtr<ID3D11BlendState> cover; { D3D11_BLEND_DESC a{}; a.AlphaToCoverageEnable = n > 1; a.RenderTarget[0].RenderTargetWriteMask = 15; CK(dev->CreateBlendState(&a, &cover)); }
    ComPtr<ID3D11Query> occ; { D3D11_QUERY_DESC q{D3D11_QUERY_OCCLUSION, 0}; CK(dev->CreateQuery(&q, &occ)); }
    UINT64 thz = 1; ComPtr<ID3D12Device> td; ComPtr<ID3D12CommandAllocator> ta; ComPtr<ID3D12GraphicsCommandList> tl; if (g_o.trace) { CK(D3D12CreateDevice(chosen.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&td))); ComPtr<ID3D12CommandQueue> tq; D3D12_COMMAND_QUEUE_DESC qd{}; CK(td->CreateCommandQueue(&qd, IID_PPV_ARGS(&tq))); tq->GetTimestampFrequency(&thz); CK(td->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ta))); CK(td->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ta.Get(), nullptr, IID_PPV_ARGS(&tl))); trace::Install(tl.Get()); trace11::Install(dev.Get(), im.Get()); }
    constexpr int TQ = 8; ComPtr<ID3D11Query> tj[TQ], tt[TQ][3]; if (g_o.times) for (int i = 0; i < TQ; ++i) { D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}; CK(dev->CreateQuery(&q, &tj[i])); q.Query = D3D11_QUERY_TIMESTAMP; for (auto& x : tt[i]) CK(dev->CreateQuery(&q, &x)); }
    auto kept = [&](UINT64 k) { return k > plan.end * 6 / 10 && !plan.Count(k) && !plan.Shot(k) && !(k && (plan.Count(k - 1) || plan.Shot(k - 1))); };
    auto pm = C(kShaders, "mark", "ps_5_0"); ComPtr<ID3D11PixelShader> markps; CK(dev->CreatePixelShader(pm->GetBufferPointer(), pm->GetBufferSize(), nullptr, &markps)); auto mcb = buffer(64, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr);
    ComPtr<ID3D11ShaderResourceView> hmat[16]; if (g_heavy) for (auto& v : hmat) { ComPtr<ID3D11Texture2D> m; D3D11_TEXTURE2D_DESC md{64, 64, 0, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}; CK(dev->CreateTexture2D(&md, nullptr, &m)); CK(dev->CreateShaderResourceView(m.Get(), nullptr, &v)); }
    std::vector<ComPtr<ID3D11Buffer>> fpool, opool; if (g_pool) { for (int i = 0; i < 7; ++i) fpool.push_back(buffer(sizeof(FrameCB), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr)); for (UINT i = 0; i < g_pool; ++i) opool.push_back(buffer(sizeof(ObjectCB), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr)); } size_t opi = 0; const auto turn = [&] { if (g_pool) ocb = opool[opi++ % g_pool]; };
    double hv0 = 0, hvsum = 0; for (; Pump() && frame < plan.end; ++frame) {
        if (WantSize(frame)) { printf("frame=%llu ", frame); resize(g_rw, g_rh); }
        EdgeCheck();
        if (g_remake && frame == g_remake) { c->ClearState(); c->Flush(); sd.Width = W; sd.Height = H; const double r0 = Now(); IDXGISwapChain1* raw = sc.Detach(); const ULONG left = raw->Release(); const double r1 = Now(); const HRESULT h = fac->CreateSwapChainForHwnd(dev.Get(), g_wnd, &sd, nullptr, nullptr, &sc); printf("REMAKE frame=%llu let go in %.0f ms, %lu left, new picture 0x%08X\n", frame, (r1 - r0) * 1000, left, (unsigned)h); CK(h); }
        if (g_o.trace) { trace::armed = trace11::armed = kept(frame) && frame % 8 == 0; trace11::frame = frame; if (trace11::armed) { trace11::Mine k; k.frame = frame; k.cpu = trace11::Qpc(); D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP, 0}; for (auto& x : k.q) CK(dev->CreateQuery(&q, &x)); im->End(k.q[0].Get()); trace11::marks.push_back(std::move(k)); } } const int ti = int(frame % TQ); if (g_o.times) { { g_t.Frame(kept(frame)); sampler::Frame(kept(frame)); } if (frame >= TQ) { D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{}; UINT64 v[3]{}; bool ok = im->GetData(tj[ti].Get(), &dj, sizeof dj, 0) == S_OK; for (int i = 0; i < 3; ++i) ok &= im->GetData(tt[ti][i].Get(), &v[i], 8, 0) == S_OK; if (ok && !dj.Disjoint && kept(frame - TQ)) { g_t.scene.push_back((v[1] - v[0]) * 1000.0 / dj.Frequency); g_t.mid.push_back((v[2] - v[1]) * 1000.0 / dj.Frequency); } } im->Begin(tj[ti].Get()); im->End(tt[ti][0].Get()); }
        if (g_heavy) { if (frame % 240 == 0) { const double n1 = Now(); if (frame) printf("HEAVY frame=%llu ms=%.3f fps=%.1f drawing_ms=%.3f\n", frame, (n1 - hv0) * 1000 / 240, 240 / (n1 - hv0), hvsum * 1000 / 240); hv0 = n1; hvsum = 0; } } const double hvs = Now(); if (g_pool) fcb = fpool[frame % 7]; Drive(frame); const FrameCB f = Camera(FrameTime(frame)); char fbytes[sizeof f]; write(fcb.Get(), fbytes, FrameBytes(f, fbytes)); const float farz = g_o.revz ? 0.f : 1.f; if (g_o.defer) { c = rec; write(fcb.Get(), fbytes, FrameBytes(f, fbytes)); }
        static Heads11 hd; if (g_headmode && !hd.hvs) hd.Make(dev.Get(), sf); if (g_headmode && g_headshadow) hd.Shadow(c.Get(), vp);
        c->ClearRenderTargetView(rtv.Get(), kSky); c->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, farz, 0);
        const D3D11_VIEWPORT svp = g_ribbon ? rib::Draw11::Port(frame) : vp; if (g_ribbon && !rib::g_draw.vs) rib::g_draw.Make(dev.Get(), sf); c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get()); c->RSSetViewports(1, &svp); c->RSSetState(rs.Get()); c->OMSetDepthStencilState(on.Get(), g_o.stencil ? 7 : 0); c->OMSetBlendState(nullptr, nullptr, ~0u);
        const UINT stride = sizeof(Vtx), zero = 0; c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero); c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0); c->IASetInputLayout(layout.Get()); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Buffer* cbs[]{fcb.Get(), ocb.Get()}; c->VSSetShader(vs.Get(), nullptr, 0); c->PSSetShader(ps.Get(), nullptr, 0); c->VSSetConstantBuffers(0, 2, cbs); c->PSSetConstantBuffers(0, 2, cbs);
        const bool ask = g_o.query && !g_o.defer && plan.Count(frame);
        for (auto& o : g_objects) { const size_t oi = &o - g_objects.data(); const bool leafy = g_o.a2c && oi % 3 == 1, timed = ask && oi == 0; if (ask && oi == 90) c->Begin(occS.Get()); if (ask && oi == 111) c->End(occS.Get());
            if (g_disturb && oi == 100 && frame >= 1000 && (frame < 1200 || g_disturb == 4 || (g_disturb == 5 && frame < 8500 && (frame - 1000) % 1500 < 200))) { /* 5: disturbance 1 again every 1,500 pictures, five times */ // pictures 1000-1199: extra reads of the unfinished scene, another number each picture
                static const int vary[6]{0, 1, 2, 0, 2, 1}; int burst = 0; if (g_disturb == 4) { UINT64 f0 = frame - 1000; for (int len = 8; len <= 20; ++len) { if (f0 < UINT64(len)) { burst += int(f0) + 1; break; } burst += len; f0 -= len; if (f0 < 90) break; f0 -= 90; } } /* 4: bursts of 8 to 20 pictures with one more copy each picture, 90 steady pictures after each; the count never falls */ const int times = g_disturb == 4 ? burst : g_disturb == 2 ? int(frame - 999) : vary[frame % 6];
                static ComPtr<ID3D11Texture2D> bit; if (!bit) { D3D11_TEXTURE2D_DESC td{8, 8, 1, 1, sf, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}; CK(dev->CreateTexture2D(&td, nullptr, &bit)); }
                if (g_disturb == 1 || g_disturb == 5) { c->OMSetDepthStencilState(off.Get(), 0); c->IASetInputLayout(nullptr); c->VSSetShader(full.Get(), nullptr, 0); c->PSSetShader(copyps.Get(), nullptr, 0); c->PSSetSamplers(0, 1, smp.GetAddressOf()); const D3D11_VIEWPORT v1{0, 0, 1, 1, 0, 1};
                    for (int t = 0; t < times; ++t) { c->PSSetShaderResources(0, 2, none); c->OMSetRenderTargets(1, one.r.GetAddressOf(), nullptr); c->RSSetViewports(1, &v1); c->PSSetShaderResources(0, 1, post.GetAddressOf()); c->Draw(3, 0); }
                    c->PSSetShaderResources(0, 2, none); c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get()); c->RSSetViewports(1, &vp); c->OMSetDepthStencilState(on.Get(), 0); c->IASetInputLayout(layout.Get()); c->VSSetShader(vs.Get(), nullptr, 0); c->PSSetShader(ps.Get(), nullptr, 0); }
                else for (int t = 0; t < times; ++t) { const D3D11_BOX b8{0, 0, 0, 8, 8, 1}; c->CopySubresourceRegion(bit.Get(), 0, 0, 0, 0, scene.Get(), 0, &b8); } }
            if (g_o.midread && oi == 100) { if (ask) c->Begin(occE.Get()); c->OMSetRenderTargets(0, nullptr, nullptr); c->PSSetShaderResources(5, 1, dsrv.GetAddressOf()); c->PSSetShaderResources(5, 1, none); if (ask) c->End(occE.Get()); c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get()); }
            if (leafy) { c->OMSetBlendState(cover.Get(), nullptr, ~0u); c->PSSetShader(leaf.Get(), nullptr, 0); } if (timed) c->Begin(occ.Get());
            if (g_pool) { turn(); c->VSSetConstantBuffers(1, 1, ocb.GetAddressOf()); c->PSSetConstantBuffers(1, 1, ocb.GetAddressOf()); } write(ocb.Get(), &o.cb, sizeof o.cb); c->DrawIndexed(g_mesh[o.mesh].count, g_mesh[o.mesh].first, g_mesh[o.mesh].base); for (UINT hv = 0; hv < g_heavy; ++hv) { if (hv % 4 == 0) { c->PSSetShaderResources(3, 1, hmat[(oi + hv / 4) % 16].GetAddressOf()); c->PSSetSamplers(3, 1, smp.GetAddressOf()); } if (hv % 2 == 0) { turn(); write(ocb.Get(), &o.cb, sizeof o.cb); } c->VSSetConstantBuffers(1, 1, ocb.GetAddressOf()); c->DrawIndexed(6, g_mesh[o.mesh].first + 6 * (hv % 2), g_mesh[o.mesh].base); }
            if (timed) c->End(occ.Get()); if (leafy) { c->OMSetBlendState(nullptr, nullptr, ~0u); c->PSSetShader(ps.Get(), nullptr, 0); } }
        if (g_ribbon) { rib::g_draw.Draw(c.Get(), fcb.Get(), frame); c->OMSetDepthStencilState(on.Get(), 0); }
        else if (g_headmode) { hd.Draw(c.Get(), scene.Get(), rtv.Get(), dsv.Get(), vp, frame); c->OMSetDepthStencilState(on.Get(), 0); c->RSSetState(rs.Get()); }
        else if (g_arrows || g_fullpasses || g_labels) { static ComPtr<ID3D11VertexShader> avs, f4vs; static ComPtr<ID3D11PixelShader> aps, sps; static ComPtr<ID3D11Buffer> acb; static ComPtr<ID3D11ShaderResourceView> pics[16], copyv; static ComPtr<ID3D11Texture2D> copyt; static ComPtr<ID3D11DepthStencilState> none_ds;
            if (!avs) { auto b = C(kArrow, "arrowvs", "vs_5_0"); CK(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &avs)); b = C(kArrow, "full4vs", "vs_5_0"); CK(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &f4vs)); b = C(kArrow, "arrowps", "ps_5_0"); CK(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &aps)); b = C(kArrow, "samepx", "ps_5_0"); CK(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &sps));
                acb = buffer(32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, nullptr); D3D11_DEPTH_STENCIL_DESC nd{}; CK(dev->CreateDepthStencilState(&nd, &none_ds));
                for (int k = 0; k < 16; ++k) { std::vector<uint32_t> px(64 * 64); for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) { const int v = 170 + ((x / 8 + y / 8 + k) % 2) * 60; px[size_t(y) * 64 + x] = 0xFF000000u | uint32_t(v / 3) << 16 | uint32_t(v) << 8 | uint32_t(v); } D3D11_TEXTURE2D_DESC td{64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0}; D3D11_SUBRESOURCE_DATA sd0{px.data(), 256, 0}; ComPtr<ID3D11Texture2D> t; CK(dev->CreateTexture2D(&td, &sd0, &t)); CK(dev->CreateShaderResourceView(t.Get(), nullptr, &pics[k])); }
                copyt = tex(sf, 1, g_plaincopy ? D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE); CK(dev->CreateShaderResourceView(copyt.Get(), nullptr, &copyv)); }
            c->IASetInputLayout(nullptr); c->OMSetDepthStencilState(none_ds.Get(), 0); c->OMSetBlendState(nullptr, nullptr, ~0u); c->PSSetSamplers(0, 1, smp.GetAddressOf());
            if (g_fullpasses) for (int k = 0; k < 2; ++k) { c->OMSetRenderTargets(0, nullptr, nullptr); c->PSSetShaderResources(0, 2, none); c->CopyResource(copyt.Get(), scene.Get()); c->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get()); c->RSSetViewports(1, &vp); c->PSSetShader(sps.Get(), nullptr, 0); c->PSSetShaderResources(0, 1, copyv.GetAddressOf()); c->IASetPrimitiveTopology(k ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(k ? f4vs.Get() : full.Get(), nullptr, 0); c->Draw(k ? 4 : 3, 0); }
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); c->VSSetShader(avs.Get(), nullptr, 0); c->PSSetShader(aps.Get(), nullptr, 0); c->VSSetConstantBuffers(3, 1, acb.GetAddressOf()); c->PSSetConstantBuffers(3, 1, acb.GetAddressOf());
            for (int k = 0; k < g_labels; ++k) { const float v[8]{20.f + float(k % 100) * 15.6f, 330.f + float(k / 100) * 26.f, 5.f, 0.2f * float(k % 9), float(W), float(H), 0, 0.6f}; write(acb.Get(), v, 32); c->PSSetShaderResources(0, 1, pics[k % 16].GetAddressOf()); c->Draw(4, 0); }
            if (g_arrows) for (int k = 0; k < 14; ++k) { const Arrow a = ArrowAt(k, frame, W, H); const float v[8]{a.x, a.y, a.r, a.a, float(W), float(H), 0, 0.9f}; write(acb.Get(), v, 32); c->PSSetShaderResources(0, 1, pics[k].GetAddressOf()); c->Draw(4, 0); }
            c->PSSetShaderResources(0, 2, none); c->OMSetDepthStencilState(on.Get(), 0); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); }
        if (g_glow && !g_nolights) { ID3D11Buffer* none0 = nullptr; const UINT z0 = 0; c->IASetInputLayout(nullptr); c->IASetVertexBuffers(0, 1, &none0, &z0, &z0); c->VSSetShader(lightvs.Get(), nullptr, 0); c->PSSetShader(lightps.Get(), nullptr, 0); c->VSSetConstantBuffers(0, 1, fcb.GetAddressOf()); c->Draw(240 * 6, 0); }
        if (ask) { UINT64 k = 0; HRESULT h; while ((h = c->GetData(occ.Get(), &k, sizeof k, 0)) == S_FALSE) Sleep(0); UINT64 e = 0, sp = 0; if (g_o.midread) while (c->GetData(occE.Get(), &e, 8, 0) == S_FALSE) Sleep(0); while (c->GetData(occS.Get(), &sp, 8, 0) == S_FALSE) Sleep(0); printf("occlusion query frame=%llu floor=%llu objects_90_to_110=%llu empty_around_a_read=%llu hr=0x%X\n", frame, k, sp, e, (unsigned)h); }
        if (g_o.trace && trace11::armed) im->End(trace11::marks.back().q[1].Get()); if (g_o.times) im->End(tt[ti][1].Get()); c->OMSetRenderTargets(0, nullptr, nullptr);
        if (g_o.defer) { ComPtr<ID3D11CommandList> cl; CK(rec->FinishCommandList(FALSE, &cl)); c = im; c->ExecuteCommandList(cl.Get(), FALSE); c->RSSetViewports(1, &vp); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); }
        if (g_o.after) { c->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr); c->RSSetViewports(1, &vp); c->RSSetState(rs.Get()); c->OMSetDepthStencilState(off.Get(), 0); c->OMSetBlendState(blend.Get(), nullptr, ~0u); c->IASetInputLayout(nullptr); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); c->VSSetShader(bar.Get(), nullptr, 0); c->PSSetShader(barps.Get(), nullptr, 0); c->Draw(4, 0); c->OMSetBlendState(nullptr, nullptr, ~0u); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->OMSetRenderTargets(0, nullptr, nullptr); }
        if (n > 1 && !g_o.nosrv && plan.Count(frame)) {
            const UINT z[4]{}; c->ClearUnorderedAccessViewUint(uav.Get(), z); ID3D11ShaderResourceView* s[2]{csrv.Get(), dsrv.Get()}; ID3D11UnorderedAccessView* nu = nullptr;
            c->CSSetShaderResources(0, 2, s); c->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr); c->CSSetShader(cs.Get(), nullptr, 0); c->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
            c->CSSetShaderResources(0, 2, none); c->CSSetUnorderedAccessViews(0, 1, &nu, nullptr); c->CopyResource(rb.Get(), ub.Get());
            D3D11_MAPPED_SUBRESOURCE m; CK(c->Map(rb.Get(), 0, D3D11_MAP_READ, 0, &m)); Report("DX11", n, frame, (UINT*)m.pData); c->Unmap(rb.Get(), 0);
            if (g_o.stencil) { ComPtr<ID3D11ShaderResourceView> sv; auto x = rd; x.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT; CK(dev->CreateShaderResourceView(depth.Get(), &x, &sv)); c->ClearUnorderedAccessViewUint(uav.Get(), z); c->CSSetShaderResources(0, 1, sv.GetAddressOf()); c->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr); c->CSSetShader(stencs.Get(), nullptr, 0); c->Dispatch((W + 7) / 8, (H + 7) / 8, 1); c->CSSetShaderResources(0, 2, none); c->CSSetUnorderedAccessViews(0, 1, &nu, nullptr); c->CopyResource(rb.Get(), ub.Get()); CK(c->Map(rb.Get(), 0, D3D11_MAP_READ, 0, &m)); const UINT* k = (UINT*)m.pData; printf("DX11 stencil frame=%llu samples_differ=%u is_7=%u other=%u\n", frame, k[0], k[1], k[2]); c->Unmap(rb.Get(), 0); }
        }
        if (n > 1) c->ResolveSubresource(plain.Get(), 0, scene.Get(), 0, sf);
        ComPtr<ID3D11Texture2D> back; CK(sc->GetBuffer(0, IID_PPV_ARGS(&back))); ComPtr<ID3D11RenderTargetView> brtv; CK(dev->CreateRenderTargetView(back.Get(), nullptr, &brtv));
        c->OMSetRenderTargets(1, brtv.GetAddressOf(), nullptr); c->RSSetState(rs2.Get()); c->OMSetDepthStencilState(off.Get(), 0); c->IASetInputLayout(nullptr);
        if (g_glow) { c->OMSetBlendState(nullptr, nullptr, ~0u); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(full.Get(), nullptr, 0); c->PSSetSamplers(0, 1, smp.GetAddressOf());
            const auto pass = [&](GT& to, ID3D11ShaderResourceView* from, ID3D11PixelShader* s) { c->PSSetShaderResources(0, 2, none); static ComPtr<ID3D11UnorderedAccessView> uv; if (rib::g_uav && !uv) { ComPtr<ID3D11Buffer> ub; const D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0}; CK(dev->CreateBuffer(&bd, nullptr, &ub)); D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 4; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW; CK(dev->CreateUnorderedAccessView(ub.Get(), &ud, &uv)); } if (rib::g_uav) c->OMSetRenderTargetsAndUnorderedAccessViews(1, to.r.GetAddressOf(), nullptr, 1, 1, uv.GetAddressOf(), nullptr); else c->OMSetRenderTargets(1, to.r.GetAddressOf(), nullptr); const D3D11_VIEWPORT v{0, 0, float(to.w), float(to.h), 0, 1}; c->RSSetViewports(1, &v); c->PSSetShader(s, nullptr, 0); c->PSSetShaderResources(0, 1, &from); c->Draw(3, 0); if (rib::g_uav) { ID3D11UnorderedAccessView* q = nullptr; c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 1, 1, &q); ++(q == uv.Get() ? rib::g_uav_kept : rib::g_uav_lost); if (q) q->Release(); c->OMSetRenderTargets(0, nullptr, nullptr); } };
            pass(half1, post.Get(), copyps.Get()); ID3D11ShaderResourceView* shown = post.Get();
            if (g_ribbon && g_ribafter) { shown = rib::g_draw.After(dev.Get(), c.Get(), fcb.Get(), scene.Get(), dsv.Get(), layout.Get(), rs.Get(), frame); c->RSSetState(rs2.Get()); c->OMSetDepthStencilState(off.Get(), 0); c->IASetInputLayout(nullptr); c->OMSetBlendState(nullptr, nullptr, ~0u); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(full.Get(), nullptr, 0); c->PSSetSamplers(0, 1, smp.GetAddressOf()); pass(half1, shown, copyps.Get()); }
            if (g_place) { // how much the picture the glow is made from changes from one frame to the next (read from the game's own half-size copy, 3 frames later)
                static ComPtr<ID3D11Texture2D> ring[4]; static UINT64 rf[4]{}; static std::vector<float> last; constexpr UINT RW = 320, RH = 160;
                if (!ring[0]) { D3D11_TEXTURE2D_DESC td{}; td.Width = RW; td.Height = RH; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; for (auto& t : ring) CK(dev->CreateTexture2D(&td, nullptr, &t)); }
                const D3D11_BOX bx{(half1.w - RW) / 2, (half1.h - RH) / 2, 0, (half1.w + RW) / 2, (half1.h + RH) / 2, 1}; const int at = int(frame % 4), old = int((frame + 1) % 4);
                c->CopySubresourceRegion(ring[at].Get(), 0, 0, 0, 0, half1.t.Get(), 0, &bx); rf[at] = frame;
                if (rf[old]) { D3D11_MAPPED_SUBRESOURCE r; CK(c->Map(ring[old].Get(), 0, D3D11_MAP_READ, 0, &r)); std::vector<float> now(RW * RH); double sum = 0, dif = 0; for (UINT y = 0; y < RH; ++y) for (UINT x = 0; x < RW; ++x) { const float v = std::min(PackedVector::XMConvertHalfToFloat(((const uint16_t*)((const char*)r.pData + size_t(y) * r.RowPitch))[x * 4 + 1]), 8.f); now[size_t(y) * RW + x] = v; sum += v; if (!last.empty()) dif += std::fabs(v - last[size_t(y) * RW + x]); } c->Unmap(ring[old].Get(), 0); if (!last.empty()) g_place_v.push_back({rf[old], float(100 * dif / (sum + 1e-6))}); last.swap(now); }
            }
            pass(qa, half1.s.Get(), brightps.Get()); for (int k = 0; k < 4; ++k) { pass(qb, qa.s.Get(), hps.Get()); pass(qa, qb.s.Get(), vps.Get()); } pass(one, qa.s.Get(), lumps.Get()); pass(half2, qa.s.Get(), copyps.Get()); pass(half1, half2.s.Get(), copyps.Get());
            c->PSSetShaderResources(0, 2, none); c->OMSetRenderTargets(1, brtv.GetAddressOf(), nullptr); c->RSSetViewports(1, &vp); c->PSSetShader(g_ribalpha ? tone.Get() : lastps.Get(), nullptr, 0); ID3D11ShaderResourceView* two[2]{shown, half1.s.Get()}; c->PSSetShaderResources(0, 2, two); c->Draw(3, 0); c->PSSetShaderResources(1, 1, none); if (g_glide) gld::g_draw.Draw(c.Get(), frame);
            if (g_place) { // the finished screen, every picture, read 3 pictures later: change from the picture before (mean, worst 32x32 tile), distance from picture 990, brightness; green, of 255
                static ComPtr<ID3D11Texture2D> sr[4]; static UINT64 sf4[4]{}; static std::vector<uint8_t> prev, ref; if (!sr[0]) { D3D11_TEXTURE2D_DESC td{}; back->GetDesc(&td); td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.MiscFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; for (auto& t : sr) CK(dev->CreateTexture2D(&td, nullptr, &t)); }
                const int at = int(frame % 4), old = int((frame + 1) % 4); c->CopyResource(sr[at].Get(), back.Get()); sf4[at] = frame;
                if (sf4[old] >= 900) { D3D11_MAPPED_SUBRESOURCE r; CK(c->Map(sr[old].Get(), 0, D3D11_MAP_READ, 0, &r)); std::vector<uint8_t> now(size_t(W) * H * 4); for (UINT y = 0; y < H; ++y) memcpy(now.data() + size_t(y) * W * 4, (const char*)r.pData + size_t(y) * r.RowPitch, size_t(W) * 4); c->Unmap(sr[old].Get(), 0);
                    if (sf4[old] == 990) ref = now;
                    if (!prev.empty()) { double sum = 0, lev = 0, away = 0; float worst = 0; for (UINT ty = 0; ty + 32 <= H; ty += 32) for (UINT tx = 0; tx + 32 <= W; tx += 32) { int s = 0; for (UINT y = ty; y < ty + 32; ++y) { const uint8_t *p = &now[(size_t(y) * W + tx) * 4 + 1], *q = &prev[(size_t(y) * W + tx) * 4 + 1], *z = ref.empty() ? p : &ref[(size_t(y) * W + tx) * 4 + 1]; for (int x = 0; x < 128; x += 4) { s += abs(p[x] - q[x]); lev += p[x]; away += abs(p[x] - z[x]); } } sum += s; worst = std::max(worst, s / 1024.f); }
                        const double k = double(H / 32) * (W / 32) * 1024; g_screen_v.push_back({sf4[old], float(sum / k), worst, float(away / k), float(lev / k)}); if (sf4[old] > 990 && worst > g_worst_tile) { g_worst_tile = worst; g_worst_frame = sf4[old]; g_worst[0] = prev; g_worst[1] = now; } }
                    prev.swap(now); } }
            if (g_ribbon) rib::g_draw.Read(c.Get(), scene.Get(), back.Get(), frame);
            if (g_glide && frame >= gld::kAt && frame < gld::kAt + gld::kN) { c->CopyResource(stage.Get(), back.Get()); D3D11_MAPPED_SUBRESOURCE d; CK(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &d)); gld::g_read.Read((const uint8_t*)d.pData, d.RowPitch, frame); c->Unmap(stage.Get(), 0); }
            if ((g_arrows || g_fullpasses) && frame >= g_am.kAt && frame < g_am.kAt + g_am.kN) { c->CopyResource(stage.Get(), back.Get()); D3D11_MAPPED_SUBRESOURCE d; CK(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &d));
                ArrowRead((const uint8_t*)d.pData, d.RowPitch, frame);
                c->Unmap(stage.Get(), 0); }
            if (!g_ribbon && !g_arrows && !g_fullpasses && g_meter.On(frame)) { c->CopyResource(hstage.Get(), scene.Get()); c->CopyResource(gstage.Get(), half1.t.Get()); c->CopyResource(stage.Get(), back.Get()); D3D11_MAPPED_SUBRESOURCE a, b, d; CK(c->Map(hstage.Get(), 0, D3D11_MAP_READ, 0, &a)); CK(c->Map(gstage.Get(), 0, D3D11_MAP_READ, 0, &b)); CK(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &d)); const XMMATRIX m = XMLoadFloat4x4(&f.viewproj);
                const auto fr = [](float x) { return x - std::floor(x); }; const auto hf = [](const D3D11_MAPPED_SUBRESOURCE& r, int x, int y) { return double(PackedVector::XMConvertHalfToFloat(((const uint16_t*)((const char*)r.pData + size_t(y) * r.RowPitch))[x * 4 + 1])); };
                for (int i = 0; i < 240; ++i) { const XMVECTOR q = XMVector4Transform(XMVectorSet((float(i % 20) - 9.5f) * 1.3f + fr(i * 0.618034f) * 0.9f, 0.05f, 5 + float(i / 20) * 1.7f + fr(i * 0.7548777f) * 1.2f, 1), m); const float w = XMVectorGetW(q); if (w <= 0) continue; const int x = int((XMVectorGetX(q) / w + 1) * W / 2), y = int((1 - XMVectorGetY(q) / w) * H / 2); if (x < 24 || y < 24 || x >= int(W) - 24 || y >= int(H) - 24 || (y > int(H * .9) && x < int(W * .3))) continue;
                    double s[3]{}; int k = 0, g = 0; for (int v = -16; v < 16; ++v) for (int u = -16; u < 16; ++u) { const double hdr = std::min(hf(a, x + u, y + v), 8.0); s[0] += hdr * (1 + hdr * .15) / (1 + hdr * .35); const auto* p = (const uint8_t*)d.pData + size_t(y + v) * d.RowPitch + size_t(x + u) * 4; s[2] += p[1] / 255.; ++k; if (!((u | v) & 1)) { s[1] += hf(b, (x + u) / 2, (y + v) / 2); ++g; } } g_meter.v[i].push_back({s[0] / k, s[1] / g, s[2] / k}); }
                if (g_crops && frame < g_meter.kAt + 6) { constexpr int CW = 240, CH = 135; const int x0 = int(W) / 2 - CW / 2, y0 = int(H) / 2 - CH / 2; BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + CW * CH * 4; ih.biSize = sizeof ih; ih.biWidth = CW; ih.biHeight = -CH; ih.biPlanes = 1; ih.biBitCount = 32; char nm[64]; sprintf_s(nm, "crop-%d.bmp", int(frame - g_meter.kAt)); FILE* cf = nullptr; fopen_s(&cf, nm, "wb"); if (cf) { fwrite(&fh, sizeof fh, 1, cf); fwrite(&ih, sizeof ih, 1, cf); for (int y = 0; y < CH; ++y) for (int x = 0; x < CW; ++x) { const uint8_t* q = (const uint8_t*)d.pData + size_t(y0 + y) * d.RowPitch + size_t(x0 + x) * 4; const uint8_t bgra[4]{q[2], q[1], q[0], 255}; fwrite(bgra, 4, 1, cf); } fclose(cf); } }
                c->Unmap(hstage.Get(), 0); c->Unmap(gstage.Get(), 0); c->Unmap(stage.Get(), 0); }
        } else {
        c->VSSetShader(full.Get(), nullptr, 0); c->PSSetShader(tone.Get(), nullptr, 0); c->PSSetShaderResources(0, 1, post.GetAddressOf()); c->PSSetSamplers(0, 1, smp.GetAddressOf()); c->Draw(3, 0); }
        if (g_o.dread) { const auto inv = InverseOf(f); write(mcb.Get(), &inv, 64); c->PSSetShader(markps.Get(), nullptr, 0); c->PSSetConstantBuffers(2, 1, mcb.GetAddressOf()); c->PSSetShaderResources(1, 1, dsrv.GetAddressOf()); c->Draw(3, 0); c->PSSetShaderResources(1, 1, none); }
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); c->OMSetBlendState(blend.Get(), nullptr, ~0u); c->VSSetShader(bar.Get(), nullptr, 0); c->PSSetShader(barps.Get(), nullptr, 0); for (int k = 0; k < (g_follow ? 12 : 1); ++k) c->Draw(4, 0);
        c->PSSetShaderResources(0, 1, none); const bool shot = plan.Shot(frame) && !g_o.truth, seq = plan.Seq(frame) || g_o.truth;
        if (shot || seq) { c->CopyResource(stage.Get(), back.Get()); D3D11_MAPPED_SUBRESOURCE m; CK(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m)); if (g_o.truth) AddTruth((uint8_t*)m.pData, m.RowPitch); else if (seq) Accumulate((uint8_t*)m.pData, m.RowPitch); else { SaveBmp("backbuffer.bmp", (uint8_t*)m.pData, m.RowPitch, false); Teeth((uint8_t*)m.pData, m.RowPitch); } c->Unmap(stage.Get(), 0); }
        if (!shot && !seq && SnapAt(frame)) { c->CopyResource(stage.Get(), back.Get()); D3D11_MAPPED_SUBRESOURCE m; CK(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m)); KeepSnap(frame, (uint8_t*)m.pData, m.RowPitch, Camera(FrameTime(frame))); c->Unmap(stage.Get(), 0); } if (g_o.trace && trace11::armed) im->End(trace11::marks.back().q[2].Get()); if (g_o.times) { im->End(tt[ti][2].Get()); im->End(tj[ti].Get()); } const double p0 = Now(); hvsum += p0 - hvs; if (g_labels && frame > 900 && frame < 1480) g_cost.push_back((p0 - hvs) * 1000); CK(sc->Present(g_vsync, 0)); if (g_o.times && kept(frame)) g_t.present.push_back((Now() - p0) * 1000); if (shot) SaveScreen(); drain(); Cap();
    }
    ArrowReport(); if (g_glide) gld::g_read.Print(); if (g_ribbon) rib::g_draw.Save(); if (rib::g_uav) printf("GAME_UAV still bound after its draw=%llu lost=%llu\n", rib::g_uav_kept, rib::g_uav_lost);
    if (g_place) { FILE* sfp = nullptr; fopen_s(&sfp, "screen.csv", "wb"); if (sfp) { fputs("frame,mean,tile,away,level\n", sfp); for (auto& q : g_screen_v) fprintf(sfp, "%llu,%.4f,%.3f,%.4f,%.3f\n", q.f, q.mean, q.tile, q.away, q.level); fclose(sfp); } printf("WORST picture %llu: a 32x32 tile changed by %.2f of 255\n", g_worst_frame, g_worst_tile);
        for (int k = 0; k < 2; ++k) if (!g_worst[k].empty()) { BITMAPFILEHEADER fh{}; BITMAPINFOHEADER ih{}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = DWORD(fh.bfOffBits + g_worst[k].size()); ih.biSize = sizeof ih; ih.biWidth = W; ih.biHeight = -LONG(H); ih.biPlanes = 1; ih.biBitCount = 32; for (size_t i = 0; i < g_worst[k].size(); i += 4) std::swap(g_worst[k][i], g_worst[k][i + 2]); FILE* wf = nullptr; fopen_s(&wf, k ? "worst-1.bmp" : "worst-0.bmp", "wb"); if (wf) { fwrite(&fh, sizeof fh, 1, wf); fwrite(&ih, sizeof ih, 1, wf); fwrite(g_worst[k].data(), 1, g_worst[k].size(), wf); fclose(wf); } } }
    if (g_place) { FILE* pf = nullptr; fopen_s(&pf, "place.csv", "wb"); if (pf) { fputs("frame,change_percent\n", pf); for (auto& q : g_place_v) fprintf(pf, "%llu,%.4f\n", q.first, q.second); fclose(pf); } }
    if (g_glow) { std::vector<double> r[3]; for (auto& l : g_meter.v) { if (l.size() < size_t(g_meter.kN)) continue; for (int c2 = 0; c2 < 3; ++c2) { double mean = 0, step = 0; for (size_t k = 0; k < l.size(); ++k) { mean += l[k][c2]; if (k) step += std::fabs(l[k][c2] - l[k - 1][c2]); } r[c2].push_back(100 * (step / double(l.size() - 1)) / (mean / double(l.size()) + 1e-6)); } }
        for (auto& x : r) std::sort(x.begin(), x.end()); if (!r[0].empty()) { const auto q = [&](int c2, double p) { return r[c2][size_t(p * double(r[c2].size() - 1))]; }; printf("GLOW lights=%zu change a picture, median/p90 %%: into the last pass (scene) %.3f/%.3f, glow %.3f/%.3f, out of the last pass %.3f/%.3f\n", r[0].size(), q(0, .5), q(0, .9), q(1, .5), q(1, .9), q(2, .5), q(2, .9)); } else puts("GLOW nothing measured"); }
    printf("DX11 debug-layer distinct warnings/errors=%zu\n", said.size()); for (auto& [id, s] : said) printf("  id=%d times=%llu: %s\n", id, s.second, s.first.substr(0, 400).c_str());
    sampler::Print(); g_t.Print(); CompareLaps(); if (g_o.trace) { Sleep(300); trace11::Print(double(thz)); trace::Print(double(thz)); } ReportSequence(); printf("DX11 samples=%u frames=%llu seconds=%.1f removed=0x%08X\n", n, frame, Now() - start, (unsigned)dev->GetDeviceRemovedReason());
}

ComPtr<IDXGIAdapter1> Pick();
void Dx12(UINT n, double seconds)
{
    ComPtr<ID3D12Debug> dbg; const bool layer = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg))); if (layer) (g_o.nodebug ? (void)0 : dbg->EnableDebugLayer()); if (layer && g_o.gbv && !g_o.nodebug) { ComPtr<ID3D12Debug1> d1; if (SUCCEEDED(dbg.As(&d1))) { d1->SetEnableGPUBasedValidation(TRUE); puts("GPU validation asked for"); } }
    printf("DX12 debug layer=%s\n", layer ? "on" : "not installed");
    ComPtr<IDXGIFactory4> fac; CK(CreateDXGIFactory1(IID_PPV_ARGS(&fac)));
    ComPtr<ID3D12Device> dev; const auto chosen = Pick(); CK(D3D12CreateDevice(chosen.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
    ComPtr<ID3D12InfoQueue> info; dev.As(&info); if (info) info->SetMessageCountLimit(4096);
    struct Said { UINT64 times; int severity; std::string first; }; std::map<int, Said> said;
    auto drain = [&] { if (!info) return; for (UINT64 i = 0, e = info->GetNumStoredMessages(); i < e; ++i) { SIZE_T s = 0; info->GetMessage(i, nullptr, &s); std::vector<char> b(s); auto* m = (D3D12_MESSAGE*)b.data(); if (FAILED(info->GetMessage(i, m, &s)) || m->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue; auto& x = said[m->ID]; if (!x.times++) { x.severity = m->Severity; x.first = m->pDescription; } } info->ClearStoredMessages(); };
    D3D12_COMMAND_QUEUE_DESC qd{}; ComPtr<ID3D12CommandQueue> q; CK(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    DXGI_SWAP_CHAIN_DESC1 sd{W, H, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0}, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_IGNORE, 0};
    ComPtr<IDXGISwapChain1> sc1; CK(fac->CreateSwapChainForHwnd(q.Get(), g_wnd, &sd, nullptr, nullptr, &sc1)); ComPtr<IDXGISwapChain3> sc; CK(sc1.As(&sc));
    constexpr UINT F = 2; ComPtr<ID3D12CommandAllocator> al[F][2]; ComPtr<ID3D12GraphicsCommandList> list[2]; // 0: the scene, 1: resolve, tone pass, bar
    for (auto& a : al) for (auto& b : a) CK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&b)));
    for (int i = 0; i < 2; ++i) { CK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0][i].Get(), nullptr, IID_PPV_ARGS(&list[i]))); list[i]->Close(); }
    ComPtr<ID3D12Fence> fence; CK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))); UINT64 fv = 0, at[F]{}; HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto wait = [&](UINT64 v) { if (fence->GetCompletedValue() < v) { fence->SetEventOnCompletion(v, ev); WaitForSingleObject(ev, INFINITE); } };
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, uv{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}; D3D12_ROOT_PARAMETER rp[5]{}; rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[4].Descriptor.ShaderRegister = 2;
    rp[0].ParameterType = rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].Descriptor.ShaderRegister = 1; rp[2].ParameterType = rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[2].DescriptorTable = {1, &srv}; rp[3].DescriptorTable = {1, &uv};
    D3D12_STATIC_SAMPLER_DESC ss{}; ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; ss.MaxLOD = 100;
    D3D12_ROOT_SIGNATURE_DESC rsd{5, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}; ComPtr<ID3DBlob> sb, eb; CK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sb, &eb));
    ComPtr<ID3D12RootSignature> root; CK(dev->CreateRootSignature(0, sb->GetBufferPointer(), sb->GetBufferSize(), IID_PPV_ARGS(&root)));
    const D3D12_INPUT_ELEMENT_DESC il[]{{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    if (g_ribbon) g_dsten = true; const DXGI_FORMAT dsf = g_dsten ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT;
    auto pipe = [&](const char* v, const char* p, UINT s, DXGI_FORMAT rt, bool world, bool blend) {
        auto a = C(kShaders, v, "vs_5_0"), b = C(kShaders, p, "ps_5_0"); D3D12_GRAPHICS_PIPELINE_STATE_DESC d{}; d.pRootSignature = root.Get(); d.VS = {a->GetBufferPointer(), a->GetBufferSize()}; d.PS = {b->GetBufferPointer(), b->GetBufferSize()};
        auto& t = d.BlendState.RenderTarget[0]; t.RenderTargetWriteMask = 15; if (blend) t = {TRUE, FALSE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, 15};
        d.SampleMask = ~0u; d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; d.RasterizerState.DepthClipEnable = TRUE; d.RasterizerState.MultisampleEnable = s > 1;
        if (world) { d.InputLayout = {il, 2}; d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; d.DepthStencilState.DepthFunc = g_o.revz ? D3D12_COMPARISON_FUNC_GREATER : D3D12_COMPARISON_FUNC_LESS; d.DSVFormat = dsf; }
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; d.NumRenderTargets = 1; d.RTVFormats[0] = rt; d.SampleDesc.Count = s; ComPtr<ID3D12PipelineState> o; CK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&o))); return o; };
    const DXGI_FORMAT hdr = g_o.fmt == 8 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT; auto marker = pipe("full", "mark", 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, false); g_moved = true; auto world2 = pipe("vs", "ps", n, hdr, true, false); g_moved = false; double hv0 = Now(), hvsum = 0; /* pool on DX12: the camera sits 16 bytes further in its block every other frame */ auto world = pipe("vs", "ps", n, hdr, true, false), tone = pipe("full", g_ribalpha ? "tonea" : "tone", 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, false), bar = pipe("bar", "barps", 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, true);
    ComPtr<ID3D12PipelineState> count; { auto b = C(kCount, "cs", "cs_5_0"); D3D12_COMPUTE_PIPELINE_STATE_DESC d{}; d.pRootSignature = root.Get(); d.CS = {b->GetBufferPointer(), b->GetBufferSize()}; CK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&count))); }
    auto res = [&](D3D12_HEAP_TYPE h, D3D12_RESOURCE_DESC d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* cv) { D3D12_HEAP_PROPERTIES p{}; p.Type = h; ComPtr<ID3D12Resource> r; CK(dev->CreateCommittedResource(&p, D3D12_HEAP_FLAG_NONE, &d, s, cv, IID_PPV_ARGS(&r))); return r; };
    auto bufd = [](UINT64 size, D3D12_RESOURCE_FLAGS f = D3D12_RESOURCE_FLAG_NONE) { D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = d.DepthOrArraySize = d.MipLevels = 1; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = f; return d; };
    auto texd = [](DXGI_FORMAT f, UINT s, D3D12_RESOURCE_FLAGS fl) { D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = W; d.Height = H; d.DepthOrArraySize = d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = s; d.Flags = fl; return d; };
    const UINT vsize = UINT(g_v.size() * sizeof(Vtx)), isize = UINT(g_i.size() * 2); auto geo = res(D3D12_HEAP_TYPE_UPLOAD, bufd(vsize + isize), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    { char* p; CK(geo->Map(0, nullptr, (void**)&p)); memcpy(p, g_v.data(), vsize); memcpy(p + vsize, g_i.data(), isize); geo->Unmap(0, nullptr); }
    const D3D12_VERTEX_BUFFER_VIEW vbv{geo->GetGPUVirtualAddress(), vsize, sizeof(Vtx)}; const D3D12_INDEX_BUFFER_VIEW ibv{geo->GetGPUVirtualAddress() + vsize, isize, DXGI_FORMAT_R16_UINT};
    ComPtr<ID3D12Resource> cbuf[F]; char* cmap[F]; for (UINT i = 0; i < F; ++i) { cbuf[i] = res(D3D12_HEAP_TYPE_UPLOAD, bufd(256 * (OBJECTS + 3)), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr); CK(cbuf[i]->Map(0, nullptr, (void**)&cmap[i])); }
    D3D12_CLEAR_VALUE cc{}; cc.Format = hdr; memcpy(cc.Color, kSky, 16); D3D12_CLEAR_VALUE dc{}; dc.Format = dsf; dc.DepthStencil.Depth = g_o.revz ? 0.f : 1.f;
    // The newer creation call takes a layout: used for the depths that only the newer barrier call moves (trans7).
    ComPtr<ID3D12Device10> dev10; ComPtr<ID3D12GraphicsCommandList7> l7[2]; if (g_o.trans7) { D3D12_FEATURE_DATA_D3D12_OPTIONS12 o{}; dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o, sizeof o); const HRESULT a = dev.As(&dev10), b = list[0].As(&l7[0]), e = list[1].As(&l7[1]); printf("enhanced barriers supported=%d device10=0x%X list7=0x%X/0x%X\n", o.EnhancedBarriersSupported, (unsigned)a, (unsigned)b, (unsigned)e); if (!o.EnhancedBarriersSupported || a || b || e) exit(5); }
    auto dres = [&](D3D12_RESOURCE_DESC d, D3D12_RESOURCE_STATES st, D3D12_BARRIER_LAYOUT lay, const D3D12_CLEAR_VALUE* cv) { if (!g_o.trans7 || g_o.common) return res(D3D12_HEAP_TYPE_DEFAULT, d, g_o.common ? D3D12_RESOURCE_STATE_COMMON : st, cv); D3D12_HEAP_PROPERTIES p{}; p.Type = D3D12_HEAP_TYPE_DEFAULT; D3D12_RESOURCE_DESC1 e{}; memcpy(&e, &d, sizeof d); ComPtr<ID3D12Resource> r; CK(dev10->CreateCommittedResource3(&p, D3D12_HEAP_FLAG_NONE, &e, lay, cv, nullptr, 0, nullptr, IID_PPV_ARGS(&r))); return r; };
    auto place = [&](int which, UINT k) { if (!g_o.own) return; ComPtr<ID3D12GraphicsCommandList1> x; CK(list[which].As(&x)); D3D12_SAMPLE_POSITION at[16]{}; if (k) x->SetSamplePositions(k, 1, at); else x->SetSamplePositions(0, 0, nullptr); }; // own=1: the samples placed by this game itself, by the book
    struct Mv { ID3D12Resource* r; D3D12_RESOURCE_STATES a, b; };
    auto dmove = [&](int which, std::vector<Mv> v) { if (!g_o.trans7) { std::vector<D3D12_RESOURCE_BARRIER> b; for (auto& m : v) { D3D12_RESOURCE_BARRIER x{}; x.Transition = {m.r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, m.a, m.b}; b.push_back(x); } list[which]->ResourceBarrier((UINT)b.size(), b.data()); return; }
        struct K { D3D12_BARRIER_SYNC s; D3D12_BARRIER_ACCESS a; D3D12_BARRIER_LAYOUT l; }; auto k = [](D3D12_RESOURCE_STATES x) -> K { switch (x) { case D3D12_RESOURCE_STATE_DEPTH_WRITE: return {D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE}; case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: return {D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE}; case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: return {D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE}; case D3D12_RESOURCE_STATE_COPY_SOURCE: return {D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE}; case D3D12_RESOURCE_STATE_RESOLVE_SOURCE: return {D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_SOURCE, D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE}; case D3D12_RESOURCE_STATE_RESOLVE_DEST: return {D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_DEST, D3D12_BARRIER_LAYOUT_RESOLVE_DEST}; default: return {D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_LAYOUT_COMMON}; } };
        std::vector<D3D12_TEXTURE_BARRIER> t; for (auto& m : v) { const K a = k(m.a), b = k(m.b); D3D12_TEXTURE_BARRIER x{}; x.SyncBefore = a.s; x.SyncAfter = b.s; x.AccessBefore = a.a; x.AccessAfter = b.a; x.LayoutBefore = a.l; x.LayoutAfter = b.l; x.pResource = m.r; x.Subresources.IndexOrFirstMipLevel = 0xffffffff; t.push_back(x); } D3D12_BARRIER_GROUP g{}; g.Type = D3D12_BARRIER_TYPE_TEXTURE; g.NumBarriers = (UINT)t.size(); g.pTextureBarriers = t.data(); l7[which]->Barrier(1, &g); };
    auto scene = res(D3D12_HEAP_TYPE_DEFAULT, texd(hdr, n, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET, &cc), depth = dres(texd(g_dsten ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R32_TYPELESS, n, g_o.denysrv ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, &dc), plain = res(D3D12_HEAP_TYPE_DEFAULT, texd(hdr, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cc);
    auto ub = res(D3D12_HEAP_TYPE_DEFAULT, bufd(16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), D3D12_RESOURCE_STATE_COMMON, nullptr), rb = res(D3D12_HEAP_TYPE_READBACK, bufd(16), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    UINT rowp = (W * 4 + 255) & ~255u; auto shotb = res(D3D12_HEAP_TYPE_READBACK, bufd(UINT64(rowp) * H), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, UINT c, bool vis) { ComPtr<ID3D12DescriptorHeap> h; D3D12_DESCRIPTOR_HEAP_DESC d{t, c, vis ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0}; CK(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h))); return h; };
    auto rh = heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, false), dh = heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, false), vh = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, true), ch = heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, false);
    const UINT ri = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), vi = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto rt = [&](UINT i) { auto h = rh->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * ri; return h; }; auto vc = [&](UINT i) { auto h = vh->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * vi; return h; }; auto vg = [&](UINT i) { auto h = vh->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(i) * vi; return h; };
    ComPtr<ID3D12Resource> back[2]; dev->CreateRenderTargetView(scene.Get(), nullptr, rt(0)); for (UINT i = 0; i < 2; ++i) { CK(sc->GetBuffer(i, IID_PPV_ARGS(&back[i]))); dev->CreateRenderTargetView(back[i].Get(), nullptr, rt(1 + i)); }
    D3D12_DEPTH_STENCIL_VIEW_DESC dd{}; dd.Format = dsf; dd.ViewDimension = n > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D; const auto dsv = dh->GetCPUDescriptorHandleForHeapStart(); dev->CreateDepthStencilView(depth.Get(), &dd, dsv);
    ID3D12Resource* post = n > 1 ? plain.Get() : scene.Get(); dev->CreateShaderResourceView(post, nullptr, vc(0)); dev->CreateShaderResourceView(post, nullptr, vc(1)); // 0-1: the tone pass, 2-3: the count, 4: its result
    { dev->CreateShaderResourceView(scene.Get(), nullptr, vc(2)); D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format = g_dsten ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT; d.ViewDimension = n > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D; if (n == 1) d.Texture2D.MipLevels = 1; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; dev->CreateShaderResourceView(g_o.denysrv ? nullptr : depth.Get(), &d, vc(3)); }
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 4; ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW; const auto cpu = ch->GetCPUDescriptorHandleForHeapStart(); dev->CreateUnorderedAccessView(ub.Get(), nullptr, &ud, vc(4)); dev->CreateUnorderedAccessView(ub.Get(), nullptr, &ud, cpu);
    auto move = [](ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) { D3D12_RESOURCE_BARRIER x{}; x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b}; l->ResourceBarrier(1, &x); };
    // Arrow heads, labels and the two real full-screen passes (as on DX11)
    ComPtr<ID3D12PipelineState> arrowp, same3, same4; ComPtr<ID3D12Resource> apic[16], aup, acbuf, acopy; uint8_t* acmap = nullptr; const UINT acount = UINT(g_labels) + 16;
    Heads12 hd; if (g_headmode) hd.Make(dev.Get(), root.Get(), hdr, dsf); if (g_ribbon) rib::g_draw12.Make(dev.Get(), hdr, dsf);
    if (!g_headmode && (g_arrows || g_fullpasses || g_labels)) { std::string src = kArrow; src.replace(src.find("register(b3)"), 12, "register(b1)");
        const auto mk = [&](const char* v, const char* px, const char* vsrc) { auto a = C(vsrc, v, "vs_5_0"), b = C(src.c_str(), px, "ps_5_0"); D3D12_GRAPHICS_PIPELINE_STATE_DESC d{}; d.pRootSignature = root.Get(); d.VS = {a->GetBufferPointer(), a->GetBufferSize()}; d.PS = {b->GetBufferPointer(), b->GetBufferSize()}; d.BlendState.RenderTarget[0].RenderTargetWriteMask = 15; d.SampleMask = ~0u; d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; d.RasterizerState.DepthClipEnable = TRUE; d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; d.NumRenderTargets = 1; d.RTVFormats[0] = hdr; d.SampleDesc.Count = 1; ComPtr<ID3D12PipelineState> o; CK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&o))); return o; };
        arrowp = mk("arrowvs", "arrowps", src.c_str()); same4 = mk("full4vs", "samepx", src.c_str()); same3 = mk("full", "samepx", kShaders);
        acbuf = res(D3D12_HEAP_TYPE_UPLOAD, bufd(UINT64(F) * acount * 256), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr); CK(acbuf->Map(0, nullptr, (void**)&acmap)); aup = res(D3D12_HEAP_TYPE_UPLOAD, bufd(16 * 64 * 256), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr); uint8_t* um; CK(aup->Map(0, nullptr, (void**)&um));
        for (int k = 0; k < 16; ++k) { for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) { const int v = 170 + ((x / 8 + y / 8 + k) % 2) * 60; ((uint32_t*)(um + k * 64 * 256 + y * 256))[x] = 0xFF000000u | uint32_t(v / 3) << 16 | uint32_t(v) << 8 | uint32_t(v); }
            D3D12_RESOURCE_DESC td{}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = td.Height = 64; td.DepthOrArraySize = td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; apic[k] = res(D3D12_HEAP_TYPE_DEFAULT, td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr); dev->CreateShaderResourceView(apic[k].Get(), nullptr, vc(16 + 2 * k)); dev->CreateShaderResourceView(apic[k].Get(), nullptr, vc(17 + 2 * k)); }
        aup->Unmap(0, nullptr); acopy = g_plaincopy ? res(D3D12_HEAP_TYPE_DEFAULT, texd(hdr, 1, D3D12_RESOURCE_FLAG_NONE), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr) : res(D3D12_HEAP_TYPE_DEFAULT, texd(hdr, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cc); dev->CreateShaderResourceView(acopy.Get(), nullptr, vc(48)); dev->CreateShaderResourceView(acopy.Get(), nullptr, vc(49)); }
    if (g_o.trace) { for (auto& x : list) trace::mine.insert(x.Get()); trace::Install(list[0].Get()); }
    ComPtr<ID3D12QueryHeap> th; ComPtr<ID3D12Resource> tb; UINT64 tf = 1; if (g_o.times) { D3D12_QUERY_HEAP_DESC d{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 4 * F, 0}; CK(dev->CreateQueryHeap(&d, IID_PPV_ARGS(&th))); tb = res(D3D12_HEAP_TYPE_READBACK, bufd(32 * F), D3D12_RESOURCE_STATE_COPY_DEST, nullptr); q->GetTimestampFrequency(&tf); }
    // A second depth, 1024x1024 with 2 samples (a shadow map), drawn with a camera that never moves: its bits are always the same.
    constexpr UINT SH = 1024; ComPtr<ID3D12Resource> shadow, resolved, ub2, rb2; ComPtr<ID3D12PipelineState> shadowp, hashp, resolvedp; D3D12_CPU_DESCRIPTOR_HANDLE sdsv{}, cpu2{}, pdsv{}; ComPtr<ID3D12Resource> pshadow; ComPtr<ID3D12DescriptorHeap> ph; D3D12_CLEAR_VALUE c1 = dc; c1.DepthStencil.Depth = 1;
    if (g_o.trans) {
        auto td = texd(DXGI_FORMAT_R32_TYPELESS, 2, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL); td.Width = td.Height = SH; shadow = dres(td, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, &c1); resolved = dres(texd(DXGI_FORMAT_R32_TYPELESS, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_BARRIER_LAYOUT_RESOLVE_DEST, &dc);
        sdsv = dsv; sdsv.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV); D3D12_DEPTH_STENCIL_VIEW_DESC x{}; x.Format = DXGI_FORMAT_D32_FLOAT; x.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS; dev->CreateDepthStencilView(shadow.Get(), &x, sdsv);
        if (g_o.mid == 6) { auto t1 = td; t1.SampleDesc.Count = 1; pshadow = dres(t1, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, &c1); ph = heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false); pdsv = ph->GetCPUDescriptorHandleForHeapStart(); auto y = x; y.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D; dev->CreateDepthStencilView(pshadow.Get(), &y, pdsv); }
        ub2 = res(D3D12_HEAP_TYPE_DEFAULT, bufd(16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), D3D12_RESOURCE_STATE_COMMON, nullptr); rb2 = res(D3D12_HEAP_TYPE_READBACK, bufd(16), D3D12_RESOURCE_STATE_COPY_DEST, nullptr); cpu2 = cpu; cpu2.ptr += vi; dev->CreateUnorderedAccessView(ub2.Get(), nullptr, &ud, vc(7)); dev->CreateUnorderedAccessView(ub2.Get(), nullptr, &ud, cpu2);
        D3D12_SHADER_RESOURCE_VIEW_DESC s{}; s.Format = DXGI_FORMAT_R32_FLOAT; s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS; dev->CreateShaderResourceView(shadow.Get(), &s, vc(5)); dev->CreateShaderResourceView(depth.Get(), &s, vc(6)); dev->CreateShaderResourceView(depth.Get(), &s, vc(9)); s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; s.Texture2D.MipLevels = 1; dev->CreateShaderResourceView(resolved.Get(), &s, vc(8));
        for (int i = 0; i < 2; ++i) { auto b = C(kDepths, i ? "resolved" : "shadow", "cs_5_0"); D3D12_COMPUTE_PIPELINE_STATE_DESC d{}; d.pRootSignature = root.Get(); d.CS = {b->GetBufferPointer(), b->GetBufferSize()}; CK(dev->CreateComputePipelineState(&d, IID_PPV_ARGS(i ? &resolvedp : &hashp))); }
        { auto a = C(kShaders, "vs", "vs_5_0"); D3D12_GRAPHICS_PIPELINE_STATE_DESC d{}; d.pRootSignature = root.Get(); d.VS = {a->GetBufferPointer(), a->GetBufferSize()}; d.SampleMask = ~0u; d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; d.RasterizerState.DepthClipEnable = d.RasterizerState.MultisampleEnable = TRUE; d.InputLayout = {il, 2}; d.DepthStencilState.DepthEnable = TRUE; d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS; d.DSVFormat = DXGI_FORMAT_D32_FLOAT; d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; d.SampleDesc.Count = 2; CK(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&shadowp))); }
        for (UINT i = 0; i < F; ++i) FrameBytes(Camera(7.3), cmap[i] + 256 * (OBJECTS + 2));
        ComPtr<ID3D12GraphicsCommandList1> l1; CK(list[0].As(&l1)); void** vt = *(void***)l1.Get(); auto owner = [](const void* p) { HMODULE m = nullptr; static char name[MAX_PATH]; name[0] = 0; if (GetModuleHandleExA(6, (LPCSTR)p, &m) && m) GetModuleFileNameA(m, name, MAX_PATH); const char* b = strrchr(name, 92); return std::string(b ? b + 1 : name[0] ? name : "(made at run time)"); };
        for (int i : {26, 62, 63, 64, 65, 80}) { auto* p = (uint8_t*)vt[i]; printf("list slot %d: %s+0x%llX first bytes", i, owner(p).c_str(), 0ull); for (int k = 0; k < 6; ++k) printf(" %02X", p[k]); if (p[0] == 0xE9) { auto* to = p + 5 + *(int32_t*)(p + 1); if (to[0] == 0xFF && to[1] == 0x25) to = *(uint8_t**)(to + 6 + *(int32_t*)(to + 2)); printf(" -> jumps into %s", owner(to).c_str()); } puts(""); }
    }
    D3D12_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1}; D3D12_RECT sr{0, 0, (LONG)W, (LONG)H}; constexpr auto RTS = D3D12_RESOURCE_STATE_RENDER_TARGET, DW = D3D12_RESOURCE_STATE_DEPTH_WRITE, CSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, PSR = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, RSRC = D3D12_RESOURCE_STATE_RESOLVE_SOURCE, RDST = D3D12_RESOURCE_STATE_RESOLVE_DEST, UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, CSRC = D3D12_RESOURCE_STATE_COPY_SOURCE, PRE = D3D12_RESOURCE_STATE_PRESENT;
    const double start = Now(); const Plan plan{UINT64(seconds * 120)}; UINT64 frame = 0;
    auto kept = [&](UINT64 k) { return k > plan.end * 6 / 10 && !plan.Count(k) && !plan.Shot(k) && !(k && (plan.Count(k - 1) || plan.Shot(k - 1))); };
    for (; Pump() && frame < plan.end; ++frame) {
        EdgeCheck();
        if (g_remake && frame == g_remake) { wait(fv); for (auto& b : back) b.Reset(); sc1.Reset(); sd.Width = W; sd.Height = H; const double r0 = Now(); IDXGISwapChain3* raw = sc.Detach(); const ULONG left = raw->Release(); const double r1 = Now(); const HRESULT h = fac->CreateSwapChainForHwnd(q.Get(), g_wnd, &sd, nullptr, nullptr, &sc1); printf("REMAKE frame=%llu let go in %.0f ms, %lu left, new picture 0x%08X\n", frame, (r1 - r0) * 1000, left, (unsigned)h); CK(h); CK(sc1.As(&sc)); sc1.Reset(); for (UINT i = 0; i < 2; ++i) { CK(sc->GetBuffer(i, IID_PPV_ARGS(&back[i]))); dev->CreateRenderTargetView(back[i].Get(), nullptr, rt(1 + i)); } }
        if (WantSize(frame)) { printf("frame=%llu resized to %ux%u\n", frame, g_rw, g_rh); wait(fv); W = g_rw; H = g_rh; for (auto& b : back) b.Reset(); scene.Reset(); depth.Reset(); plain.Reset(); shotb.Reset(); SizeWindow(); CK(sc->ResizeBuffers(0, W, H, DXGI_FORMAT_UNKNOWN, 0)); rowp = (W * 4 + 255) & ~255u; vp = {0, 0, (float)W, (float)H, 0, 1}; sr = {0, 0, (LONG)W, (LONG)H};
            scene = res(D3D12_HEAP_TYPE_DEFAULT, texd(hdr, n, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_RENDER_TARGET, &cc); depth = dres(texd(g_dsten ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R32_TYPELESS, n, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, &dc); plain = res(D3D12_HEAP_TYPE_DEFAULT, texd(hdr, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cc); shotb = res(D3D12_HEAP_TYPE_READBACK, bufd(UINT64(rowp) * H), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
            dev->CreateRenderTargetView(scene.Get(), nullptr, rt(0)); for (UINT i = 0; i < 2; ++i) { CK(sc->GetBuffer(i, IID_PPV_ARGS(&back[i]))); dev->CreateRenderTargetView(back[i].Get(), nullptr, rt(1 + i)); } dev->CreateDepthStencilView(depth.Get(), &dd, dsv); post = n > 1 ? plain.Get() : scene.Get(); dev->CreateShaderResourceView(post, nullptr, vc(0)); dev->CreateShaderResourceView(post, nullptr, vc(1)); dev->CreateShaderResourceView(scene.Get(), nullptr, vc(2)); { D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.Format = g_dsten ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT; d.ViewDimension = n > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D; if (n == 1) d.Texture2D.MipLevels = 1; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; dev->CreateShaderResourceView(depth.Get(), &d, vc(3)); } printf("frame=%llu resized to %ux%u\n", frame, W, H); }
        if (g_o.trace) trace::armed = kept(frame) && frame % 8 == 0; if (g_o.times) { g_t.Frame(kept(frame)); sampler::Frame(kept(frame)); } const double w0 = Now();
        if (g_laps) { const int k = Lap(frame); g_o.tparts = k == 3 || k == 4 ? 1 : 0; g_o.mid = k == 4 ? 5 : 0; } const bool snap = SnapAt(frame); Drive(frame); const UINT f = frame % F, bi = sc->GetCurrentBackBufferIndex(); wait(at[f]); if (g_o.times && kept(frame)) g_t.wait.push_back((Now() - w0) * 1000);
        if (g_o.times && frame >= F && kept(frame - F)) { UINT64* m; CK(tb->Map(0, nullptr, (void**)&m)); const UINT64* v = m + 4 * f; g_t.scene.push_back((v[1] - v[0]) * 1000.0 / tf); g_t.mid.push_back((v[2] - v[1]) * 1000.0 / tf); g_t.post.push_back((v[3] - v[2]) * 1000.0 / tf); tb->Unmap(0, nullptr); } const bool sh = g_pool && (frame & 1); if (g_heavy && frame % 240 == 0) { const double n1 = Now(); if (frame) printf("HEAVY frame=%llu ms=%.3f fps=%.1f drawing_ms=%.3f\n", frame, (n1 - hv0) * 1000 / 240, 240 / (n1 - hv0), hvsum * 1000 / 240); hv0 = n1; hvsum = 0; } const double hvs = Now(); const FrameCB cam = Camera(FrameTime(frame)); FrameBytes(cam, cmap[f] + (sh ? 16 : 0)); const auto inv = InverseOf(cam); memcpy(cmap[f] + 256, &inv, 64); for (size_t i = 0; i < g_objects.size(); ++i) memcpy(cmap[f] + 256 * (i + 2), &g_objects[i].cb, sizeof(ObjectCB));
        ID3D12DescriptorHeap* hs[]{vh.Get()}; const auto gva = cbuf[f]->GetGPUVirtualAddress(); ID3D12GraphicsCommandList* l = list[0].Get();
        CK(al[f][0]->Reset()); CK(l->Reset(al[f][0].Get(), sh ? world2.Get() : world.Get())); if (g_o.times) l->EndQuery(th.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4 * f); if (g_o.common && !frame) { std::vector<Mv> v{{depth.Get(), D3D12_RESOURCE_STATE_COMMON, DW}}; if (g_o.trans) { v.push_back({shadow.Get(), D3D12_RESOURCE_STATE_COMMON, DW}); v.push_back({resolved.Get(), D3D12_RESOURCE_STATE_COMMON, RDST}); } dmove(0, v); } place(0, n); if (g_headmode) hd.Shadow(l, root.Get(), vp, sr, frame); const auto r0 = rt(0); l->OMSetRenderTargets(1, &r0, FALSE, &dsv); if (g_headmode) l->SetPipelineState(sh ? world2.Get() : world.Get()); l->ClearRenderTargetView(r0, kSky, 0, nullptr); l->ClearDepthStencilView(dsv, g_dsten ? D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAG_DEPTH, g_o.revz ? 0.f : 1.f, 0, 0, nullptr);
        D3D12_VIEWPORT svp = vp; if (g_ribbon) { const auto p = rib::Draw11::Port(frame); svp = {p.TopLeftX, p.TopLeftY, p.Width, p.Height, 0, 1}; } l->RSSetViewports(1, &svp); l->RSSetScissorRects(1, &sr); l->SetGraphicsRootSignature(root.Get()); l->SetGraphicsRootConstantBufferView(0, gva); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); l->IASetVertexBuffers(0, 1, &vbv); l->IASetIndexBuffer(&ibv);
        for (size_t i = 0; i < g_objects.size(); ++i) { const Mesh& m = g_mesh[g_objects[i].mesh]; l->SetGraphicsRootConstantBufferView(1, gva + 256 * (i + 2)); l->DrawIndexedInstanced(m.count, 1, m.first, m.base, 0); for (UINT hv = 0; hv < g_heavy; ++hv) { l->SetGraphicsRootConstantBufferView(1, gva + 256 * (i + 2)); l->DrawIndexedInstanced(6, 1, m.first + 6 * (hv % 2), m.base, 0); } }
        if (g_headmode) hd.Draw(l, scene.Get(), r0, dsv, sr, frame); if (g_ribbon) rib::g_draw12.Draw(l, gva, scene.Get(), svp, frame, dsv);
        if (arrowp) { if (!frame) for (int k = 0; k < 16; ++k) { D3D12_TEXTURE_COPY_LOCATION a{apic[k].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, b{aup.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; b.PlacedFootprint = {UINT64(k) * 64 * 256, {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256}}; l->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr); move(l, apic[k].Get(), D3D12_RESOURCE_STATE_COPY_DEST, PSR); }
            l->SetDescriptorHeaps(1, hs); const auto put = [&](UINT slot, const float* v) { const UINT64 o = UINT64(f * acount + slot) * 256; memcpy(acmap + o, v, 32); l->SetGraphicsRootConstantBufferView(1, acbuf->GetGPUVirtualAddress() + o); };
            if (g_fullpasses) for (int k = 0; k < 2; ++k) { move(l, scene.Get(), RTS, CSRC); move(l, acopy.Get(), PSR, D3D12_RESOURCE_STATE_COPY_DEST); l->CopyResource(acopy.Get(), scene.Get()); move(l, acopy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, PSR); move(l, scene.Get(), CSRC, RTS); l->SetPipelineState(k ? same4.Get() : same3.Get()); l->IASetPrimitiveTopology(k ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); l->SetGraphicsRootDescriptorTable(2, vg(48)); l->DrawInstanced(k ? 4 : 3, 1, 0, 0); }
            l->SetPipelineState(arrowp.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            for (int k = 0; k < g_labels; ++k) { const float v[8]{20.f + float(k % 100) * 15.6f, 330.f + float(k / 100) * 26.f, 5.f, 0.2f * float(k % 9), float(W), float(H), 0, 0.6f}; put(16 + k, v); l->SetGraphicsRootDescriptorTable(2, vg(16 + 2 * (k % 16))); l->DrawInstanced(4, 1, 0, 0); }
            if (g_arrows) for (int k = 0; k < 14; ++k) { const Arrow a = ArrowAt(k, frame, W, H); const float v[8]{a.x, a.y, a.r, a.a, float(W), float(H), 0, 0.9f}; put(k, v); l->SetGraphicsRootDescriptorTable(2, vg(16 + 2 * k)); l->DrawInstanced(4, 1, 0, 0); } }
        l->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        if (g_o.trans) {
            if (g_o.mid == 1) { place(0, 0); place(0, n); } if (g_o.mid == 7) { dmove(0, {{depth.Get(), DW, D3D12_RESOURCE_STATE_DEPTH_READ}}); dmove(0, {{depth.Get(), D3D12_RESOURCE_STATE_DEPTH_READ, DW}}); } if (g_o.mid == 8) { place(0, 0); l->OMSetRenderTargets(0, nullptr, FALSE, &sdsv); l->OMSetRenderTargets(0, nullptr, FALSE, nullptr); place(0, n); } if (g_o.mid == 9) { place(0, 0); l->ClearDepthStencilView(sdsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr); place(0, n); } if (g_o.mid == 10) { place(0, 0); dmove(0, {{depth.Get(), DW, PSR}}); dmove(0, {{depth.Get(), PSR, DW}}); place(0, n); } if (g_o.mid == 11) { place(0, 0); l->OMSetRenderTargets(0, nullptr, FALSE, &sdsv); place(0, n); dmove(0, {{depth.Get(), DW, PSR}}); dmove(0, {{depth.Get(), PSR, DW}}); } if (g_o.mid == 6) { place(0, 0); l->OMSetRenderTargets(0, nullptr, FALSE, &pdsv); l->ClearDepthStencilView(pdsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr); l->OMSetRenderTargets(0, nullptr, FALSE, nullptr); place(0, n); } if (g_o.mid == 5) { dmove(0, {{depth.Get(), DW, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}}); dmove(0, {{depth.Get(), PSR, DW}}); } if (g_o.tparts & 1) { place(0, 0); l->OMSetRenderTargets(0, nullptr, FALSE, &sdsv); l->ClearDepthStencilView(sdsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr); const D3D12_VIEWPORT sv{0, 0, SH, SH, 0, 1}; const D3D12_RECT ssr{0, 0, SH, SH}; l->RSSetViewports(1, &sv); l->RSSetScissorRects(1, &ssr); l->SetPipelineState(shadowp.Get()); l->SetGraphicsRootConstantBufferView(0, gva + 256 * (OBJECTS + 2)); if (g_o.mid != 4) for (size_t i = 60; i < 120; ++i) { const Mesh& m = g_mesh[g_objects[i].mesh]; l->SetGraphicsRootConstantBufferView(1, gva + 256 * (i + 2)); l->DrawIndexedInstanced(m.count, 1, m.first, m.base, 0); } l->OMSetRenderTargets(0, nullptr, FALSE, nullptr); place(0, n); if (g_o.mid == 2) { l->OMSetRenderTargets(0, nullptr, FALSE, &dsv); } if (g_o.mid == 3) { l->OMSetRenderTargets(0, nullptr, FALSE, &dsv); l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sr); l->SetPipelineState(world.Get()); l->SetGraphicsRootConstantBufferView(0, gva); l->OMSetRenderTargets(1, &r0, FALSE, &dsv); const Mesh& m = g_mesh[g_objects[0].mesh]; l->SetGraphicsRootConstantBufferView(1, gva + 256 * 2); l->DrawIndexedInstanced(3, 1, m.first, m.base, 0); l->OMSetRenderTargets(0, nullptr, FALSE, nullptr); } }
            if (g_o.tparts & 2) { dmove(0, {{depth.Get(), DW, CSRC}}); dmove(0, {{depth.Get(), CSRC, PSR}}); dmove(0, {{depth.Get(), PSR, DW}}); } // one at a time
            if (g_o.tparts & 4) { if (g_o.own) { dmove(0, {{depth.Get(), DW, PSR}}); place(0, 0); dmove(0, {{shadow.Get(), DW, PSR}}); dmove(0, {{shadow.Get(), PSR, DW}}); place(0, n); dmove(0, {{depth.Get(), PSR, DW}}); } else { dmove(0, {{depth.Get(), DW, PSR}, {shadow.Get(), DW, PSR}}); dmove(0, {{shadow.Get(), PSR, DW}, {depth.Get(), PSR, DW}}); } } // both in one call, in either order
            if (g_o.tparts & 8) { dmove(0, {{depth.Get(), DW, RSRC}}); ComPtr<ID3D12GraphicsCommandList1> l1; CK(list[0].As(&l1)); D3D12_RECT whole{0, 0, (LONG)W, (LONG)H}; l1->ResolveSubresourceRegion(resolved.Get(), 0, 0, 0, depth.Get(), 0, &whole, DXGI_FORMAT_R32_FLOAT, D3D12_RESOLVE_MODE_MIN); dmove(0, {{depth.Get(), RSRC, DW}}); }
        }
        if (g_o.times) l->EndQuery(th.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4 * f + 1); ID3D12CommandList* ls[]{l};
        if (!g_o.one) { CK(l->Close()); q->ExecuteCommandLists(1, ls); l = list[1].Get(); CK(al[f][1]->Reset()); CK(l->Reset(al[f][1].Get(), nullptr)); }
        if (g_o.times) l->EndQuery(th.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4 * f + 2); l->SetDescriptorHeaps(1, hs); const bool counting = n > 1 && plan.Count(frame), seq = plan.Seq(frame), shot = plan.Shot(frame) || seq;
        if (counting) {
            move(l, scene.Get(), RTS, CSR); place(g_o.one ? 0 : 1, n); if (!g_o.denysrv) dmove(g_o.one ? 0 : 1, {{depth.Get(), DW, CSR}}); move(l, ub.Get(), D3D12_RESOURCE_STATE_COMMON, UA); const UINT z[4]{}; l->ClearUnorderedAccessViewUint(vg(4), cpu, ub.Get(), z, 0, nullptr); D3D12_RESOURCE_BARRIER u{}; u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; u.UAV.pResource = ub.Get(); l->ResourceBarrier(1, &u);
            l->SetComputeRootSignature(root.Get()); l->SetPipelineState(count.Get()); l->SetComputeRootDescriptorTable(2, vg(2)); l->SetComputeRootDescriptorTable(3, vg(4)); l->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
            move(l, ub.Get(), UA, CSRC); l->CopyResource(rb.Get(), ub.Get()); move(l, ub.Get(), CSRC, D3D12_RESOURCE_STATE_COMMON); move(l, scene.Get(), CSR, RSRC);
            if (g_o.trans) { const int which = g_o.one ? 0 : 1; place(which, 0); dmove(which, {{shadow.Get(), DW, CSR}, {resolved.Get(), RDST, CSR}}); move(l, ub2.Get(), D3D12_RESOURCE_STATE_COMMON, UA); l->ClearUnorderedAccessViewUint(vg(7), cpu2, ub2.Get(), z, 0, nullptr); u.UAV.pResource = ub2.Get(); l->ResourceBarrier(1, &u); l->SetPipelineState(hashp.Get()); l->SetComputeRootDescriptorTable(2, vg(5)); l->SetComputeRootDescriptorTable(3, vg(7)); l->Dispatch(SH / 8, SH / 8, 1); l->SetPipelineState(resolvedp.Get()); l->SetComputeRootDescriptorTable(2, vg(8)); l->Dispatch((W + 7) / 8, (H + 7) / 8, 1); move(l, ub2.Get(), UA, CSRC); l->CopyResource(rb2.Get(), ub2.Get()); move(l, ub2.Get(), CSRC, D3D12_RESOURCE_STATE_COMMON); dmove(which, {{shadow.Get(), CSR, DW}, {resolved.Get(), CSR, RDST}}); }
            place(g_o.one ? 0 : 1, n); if (!g_o.denysrv) dmove(g_o.one ? 0 : 1, {{depth.Get(), CSR, DW}}); place(g_o.one ? 0 : 1, 0);
        } else move(l, scene.Get(), RTS, n > 1 ? RSRC : PSR);
        if (n > 1) { move(l, plain.Get(), PSR, RDST); l->ResolveSubresource(plain.Get(), 0, scene.Get(), 0, hdr); move(l, plain.Get(), RDST, PSR); }
        move(l, back[bi].Get(), PRE, RTS); const auto rb1 = rt(1 + bi); l->OMSetRenderTargets(1, &rb1, FALSE, nullptr); l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sr); l->SetGraphicsRootSignature(root.Get()); l->SetGraphicsRootDescriptorTable(2, vg(0));
        l->SetPipelineState(tone.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); l->DrawInstanced(3, 1, 0, 0);
        if (g_o.dread) { move(l, depth.Get(), DW, PSR); l->SetPipelineState(marker.Get()); l->SetGraphicsRootDescriptorTable(2, vg(2)); l->SetGraphicsRootConstantBufferView(4, gva + 256); l->DrawInstanced(3, 1, 0, 0); move(l, depth.Get(), PSR, DW); }
        l->SetPipelineState(bar.Get()); l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); for (int k = 0; k < (g_follow ? 12 : 1); ++k) l->DrawInstanced(4, 1, 0, 0);
        if (g_glide) gld::g_draw12.Draw(l, frame); const bool gl = g_glide && frame >= gld::kAt && frame < gld::kAt + gld::kN;
        const bool am = (g_arrows || g_fullpasses) && frame >= g_am.kAt && frame < g_am.kAt + g_am.kN, rk = g_ribbon && rib::Draw12::Wants(frame); if (rk && g_ribtruth) rib::g_draw12.TakeTruth(l, scene.Get(), n > 1 ? RSRC : PSR); if (shot || snap || am || rk || gl) { move(l, back[bi].Get(), RTS, CSRC); D3D12_TEXTURE_COPY_LOCATION a{shotb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, b{back[bi].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; a.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 1, rowp}}; b.SubresourceIndex = 0; l->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr); move(l, back[bi].Get(), CSRC, PRE); } else move(l, back[bi].Get(), RTS, PRE);
        move(l, scene.Get(), n > 1 ? RSRC : PSR, RTS); if (g_o.times) { l->EndQuery(th.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4 * f + 3); l->ResolveQueryData(th.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 4 * f, 4, tb.Get(), 32 * f); } CK(l->Close()); ls[0] = l; q->ExecuteCommandLists(1, ls); const double p0 = Now(); hvsum += p0 - hvs; if (g_labels && frame > 900 && frame < 1480) g_cost.push_back((p0 - hvs) * 1000); presentstack::Begin(kept(frame)); CK(sc->Present(g_vsync, 0)); presentstack::End(); if (g_o.times && kept(frame)) g_t.present.push_back((Now() - p0) * 1000); CK(q->Signal(fence.Get(), at[f] = ++fv));
        if (counting) { wait(fv); UINT* m; CK(rb->Map(0, nullptr, (void**)&m)); Report("DX12", n, frame, m); rb->Unmap(0, nullptr); if (g_o.trans) { UINT* k; CK(rb2->Map(0, nullptr, (void**)&k)); printf("DX12 frame=%llu shadow depth bits %08X %08X | resolved depth unlike sample 0: %u pixels, at most %u steps of the last bit\n", frame, k[0], k[1], k[2], k[3]); rb2->Unmap(0, nullptr); } }
        if (g_headmode && hd.Reads(frame)) { wait(fv); hd.Read(); }
        if (gl) { wait(fv); uint8_t* m; CK(shotb->Map(0, nullptr, (void**)&m)); gld::g_read.Read(m, rowp, frame); shotb->Unmap(0, nullptr); }
        if (rk) { wait(fv); uint8_t* m; CK(shotb->Map(0, nullptr, (void**)&m)); rib::g_draw12.Keep(m, rowp, frame); shotb->Unmap(0, nullptr); } if (am) { wait(fv); uint8_t* m; CK(shotb->Map(0, nullptr, (void**)&m)); ArrowRead(m, rowp, frame); shotb->Unmap(0, nullptr); }
        if (snap && !shot) { wait(fv); uint8_t* m; CK(shotb->Map(0, nullptr, (void**)&m)); KeepSnap(frame, m, rowp, cam); shotb->Unmap(0, nullptr); } if (shot) { wait(fv); uint8_t* m; CK(shotb->Map(0, nullptr, (void**)&m)); if (seq) Accumulate(m, rowp); else { SaveBmp("backbuffer.bmp", m, rowp, false); Teeth(m, rowp); } shotb->Unmap(0, nullptr); if (!seq) SaveScreen(); }
        drain(); Cap();
    }
    if (g_glide) gld::g_read.Print(); presentstack::Print(); sampler::Print(); g_t.Print(); CompareLaps(); ReportSequence(); wait(fv); if (g_o.trace) { UINT64 hz = 1; q->GetTimestampFrequency(&hz); trace::Print(double(hz)); } drain(); int shown = 0; ArrowReport(); if (g_ribbon) rib::g_draw12.Save(); printf("DX12 debug-layer distinct warnings/errors=%zu\n", said.size());
    for (auto& [id, s] : said) if (shown++ < 20) printf("  id=%d severity=%s times=%llu: %s\n", id, s.severity == 0 ? "CORRUPTION" : s.severity == 1 ? "ERROR" : "WARNING", s.times, s.first.c_str());
    printf("DX12 samples=%u frames=%llu seconds=%.1f removed=0x%08X\n", n, frame, Now() - start, (unsigned)dev->GetDeviceRemovedReason());
}

#include <csignal>
#include <exception>
void OnAbort(int)
{
    void* at[40]; const USHORT k = CaptureStackBackTrace(0, 40, at, nullptr); puts("ABORT, called from:");
    for (USHORT i = 0; i < k; ++i) { HMODULE m = nullptr; char n[MAX_PATH]{}; GetModuleHandleExA(6, (LPCSTR)at[i], &m); GetModuleFileNameA(m, n, MAX_PATH); const char* s = strrchr(n, 92); printf("  %s+0x%llX\n", s ? s + 1 : n, (unsigned long long)((char*)at[i] - (char*)m)); }
    fflush(stdout);
    ArrowReport();
}
ComPtr<IDXGIAdapter1> Pick()
{
    ComPtr<IDXGIFactory1> f; CK(CreateDXGIFactory1(IID_PPV_ARGS(&f))); ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) { DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d); char n[128]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n, 128, nullptr, nullptr); if (strstr(n, g_o.adapter.c_str())) { printf("adapter: %s\n", n); return a; } }
    printf("no adapter named %s\n", g_o.adapter.c_str()); exit(4);
}
void SameReport() { g_same.Print(); }
bool Word(const std::string& a)
{
    if (a.rfind("glide=", 0) == 0) { g_glide = atoi(a.c_str() + 6); return true; } if (a.rfind("glideunit=", 0) == 0) { g_glideunit = float(atof(a.c_str() + 10)); return true; } if (a == "glideown") { g_glideown = true; return true; }
    if (a == "ribbon") { g_ribbon = true; return true; } if (a.rfind("ribover=", 0) == 0) { rib::g_over = atoi(a.c_str() + 8); return true; } if (a.rfind("ribfollow=", 0) == 0) { rib::g_follow = atoi(a.c_str() + 10); return true; } if (a == "ribfolloww") { rib::g_followw = true; return true; } if (a == "ribuav") { rib::g_uav = true; return true; } if (a == "ribnone") { rib::g_clear = 2; return true; } if (a == "ribclear") { rib::g_clear = 1; return true; } if (a.rfind("ribmany=", 0) == 0) { rib::g_many = atoi(a.c_str() + 8); return true; } if (a == "ribtruth") { g_ribbon = g_ribtruth = g_o.nocap = true; return true; } if (a == "ribstill") { g_ribstill = true; return true; } if (a == "nobend") { g_ribnobend = true; return true; } if (a == "linmask") { g_riblinear = true; return true; } if (a == "nojit") { g_ribnojit = true; return true; } if (a == "opaque") { g_ribopaque = true; return true; } if (a == "ribreset") { g_ribreset = true; return true; } if (a == "ribalpha") { g_ribalpha = true; return true; } if (a.rfind("ribafter=", 0) == 0) { g_ribafter = atoi(a.c_str() + 9); return true; } if (a.rfind("ribgeo=", 0) == 0) { rib::g_geo = atoi(a.c_str() + 7); return true; } if (a.rfind("ribmodel=", 0) == 0) { rib::g_out.preset = UINT(atoi(a.c_str() + 9)); return true; } if (a == "sharedshader") { g_shared = g_headmode = g_fullpasses = g_arrows = g_headshadow = true; return true; } if (a.rfind("ribslide=", 0) == 0) { g_ribslide = atoi(a.c_str() + 9); return true; }
    if (a == "plainheads") g_headmode = g_arrows = true; else if (a == "shadowheads") g_headmode = g_arrows = g_headshadow = true; else if (a == "stencilheads") g_headmode = g_arrows = g_headshadow = g_headstencil = g_dsten = true;
    else if (a == "cutpass") g_headmode = g_fullpasses = g_cutpass = g_dsten = true; else if (a == "rpass") g_rpass = true; else if (a == "dsten") g_dsten = true; else return false;
    return true;
}
int main(int argc, char** argv)
{
    signal(SIGABRT, OnAbort); SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* e) -> LONG { printf("EXCEPTION %08X at %p\n", (unsigned)e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress); const auto* sp = (void**)e->ContextRecord->Rsp; int shown = 0; for (int i = 0; i < 400 && shown < 24; ++i) { HMODULE m = nullptr; if (sp[i] && GetModuleHandleExA(6, (LPCSTR)sp[i], &m) && m) { char n[MAX_PATH]{}; GetModuleFileNameA(m, n, MAX_PATH); const char* s = strrchr(n, 92); printf("  sp+%X %s+0x%llX\n", i * 8, s ? s + 1 : n, (unsigned long long)((char*)sp[i] - (char*)m)); ++shown; } } fflush(stdout); return EXCEPTION_CONTINUE_SEARCH; });
    if (argc > 8 && !strcmp(argv[1], "ribsheet")) return rib::Sheet(argc, argv); if (argc > 3 && !strcmp(argv[1], "ribcompare")) { g_ribbon = true; for (int i = 4; i < argc; ++i) Word(argv[i]); BuildScene(); return rib::Compare(argv[2], argv[3]); } if (argc > 2 && !strcmp(argv[1], "ribfield")) { g_ribbon = true; BuildScene(); return rib::FieldOut(argv[2]); }
    if (argc < 4) { puts("msaa_game <11|12> <samples> <seconds>"); return 1; }
    setvbuf(stdout, nullptr, _IONBF, 0); timeBeginPeriod(1); const int api = atoi(argv[1]); const UINT n = (UINT)atoi(argv[2]); const double s = atof(argv[3]); g_n = n;
    for (int i = 4; i < argc; ++i) { const std::string a = argv[i]; if (Word(a)) continue; const auto num = [&](const char* k) { const size_t l = strlen(k); return a.compare(0, l, k) == 0 ? atoi(a.c_str() + l) : -1; };
        if (a.rfind("pan=", 0) == 0) g_pan = float(atof(a.c_str() + 4)); else if (a.rfind("zoom=", 0) == 0) g_zoom = float(atof(a.c_str() + 5)); else if (a.rfind("heavy=", 0) == 0) g_heavy = atoi(a.c_str() + 6); else if (a.rfind("pool=", 0) == 0) g_pool = atoi(a.c_str() + 5); else if (a.rfind("mode=", 0) == 0) g_mode = strtoull(a.c_str() + 5, nullptr, 10); else if (a.rfind("disturb=", 0) == 0) g_disturb = atoi(a.c_str() + 8); else if (a == "place") g_place = true; else if (a == "arrows") g_arrows = true; else if (a == "arrowmove") g_arrows = g_arrowmove = true; else if (a == "fullpasses") g_fullpasses = true; else if (a == "plaincopy") g_fullpasses = g_plaincopy = true; else if (a == "nolights") g_nolights = true; else if (a.rfind("labels=", 0) == 0) g_labels = atoi(a.c_str() + 7); else if (a == "crops") g_crops = true; else if (a == "glow") { g_glow = true; g_o.fmt = 16; } else if (a == "follow") g_follow = true; else if (a == "keeptimer") { PROCESS_POWER_THROTTLING_STATE ps{PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0}; printf("exact timer kept while covered: %d\n", SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ps, sizeof ps)); } else if (a == "vsync") g_vsync = 1; else if (a.rfind("cap=", 0) == 0) g_cap = atof(a.c_str() + 4); else if (a.rfind("remake=", 0) == 0) g_remake = atoi(a.c_str() + 7); else if (a.rfind("laps=", 0) == 0) { g_laps = atoi(a.c_str() + 5); g_o.often = false; g_o.trans = true; } else if (a.rfind("lie=", 0) == 0) g_lie = atoi(a.c_str() + 4); else if (a.rfind("free=", 0) == 0) g_free = atoi(a.c_str() + 5); else if (a == "movers") g_o.movers = true; else if (a == "revz") g_o.revz = true; else if (a == "denysrv") g_o.denysrv = true; else if (a == "stencil") g_o.stencil = true; else if (a == "midread") g_o.midread = true; else if (a == "trans") g_o.trans = true; else if (a == "trans7") g_o.trans = g_o.trans7 = true; else if (a == "only7") g_o.trans7 = true; else if (a == "gbv") g_o.gbv = true; else if (a == "common") g_o.common = true; else if (num("own=") > 0) g_o.own = num("own="); else if (num("mid=") > 0) g_o.mid = num("mid="); else if (num("tparts=") > 0) g_o.tparts = num("tparts="); else if (a == "debug") g_o.nodebug = false; else if (num("resize=") > 0) g_o.resize = num("resize="); else if (num("watch=") > 0) g_o.watch = num("watch="); else if (a == "still") g_o.still = true; else if (a == "one") g_o.one = true; else if (a == "dread") g_o.dread = true; else if (a == "cbvp") g_o.cbvp = true; else if (a == "cols") g_o.cols = true; else if (a == "mover") g_o.mover = true; else if (a == "nocap") g_o.nocap = true; else if (a == "trace") g_o.trace = true; else if (a == "nosrv") g_o.nosrv = true; else if (a == "after") g_o.after = true; else if (a == "times") g_o.times = g_t.on = true; else if (a == "nodebug") g_o.nodebug = true; else if (a == "defer") g_o.defer = true; else if (a == "a2c") g_o.a2c = true; else if (a == "query") g_o.query = true; else if (a == "front") g_o.front = true; else if (a == "often") g_o.often = true; else if (a.compare(0, 8, "adapter=") == 0) g_o.adapter = a.substr(8); else if (num("fmt=") > 0) g_o.fmt = num("fmt="); else if (num("seq=") > 0) g_o.seq = num("seq="); else if (num("truth=") > 0) g_o.truth = num("truth=");
        else { Input in{}; if (sscanf_s(a.c_str(), "%c:%llu:%d:%d", &in.kind, 1, &in.frame, &in.x, &in.y) >= 2) g_input.push_back(in); else { printf("unknown option %s\n", argv[i]); return 1; } } }
    printf("options:"); for (int i = 1; i < argc; ++i) printf(" %s", argv[i]); puts("");
    if (!g_input.empty()) { PatchFn("GetCursorPos", (void*)&FakePos); PatchFn("GetAsyncKeyState", (void*)&FakeKey); PatchFn("GetForegroundWindow", (void*)&FakeFront); }
    BuildScene(); MakeWindow(argv[1]); if (api == 11) Dx11(n, s); else Dx12(n, s); printf("EDGE reads=%u at the edge by asking=%u by message=%u against its picture=%u\n", g_edge_reads, g_edges, g_edge_msgs, g_edge_pic); puts("done"); return 0;
}
