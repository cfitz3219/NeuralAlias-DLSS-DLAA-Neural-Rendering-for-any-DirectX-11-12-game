// Calls stack of the drawing thread when a Present has lasted 3 ms: which wait it sits in.
#pragma once
#include <windows.h>
#include <psapi.h>
#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#pragma comment(lib, "psapi.lib")
namespace presentstack {
inline std::atomic<long long> since{0}; inline std::atomic<int> taken{0}, longer{0}, all{0}; inline HANDLE game = nullptr; inline std::vector<std::vector<DWORD64>> stacks;
inline long long Q() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; } inline long long F() { static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }(); return f.QuadPart; }
inline bool Up(CONTEXT& c) { __try { DWORD64 base = 0, frame = 0; void* h = nullptr; auto* e = RtlLookupFunctionEntry(c.Rip, &base, nullptr); if (!e) { c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; } else RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, e, &c, &h, &frame, nullptr); return true; } __except (1) { return false; } }
inline void Watch() { stacks.reserve(400); std::vector<DWORD64> s; long long done = 0; for (;;) { const long long at = since.load(); if (!at || at == done || (Q() - at) * 1000 < 3 * F()) { YieldProcessor(); continue; }
        done = at; if (stacks.size() >= 300) continue; s.clear(); s.reserve(40); if (SuspendThread(game) == DWORD(-1)) continue; CONTEXT c{}; c.ContextFlags = CONTEXT_FULL; if (GetThreadContext(game, &c)) for (int i = 0; i < 32 && c.Rip; ++i) { s.push_back(c.Rip); if (!Up(c)) break; } ResumeThread(game); if (since.load() == at) stacks.push_back(s); } }
inline void WatchThread() { Watch(); }
inline bool on = false;
inline void Begin(bool kept) { static const bool want = GetEnvironmentVariableA("PRESENT_STACK", nullptr, 0) != 0; if (!want) return; if (!game) { DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &game, 0, FALSE, DUPLICATE_SAME_ACCESS); std::thread(WatchThread).detach(); } if (kept) { ++all; since = Q(); } }
inline void End() { if (const long long a = since.exchange(0); a && (Q() - a) * 1000 >= 3 * F()) ++longer; }
inline std::string Name(DWORD64 a) { HMODULE m = nullptr; if (!GetModuleHandleExA(6, (LPCSTR)a, &m)) return "?"; char p[MAX_PATH]{}; GetModuleFileNameA(m, p, MAX_PATH); const char* n = strrchr(p, '\\'); char o[320]; const bool own = strstr(p, "run12\\dxgi") != nullptr; sprintf_s(o, "%s%s+0x%llX", own ? "NA:" : "", n ? n + 1 : p, a - (DWORD64)m); return o; }
inline void Print() { if (!game) return; printf("PRESENT calls %d, of 3 ms or more %d, stacks %zu\n", all.load(), longer.load(), stacks.size()); std::map<std::string, int> seen; for (auto& s : stacks) { std::string l; for (auto a : s) l += Name(a) + " < "; ++seen[l]; } std::vector<std::pair<int, std::string>> v; for (auto& [k, n] : seen) v.push_back({n, k}); std::sort(v.rbegin(), v.rend()); for (size_t i = 0; i < v.size() && i < 5; ++i) printf("PRESENT stack x%d: %s\n", v[i].first, v[i].second.c_str()); }
}
