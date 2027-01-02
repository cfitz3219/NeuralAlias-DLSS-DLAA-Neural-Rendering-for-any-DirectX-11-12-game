// Trial, off unless [present] remembered_size=1 in NeuralAliasHost.ini. Included by overlay.cpp alone.
// A game that resizes while it runs but insists on a size it remembers: at its own ResizeBuffers call that number is looked
// for in what the calling code holds (its registers and stack, one step further, the program's own variables, then a second
// step; never the whole memory). One place at a time gets the smaller size while the game is told its full one, so its own comparison makes
// it resize. No game code is called. The number stays while the level is in use: put back at once, a game that compares it on
// every picture took its own size back (test game, DX11 and DX12, 2027-01-02). That is also the way out: when another size is
// wanted it goes back first, while the game is still told the smaller size, and the game asks for its own size by itself.
// The place counts as found only when the game itself asks for the smaller size. Every other place is put back after a few pictures.
#pragma once
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/native_present/size_spoof.hpp"
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace na::native_present::remembered {
enum class State : uint32_t { Idle, Trying, Taken, Held, Leaving, Over };
constexpr size_t kStackBytes = 32 * 1024, kNear = 2048, kFar = 1024, kPlaces = 48, kObjects = 30000;
constexpr uint64_t kSearchMs = 60;      // the second step ends after this long
constexpr uint32_t kPictures = 4;       // a changed place that makes the game ask for nothing within these is not it
constexpr uint32_t kLeave = 20;         // put back, and the game has not asked for its own size within these: it is told as any other

inline std::mutex g_m;
inline State g_state_now = State::Idle;
inline std::vector<uint32_t*> g_places;
inline size_t g_at = 0;
inline uint32_t* g_found = nullptr;
inline Size g_own{}, g_small{};
inline uint32_t g_pictures = 0, g_tried = 0;
inline bool g_changed = false;
inline DWORD g_thread = 0;              // the thread that hears the full size meanwhile
inline std::unique_ptr<TrueSizeScope> g_truth;

inline bool On()
{
    static const bool on = [] {
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH]{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&g_m), &self) || !GetModuleFileNameW(self, path, MAX_PATH)) return false;
        wchar_t* name = wcsrchr(path, L'\\');
        if (!name || wcscpy_s(name + 1, static_cast<size_t>(path + MAX_PATH - name - 1), L"NeuralAliasHost.ini")) return false;
        return GetPrivateProfileIntW(L"present", L"remembered_size", 0, path) == 1;
    }();
    return on;
}
// Memory may go at any time: both answer false then.
inline bool Read(const void* from, void* to, size_t n)
{
    __try { memcpy(to, from, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Both halves at once, and only over what is expected there.
inline bool Swap(uint32_t* at, Size from, Size to)
{
    const LONG64 was = static_cast<LONG64>(uint64_t(from.h) << 32 | from.w), now = static_cast<LONG64>(uint64_t(to.h) << 32 | to.w);
    __try { return InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(at), now, was) == was; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

#if defined(_M_X64)
class Search {
public:
    explicit Search(Size own) : own_(own) { GetCurrentThreadStackLimits(&stack_low_, &stack_high_); }
    std::vector<uint32_t*> Run()
    {
        CONTEXT c{};
        RtlCaptureContext(&c);
        bool game = false;
        for (int i = 0; i < 64 && c.Rip; ++i) { // up to the game's function, with the registers it had at the call
            if (GameCaller(reinterpret_cast<const void*>(c.Rip))) { game = true; break; }
            DWORD64 base = 0, frame = 0;
            void* data = nullptr;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
            if (f) RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
            else if (c.Rsp >= stack_low_ && c.Rsp + 8 <= stack_high_) { c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp); c.Rsp += 8; }
            else break;
        }
        if (!game) return {};
        for (const DWORD64 r : {c.Rbx, c.Rbp, c.Rsi, c.Rdi, c.R12, c.R13, c.R14, c.R15}) Object(r, kNear, true);
        const uintptr_t end = (std::min)(static_cast<uintptr_t>(stack_high_), static_cast<uintptr_t>(c.Rsp) + kStackBytes);
        for (uintptr_t p = static_cast<uintptr_t>(c.Rsp) & ~uintptr_t{7}; p + 8 <= end; p += 8) Object(*reinterpret_cast<const uintptr_t*>(p), kNear, true);
        found_[0] = places_.size();
        Step(true);
        found_[1] = places_.size();
        const auto base = reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr)); // the program's own variables come last
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            if (s[i].Characteristics & IMAGE_SCN_MEM_WRITE) Variables(reinterpret_cast<uintptr_t>(base) + s[i].VirtualAddress, s[i].Misc.VirtualSize);
        found_[2] = places_.size();
        Step(false);
        return places_;
    }
    size_t Found(int step) const { return found_[step]; } // places known after: what it holds, one step, the program's variables
    size_t Objects() const { return seen_.size(); }
private:
    void Step(bool follow)
    {
        const std::vector<uintptr_t> next = std::move(next_);
        next_.clear();
        for (const uintptr_t p : next) {
            if (GetTickCount64() - began_ > kSearchMs) return;
            Object(p, kFar, follow);
        }
    }
    static bool Writable(const MEMORY_BASIC_INFORMATION& m) { return m.State == MEM_COMMIT && m.Protect == PAGE_READWRITE; }
    void Pairs(uintptr_t from, const uint32_t* v, size_t n)
    {
        for (size_t i = 0; i + 1 < n && places_.size() < kPlaces; ++i) {
            uint32_t* at = reinterpret_cast<uint32_t*>(from) + i;
            if (v[i] == own_.w && v[i + 1] == own_.h && std::find(places_.begin(), places_.end(), at) == places_.end()) places_.push_back(at);
        }
    }
    void Object(uintptr_t p, size_t size, bool follow)
    {
        if (p < 0x10000 || (p & 7) || (p >= stack_low_ && p < stack_high_) || seen_.size() >= kObjects || !seen_.insert(p).second) return;
        MEMORY_BASIC_INFORMATION m{}, t{};
        if (!VirtualQuery(reinterpret_cast<const void*>(p), &m, sizeof m) || !Writable(m) || m.Type != MEM_PRIVATE) return;
        size = (std::min)(size, static_cast<size_t>(reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize - p)) & ~size_t{7};
        alignas(8) unsigned char copy[kNear];
        if (size < 8 || !Read(reinterpret_cast<const void*>(p), copy, size)) return;
        const auto q = reinterpret_cast<const uintptr_t*>(copy);
        // An object of Windows, the driver or ours begins with a table of functions in their library: not the game's to change.
        if (q[0] > 0x10000 && VirtualQuery(reinterpret_cast<const void*>(q[0]), &t, sizeof t) && t.Type == MEM_IMAGE && !GameCaller(reinterpret_cast<const void*>(q[0]))) return;
        Pairs(p, reinterpret_cast<const uint32_t*>(copy), size / 4);
        if (follow) next_.insert(next_.end(), q, q + (std::min)(size, kFar) / 8);
    }
    void Variables(uintptr_t p, size_t size)
    {
        std::vector<uint32_t> copy;
        for (const uintptr_t end = p + size; p < end;) {
            MEMORY_BASIC_INFORMATION m{};
            if (!VirtualQuery(reinterpret_cast<const void*>(p), &m, sizeof m)) return;
            const uintptr_t to = (std::min)(end, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
            if (m.State == MEM_COMMIT && (m.Protect == PAGE_READWRITE || m.Protect == PAGE_WRITECOPY)) {
                copy.resize((to - p) / 4);
                if (!copy.empty() && Read(reinterpret_cast<const void*>(p), copy.data(), copy.size() * 4)) Pairs(p, copy.data(), copy.size());
            }
            p = to;
        }
    }
    Size own_;
    const uint64_t began_ = GetTickCount64();
    size_t found_[3] = {};
    ULONG_PTR stack_low_ = 0, stack_high_ = 0;
    std::unordered_set<uintptr_t> seen_;
    std::vector<uintptr_t> next_;
    std::vector<uint32_t*> places_;
};
#endif

inline void EndTruth() { if (g_truth && g_thread == GetCurrentThreadId()) g_truth.reset(); } // it counts per thread
inline void Restore(const char* why, bool say = true)
{
    if (!g_changed) return;
    g_changed = false;
    const bool back = Swap(g_places[g_at], g_small, g_own);
    if (say) na::eventlog::Emit("small_window", "remembered_size: the number is put back to %ux%u ok=%d: %s", g_own.w, g_own.h, back ? 1 : 0, why);
}
// The next place that still holds the size gets the smaller one.
inline bool Change()
{
    for (; g_at < g_places.size(); ++g_at)
        if (Swap(g_places[g_at], g_own, g_small)) { g_changed = true; g_pictures = 0; ++g_tried; g_state_now = State::Trying; return true; }
    g_state_now = State::Over;
    EndTruth();
    na::eventlog::Emit("small_window", "remembered_size: over, none of %zu places made the game ask for %ux%u; changed=%u asking_thread=%lu this_thread=%lu", g_places.size(), g_small.w, g_small.h,
                       g_tried, g_thread, GetCurrentThreadId());
    return false;
}
// The game asks for buffers of w x h. On the thread that resizes, before anything else looks at it.
inline void GameAsks(uint32_t w, uint32_t h)
{
    if (!On()) return;
    std::lock_guard<std::mutex> lock(g_m);
    const SizeState st = GetSizeState();
    if (g_state_now == State::Trying) {
        if (w == g_small.w && h == g_small.h) {
            EndTruth();
            g_found = g_places[g_at];
            g_pictures = 0;
            g_state_now = State::Taken;
            na::eventlog::Emit("small_window", "remembered_size: FOUND at place %zu of %zu: the game asks for %ux%u by itself", g_at + 1, g_places.size(), w, h);
        } else if (w == g_own.w && h == g_own.h) { Restore("", false); ++g_at; Change(); }
        return;
    }
    const Size smaller = st.requested;
    if (g_state_now != State::Idle || !st.enabled || !st.request || st.request_window || !w || !h || smaller.w >= w || smaller.h >= h ||
        w != st.request_output.w || h != st.request_output.h) return;
#if defined(_M_X64)
    g_own = {w, h};
    g_small = smaller;
    if (g_found) g_places = {g_found};
    else {
        LARGE_INTEGER a{}, b{}, f{};
        QueryPerformanceCounter(&a);
        Search search(g_own);
        g_places = search.Run();
        QueryPerformanceCounter(&b);
        QueryPerformanceFrequency(&f);
        na::eventlog::Emit("small_window", "remembered_size: %ux%u is in %zu places (held=%zu one_step=%zu variables=%zu), objects=%zu asking_thread=%lu search_ms=%.2f", w, h, g_places.size(),
                           search.Found(0), search.Found(1), search.Found(2), search.Objects(), GetCurrentThreadId(), double(b.QuadPart - a.QuadPart) * 1000 / double(f.QuadPart));
    }
    g_at = 0;
    g_tried = 0;
    g_thread = GetCurrentThreadId();
    if (Change() && !g_truth) g_truth = std::make_unique<TrueSizeScope>(true);
#endif
}
// Once for each picture, after the size layer has decided.
inline void Presented()
{
    if (!On()) return;
    std::lock_guard<std::mutex> lock(g_m);
    const SizeState st = GetSizeState();
    const bool wanted = st.enabled && st.request && !st.request_window && st.requested.w == g_small.w && st.requested.h == g_small.h;
    const bool in_use = st.enabled && !st.request && st.render.w == g_small.w && st.render.h == g_small.h;
    ++g_pictures;
    switch (g_state_now) {
    case State::Trying:
        if (!wanted) { Restore("the level is not wanted any more"); na::eventlog::Emit("small_window", "remembered_size: over at place %zu of %zu", g_at + 1, g_places.size()); EndTruth(); g_state_now = State::Over; }
        else if (g_pictures >= kPictures) { Restore("", false); ++g_at; Change(); }
        break;
    case State::Taken:
        if (in_use) g_state_now = State::Held;
        else if (!wanted) { Restore("the level did not come into use"); g_state_now = State::Over; }
        break;
    case State::Held:
        if (!in_use) { Restore("the level ended"); g_state_now = State::Idle; }
        break;
    case State::Leaving:
        if (!in_use || g_pictures >= kLeave) {
            na::eventlog::Emit("small_window", "remembered_size: on the way back the game %s, pictures=%u", in_use ? "asked for nothing" : "asked for its own size by itself", g_pictures);
            g_state_now = State::Idle;
        }
        break;
    default: break;
    }
}
// Another size is wanted than the one in use. True: not yet to be told, the game is about to ask for its own by itself.
inline bool LeavesFirst(uint32_t w, uint32_t h)
{
    if (!On()) return false;
    std::lock_guard<std::mutex> lock(g_m);
    if (g_state_now == State::Held && (w != g_small.w || h != g_small.h)) {
        Restore("another size is wanted");
        g_pictures = 0;
        g_state_now = State::Leaving;
    }
    return g_state_now == State::Leaving;
}
// Before the game hears that it is to close: what it saves is its own.
inline void Closing()
{
    if (!On()) return;
    std::lock_guard<std::mutex> lock(g_m);
    Restore("the game closes");
    EndTruth();
    g_state_now = State::Over;
}
} // namespace na::native_present::remembered
