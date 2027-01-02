// Option "trace": puts a timestamp behind every dispatch, draw and copy on D3D12 command lists that are not the game's own, and prints at the end which pass cost what, who recorded it and what it copied.
#pragma once
#include <d3d12.h>
#include <dbghelp.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#pragma comment(lib, "dbghelp.lib")
namespace trace {
using L = ID3D12GraphicsCommandList; constexpr UINT kMax = 60000, kList = 400;
struct Op { std::string what; void* at[8]; UINT slot; }; struct Open { UINT base = 0; std::vector<Op> ops; bool on = false; };
inline std::mutex m; inline std::map<L*, Open> open; inline std::vector<std::vector<Op>> closed; inline std::set<L*> mine; inline ComPtr<ID3D12QueryHeap> heap; inline ComPtr<ID3D12Resource> back; inline UINT used = 0; inline double hz = 0; inline bool armed = false; inline void* old[64];
inline thread_local bool inside = false;
inline const char* Fmt(DXGI_FORMAT f) { switch (f) { case 10: return "RGBA16F"; case 28: case 27: case 29: return "RGBA8"; case 34: return "RG16F"; case 41: case 39: case 40: return "R32F"; case 54: return "R16F"; case 61: return "R8"; case 26: return "RG11B10F"; case 2: return "RGBA32F"; case 24: return "RGB10A2"; default: { static thread_local char b[16]; sprintf_s(b, "fmt%d", (int)f); return b; } } }
inline std::string Res(ID3D12Resource* r) { if (!r) return "none"; const auto d = r->GetDesc(); char b[90]; if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) sprintf_s(b, "buffer %llu B", d.Width); else sprintf_s(b, "%llux%u %s%s", d.Width, d.Height, Fmt(d.Format), d.SampleDesc.Count > 1 ? " MS" : ""); return b; }
inline void Mark(L* l, std::string what)
{
    if (!armed || inside) return; std::lock_guard<std::mutex> g(m); if (mine.count(l)) return; inside = true; auto& o = open[l];
    if (!o.on) { if (used + kList > kMax) { inside = false; return; } if (!heap) { ComPtr<ID3D12Device> d; l->GetDevice(IID_PPV_ARGS(&d)); D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kMax, 0}; D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK}; D3D12_RESOURCE_DESC r{}; r.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; r.Width = kMax * 8; r.Height = r.DepthOrArraySize = r.MipLevels = 1; r.SampleDesc.Count = 1; r.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; if (FAILED(d->CreateQueryHeap(&q, IID_PPV_ARGS(&heap))) || FAILED(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &r, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back)))) { armed = false; inside = false; return; } }
        o.on = true; o.base = used; used += kList; o.ops.clear(); }
    if (o.ops.size() + 1 < kList) { Op p; p.what = std::move(what); memset(p.at, 0, sizeof p.at); CaptureStackBackTrace(2, 8, p.at, nullptr); p.slot = o.base + UINT(o.ops.size()); l->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, p.slot); o.ops.push_back(std::move(p)); }
    inside = false;
}
#define NA_ORG(i, T) reinterpret_cast<T>(old[i])
// The first mark on a list goes in front of its first pass.
inline void First(L* l) { bool need; { std::lock_guard<std::mutex> g(m); auto i = open.find(l); need = i == open.end() || !i->second.on; } if (need) Mark(l, "start"); }
inline void STDMETHODCALLTYPE Draw(L* l, UINT a, UINT b, UINT c, UINT d) { First(l); NA_ORG(12, decltype(&Draw))(l, a, b, c, d); char t[60]; sprintf_s(t, "draw %u", a); Mark(l, t); }
inline void STDMETHODCALLTYPE Dispatch(L* l, UINT a, UINT b, UINT c) { First(l); NA_ORG(14, decltype(&Dispatch))(l, a, b, c); char t[60]; sprintf_s(t, "dispatch %ux%ux%u", a, b, c); Mark(l, t); }
inline void STDMETHODCALLTYPE CopyB(L* l, ID3D12Resource* d, UINT64 a, ID3D12Resource* s, UINT64 b, UINT64 n) { First(l); NA_ORG(15, decltype(&CopyB))(l, d, a, s, b, n); char t[60]; sprintf_s(t, "copy buffer %llu B", n); Mark(l, t); }
inline void STDMETHODCALLTYPE CopyT(L* l, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* b) { First(l); NA_ORG(16, decltype(&CopyT))(l, d, x, y, z, s, b); Mark(l, "copy region " + Res(s->pResource) + " to " + Res(d->pResource)); }
inline void STDMETHODCALLTYPE CopyR(L* l, ID3D12Resource* d, ID3D12Resource* s) { First(l); NA_ORG(17, decltype(&CopyR))(l, d, s); Mark(l, "copy " + Res(s) + " to " + Res(d)); }
inline void STDMETHODCALLTYPE Resolve(L* l, ID3D12Resource* d, UINT a, ID3D12Resource* s, UINT b, DXGI_FORMAT f) { First(l); NA_ORG(19, decltype(&Resolve))(l, d, a, s, b, f); Mark(l, "resolve " + Res(s)); }
inline void STDMETHODCALLTYPE Indirect(L* l, ID3D12CommandSignature* c, UINT n, ID3D12Resource* a, UINT64 x, ID3D12Resource* k, UINT64 y) { First(l); NA_ORG(59, decltype(&Indirect))(l, c, n, a, x, k, y); Mark(l, "indirect"); }
inline HRESULT STDMETHODCALLTYPE Close(L* l) { { std::lock_guard<std::mutex> g(m); auto i = open.find(l); if (i != open.end() && i->second.on) { l->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i->second.base, UINT(i->second.ops.size()), back.Get(), UINT64(i->second.base) * 8); closed.push_back(std::move(i->second.ops)); open.erase(i); } } return NA_ORG(9, decltype(&Close))(l); }
inline void Install(L* l) { void** v = *reinterpret_cast<void***>(l); DWORD p; VirtualProtect(v, 64 * 8, PAGE_READWRITE, &p); auto put = [&](int i, void* f) { old[i] = v[i]; v[i] = f; }; put(9, (void*)&Close); put(12, (void*)&Draw); put(14, (void*)&Dispatch); put(15, (void*)&CopyB); put(16, (void*)&CopyT); put(17, (void*)&CopyR); put(19, (void*)&Resolve); put(59, (void*)&Indirect); printf("trace installed\n"); }
inline std::string Who(void* const* at)
{
    static const bool ready = [] { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES); return SymInitialize(GetCurrentProcess(), getenv("TRACE_PDB"), TRUE) != 0; }(); std::string s; int shown = 0;
    for (int i = 0; ready && i < 8 && at[i] && shown < 5; ++i) { HMODULE h = nullptr; char n[MAX_PATH]{}; if (!GetModuleHandleExA(6, (LPCSTR)at[i], &h) || h == GetModuleHandleA(nullptr)) continue; GetModuleFileNameA(h, n, MAX_PATH); const char* b = strrchr(n, 92); b = b ? b + 1 : n; char buf[sizeof(SYMBOL_INFO) + 400]{}; auto* y = (SYMBOL_INFO*)buf; y->SizeOfStruct = sizeof(SYMBOL_INFO); y->MaxNameLen = 399; DWORD64 o = 0; if (!s.empty()) s += " < "; const bool ours = strstr(b, "dxgi") != nullptr; if (ours) { char t2[60]; sprintf_s(t2, "NA+%llX", (unsigned long long)((char*)at[i] - (char*)h)); s += t2; } else { char t[80]; sprintf_s(t, "%s+0x%llX", b, (unsigned long long)((char*)at[i] - (char*)h)); s += t; if (!ours) { ++shown; if (shown >= 1) break; } } ++shown; }
    return s;
}
inline void Print(double hertz)
{
    armed = false; if (!back) { puts("TRACE nothing was recorded"); return; } UINT64* v; if (FAILED(back->Map(0, nullptr, (void**)&v))) return; struct Sum { double ms = 0; UINT n = 0; std::string who; }; std::map<std::string, std::map<size_t, std::map<std::string, Sum>>> all; std::map<std::string, std::pair<UINT, double>> lists;
    for (auto& c : closed) { if (c.size() < 2) continue; const std::string key = "list with " + std::to_string(c.size() - 1) + " passes, first: " + c[1].what; const double whole = (v[c.back().slot] - v[c[0].slot]) * 1000.0 / hertz; if (whole < 0 || whole > 1000) continue; auto& k = lists[key]; ++k.first; k.second += whole; for (size_t i = 1; i < c.size(); ++i) { auto& s = all[key][i][c[i].what]; s.ms += (v[c[i].slot] - v[c[i - 1].slot]) * 1000.0 / hertz; if (!s.n++) s.who = Who(c[i].at); } }
    printf("TRACE lists closed=%zu\n", closed.size()); for (auto& [k, t] : lists) { printf("TRACE LIST times=%u mean=%.3f ms | %s\n", t.first, t.second / t.first, k.c_str()); if (t.first < 3) continue; for (auto& [i, w] : all[k]) for (auto& [n, s] : w) printf("TRACE   %3zu %7.3f ms x%u %s | %s\n", i, s.ms / s.n, s.n, n.c_str(), s.who.c_str()); }
}
} // namespace trace