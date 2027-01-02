#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/native_present/size_probe.hpp"
#include "host_dx12/native_present/told_size.hpp"
#include "host_dx12/native_present/input_map.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/native_present/front.hpp"
#include <cmath>
#include <cwchar>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>

namespace na::native_present {
namespace {
std::mutex g_mutex, g_install_mutex;
SizeState g_state;
uint64_t g_next = 0;
uint64_t g_request_tick = 0;
// The size the game last heard in a position or resize message, once one of OURS was delivered ({} before that): such a game
// keeps that size until the next message, whatever the size queries say by then.
Size g_heard{}, g_settle_posted{};
const void* g_mode_owner = nullptr; // the chain whose fullscreen is pretended (g_state.mode)
bool g_owed = false;         // the size told changed while the real window did not: the game has to hear it from us
thread_local unsigned t_native = 0, t_game = 0;
uintptr_t g_module_begin = 0, g_module_end = 0;
struct ModuleRange { uintptr_t begin = 0, end = 0; };
std::array<ModuleRange,16> g_game_modules{};
std::atomic<unsigned> g_game_module_count{0};
std::mutex g_modules_mutex;
bool g_installed = false;
bool g_mode_valid = false, g_windowed = true;
LONG_PTR g_window_style = 0;
HMONITOR g_monitor = nullptr;
POINT g_seen_origin{};       // where the attached window's client area was, last time it was not minimized
Size g_seen_client{};        // and its size
HWND g_seen_client_window = nullptr;
HWND g_seen_window = nullptr;
using RectFn = BOOL(WINAPI*)(HWND, LPRECT);
RectFn g_client = nullptr, g_window = nullptr;
using SetWindowPosFn = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using MoveWindowFn = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
SetWindowPosFn g_setpos = nullptr;
MoveWindowFn g_move = nullptr;
std::atomic<uint64_t> g_s_monitor{0}, g_s_modes{0}, g_s_metrics{0}, g_s_outputs{0}, g_s_output_modes{0};
std::atomic<uint64_t> g_s_moves{0}, g_s_clamped{0}, g_s_display_change{0}, g_s_resize_target{0};
std::atomic<uint64_t> g_client_queries{0}, g_window_queries{0}, g_desc_queries{0};
std::atomic<uint64_t> g_size_messages{0}, g_position_messages{0};
std::atomic<uint64_t> g_requests{0}, g_completed{0}, g_failed{0};
std::atomic<double> g_boot_scale{0.0};
std::atomic<bool> g_staged{false}; // see RequestStaged
std::atomic<bool> g_staged_screen{false}; // staged, and the screen is told smaller already
thread_local unsigned t_true_size = 0;
std::atomic<uint64_t> g_win_seen{0}, g_win_mapped{0}, g_win_attached{0};
using CreateWindowExWFn = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using CreateWindowExAFn = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
CreateWindowExWFn g_create_w = nullptr;
CreateWindowExAFn g_create_a = nullptr;
bool g_creation_installed = false;
bool valid(Size s) { return s.w && s.h && s.w <= 65535 && s.h <= 65535; }
bool same(Size a, Size b) { return a.w == b.w && a.h == b.h; }
bool for_window(const SizeState& s, HWND hwnd) { return s.enabled && hwnd && s.hwnd == hwnd; }
// A real output is never smaller than this: a minimized window's client area is empty, and DXGI makes 8 x 8 buffers of it.
constexpr UINT kSmallestOutput = 64;
// The size the window really shows may become the real screen's size: not while it is minimized, unless nothing changes.
bool real_output(const SizeState& s, Size output) {
    if (same(output, s.output)) return true;
    return output.w >= kSmallestOutput && output.h >= kSmallestOutput && !IsIconic(s.hwnd);
}
LPARAM size_lparam(LONG w, LONG h) {
    const auto word = [](LONG v) { return static_cast<WORD>(v < 0 ? 0 : v > 65535 ? 65535 : v); };
    return MAKELPARAM(word(w), word(h));
}
// The frame around the client area of a minimized window, once it is back (its rectangles say nothing now).
RECT restored_frame(HWND hwnd) {
    RECT a{};
    AdjustWindowRectEx(&a, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)) & ~WS_MINIMIZE, GetMenu(hwnd) != nullptr,
                       static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)));
    return a;
}
BOOL real_client(HWND hwnd, RECT* r) { return g_client ? g_client(hwnd, r) : GetClientRect(hwnd, r); }
// The real picture area; the last one it had while the window is minimized.
Size window_size(HWND hwnd) {
    RECT r{};
    const NativeScope native;
    if (hwnd && !IsIconic(hwnd) && real_client(hwnd, &r) && r.right > r.left && r.bottom > r.top) {
        const Size size{static_cast<UINT>(r.right - r.left), static_cast<UINT>(r.bottom - r.top)};
        std::lock_guard<std::mutex> lock(g_mutex);
        if (hwnd == g_state.hwnd) { g_seen_client = size; g_seen_client_window = hwnd; }
        return size;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_seen_client_window == hwnd ? g_seen_client : g_state.output;
}
struct View { told::Told now; Size window{}, mode{}; }; // what is told, and the real things it was made from
View view(const SizeState& s) {
    const auto e = [](Size v) { return told::Extent{v.w, v.h}; };
    View v;
    v.window = window_size(s.hwnd);
    told::Facts f;
    f.window = e(v.window); f.chain = e(s.output); f.buffers = e(s.render);
    f.asked = s.request && s.request_delivered; f.ask = e(s.requested); f.ask_full = e(s.request_output);
    v.mode = s.mode;
    f.mode = e(s.mode);
    v.now = told::Tell(f);
    if (t_true_size && v.now.level) { const Size was = valid(v.mode) ? v.mode : v.window; v.now.level = false; v.now.client = {was.w, was.h}; }
    return v;
}
Size told_client(const SizeState& s) { const auto v = view(s); return {v.now.client.w, v.now.client.h}; }
// Something other than Windows' own answers is told.
bool rewritten(const View& v) { return v.now.level || valid(v.mode); }
LONG bounded(int64_t v) {
    return static_cast<LONG>((v < (std::numeric_limits<LONG>::min)()) ? (std::numeric_limits<LONG>::min)() :
        (v > (std::numeric_limits<LONG>::max)()) ? (std::numeric_limits<LONG>::max)() : v);
}
BOOL WINAPI client_detour(HWND hwnd, LPRECT r) {
    const BOOL ok = g_client(hwnd, r);
    if (ok && GameCaller(_ReturnAddress())) {
        RewriteClientRect(hwnd, r);
        if (r) NoteSizeQuery(SizeApi::ClientRect, _ReturnAddress(), static_cast<uint32_t>(r->right - r->left), static_cast<uint32_t>(r->bottom - r->top));
    }
    return ok;
}
std::atomic<bool> g_hold_window{false}, g_hold_wanted{false};
std::atomic<uint32_t> g_held_changes{0};
bool held_for_game(HWND hwnd, const void* caller, const char* what) {
    if (!g_hold_window.load(std::memory_order_relaxed) || !GameCaller(caller) || GetSizeState().hwnd != hwnd) return false;
    if (g_held_changes.fetch_add(1) < 12) na::eventlog::Emit("small_window", "windowed_demotion: %s of the game's swallowed", what);
    return true;
}
using SetWindowLongPtrFn = LONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
SetWindowLongPtrFn g_setlong_w = nullptr, g_setlong_a = nullptr;
template <SetWindowLongPtrFn* Original> LONG_PTR WINAPI setlong_detour(HWND hwnd, int index, LONG_PTR value) {
    if ((index == GWL_STYLE || index == GWL_EXSTYLE) && held_for_game(hwnd, _ReturnAddress(), "SetWindowLongPtr")) return GetWindowLongPtrW(hwnd, index);
    return (*Original)(hwnd, index, value);
}
BOOL WINAPI setpos_detour(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (!((flags & SWP_NOSIZE) && (flags & SWP_NOMOVE)) && held_for_game(hwnd, _ReturnAddress(), "SetWindowPos")) return TRUE;
    if (GameCaller(_ReturnAddress())) RewriteGameWindowPos(hwnd, &x, &y, &cx, &cy, flags);
    return g_setpos(hwnd, after, x, y, cx, cy, flags);
}
BOOL WINAPI move_detour(HWND hwnd, int x, int y, int cx, int cy, BOOL repaint) {
    if (held_for_game(hwnd, _ReturnAddress(), "MoveWindow")) return TRUE;
    if (GameCaller(_ReturnAddress())) RewriteGameWindowPos(hwnd, &x, &y, &cx, &cy, 0);
    return g_move(hwnd, x, y, cx, cy, repaint);
}
LONG scaled(LONG v, double s) { return bounded(std::llround(double(v) * s)); }
LONG to_virtual(LONG p, LONG o, double s) { return bounded(int64_t(o) + std::llround((double(p) - o) * s)); }
LONG to_physical(LONG v, LONG o, double s) { return bounded(int64_t(o) + std::llround((double(v) - o) / s)); }
// WM_DISPLAYCHANGE carries the primary display's size: in a pretended fullscreen the mode told, otherwise scaled.
LPARAM display_lparam(const ScreenMap& m, LPARAM lp) {
    return m.pretended ? size_lparam(m.advertised.w, m.advertised.h)
                       : size_lparam(scaled(LOWORD(lp), m.sx), scaled(HIWORD(lp), m.sy));
}
bool same_device(const ScreenMap& m, const wchar_t* device) {
    return device ? std::wcscmp(device, m.device) == 0 : m.primary; // null = the primary display
}
BOOL WINAPI window_detour(HWND hwnd, LPRECT r) {
    const BOOL ok = g_window(hwnd, r);
    if (ok && GameCaller(_ReturnAddress())) {
        RewriteWindowRect(hwnd, r);
        if (r) NoteSizeQuery(SizeApi::WindowRect, _ReturnAddress(), static_cast<uint32_t>(r->right - r->left), static_cast<uint32_t>(r->bottom - r->top));
    }
    return ok;
}
// The boot screen's map: the primary monitor, origin at its top-left (no game window yet).
bool boot_map(ScreenMap* m) {
    const double sc = g_boot_scale.load();
    if (!(sc > 0.0 && sc < 1.0)) return false;
    const NativeScope native;
    const POINT zero{0, 0};
    const HMONITOR mon = MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{}; mi.cbSize = sizeof mi;
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
    const LONG w = mi.rcMonitor.right - mi.rcMonitor.left, h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (w <= 0 || h <= 0) return false;
    m->hwnd = nullptr; m->monitor = mon; m->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    m->origin = {mi.rcMonitor.left, mi.rcMonitor.top};
    m->output = {static_cast<UINT>(w), static_cast<UINT>(h)};
    m->advertised = {static_cast<UINT>((std::max)(1L, static_cast<LONG>(std::lround(w * sc)))),
                     static_cast<UINT>((std::max)(1L, static_cast<LONG>(std::lround(h * sc))))};
    m->full = m->output; m->level = true;
    m->sx = double(m->advertised.w) / w; m->sy = double(m->advertised.h) / h;
    m->monitor_rect = mi.rcMonitor; m->work_rect = mi.rcWork;
    wcsncpy_s(m->device, _countof(m->device), mi.szDevice, _TRUNCATE);
    return true;
}
// A game top-level window sized for the virtual screen: real position and size before creation.
bool map_creation(DWORD style, HWND parent, int& x, int& y, int& cx, int& cy) {
    if ((style & WS_CHILD) || parent) return false;
    ScreenMap m;
    if (!boot_map(&m)) return false;
    if (cx == CW_USEDEFAULT || cy == CW_USEDEFAULT || cx <= 0 || cy <= 0) return false;
    const double area = double(cx) * cy, screen = double(m.advertised.w) * m.advertised.h;
    if (area < 0.5 * screen) return false; // splash screens, hidden helpers, message windows
    const LONG ox = m.monitor_rect.left, oy = m.monitor_rect.top;
    cx = static_cast<int>(std::lround(cx / m.sx)); cy = static_cast<int>(std::lround(cy / m.sy));
    const LONG mw = m.monitor_rect.right - m.monitor_rect.left, mh = m.monitor_rect.bottom - m.monitor_rect.top;
    if (cx > mw) cx = mw;
    if (cy > mh) cy = mh;
    if (x != CW_USEDEFAULT) x = to_physical(x, ox, m.sx);
    if (y != CW_USEDEFAULT && x != CW_USEDEFAULT) y = to_physical(y, oy, m.sy);
    return true;
}
void attach_created(HWND hwnd) {
    const double sc = g_boot_scale.load();
    if (!hwnd || !(sc > 0.0 && sc < 1.0)) return;
    RECT r{};
    { const NativeScope native; if (!real_client(hwnd, &r)) return; }
    const LONG w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    const Size out{static_cast<UINT>(w), static_cast<UINT>(h)};
    const Size told{static_cast<UINT>((std::max)(1L, static_cast<LONG>(std::lround(w * sc)))),
                     static_cast<UINT>((std::max)(1L, static_cast<LONG>(std::lround(h * sc))))};
    if (Attach(hwnd, out, told)) {
        ++g_win_attached;
        na::eventlog::Emit("fullscreen_gate", "window_attached hwnd=%p real=%ux%u game_told=%ux%u", static_cast<void*>(hwnd), out.w, out.h, told.w, told.h);
    }
}
HWND WINAPI create_w_detour(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int cx, int cy, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    const bool game = GameCaller(_ReturnAddress());
    bool mapped = false;
    if (game) { ++g_win_seen; mapped = map_creation(style, parent, x, y, cx, cy); }
    const HWND w = g_create_w(ex, cls, name, style, x, y, cx, cy, parent, menu, inst, param);
    if (mapped) { ++g_win_mapped; attach_created(w); }
    return w;
}
HWND WINAPI create_a_detour(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int cx, int cy, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    const bool game = GameCaller(_ReturnAddress());
    bool mapped = false;
    if (game) { ++g_win_seen; mapped = map_creation(style, parent, x, y, cx, cy); }
    const HWND w = g_create_a(ex, cls, name, style, x, y, cx, cy, parent, menu, inst, param);
    if (mapped) { ++g_win_mapped; attach_created(w); }
    return w;
}
}
NativeScope::NativeScope() { ++t_native; }
NativeScope::~NativeScope() { --t_native; }
GameScopeForTest::GameScopeForTest() { ++t_game; }
GameScopeForTest::~GameScopeForTest() { --t_game; }
bool GameCaller(const void* caller) {
    if (t_native) return false;
    if (t_game) return true;
    const auto p = reinterpret_cast<uintptr_t>(caller);
    if (!p || (p >= g_module_begin && p < g_module_end)) return false;
    const unsigned n = g_game_module_count.load(std::memory_order_acquire);
    for (unsigned i=0;i<n;++i) if(p>=g_game_modules[i].begin && p<g_game_modules[i].end) return true;
    return false;
}
bool GameOrD3D11Caller(const void* caller) {
    if (GameCaller(caller)) return true;
    if (t_native || !caller) return false;
    HMODULE owner = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(caller), &owner) && owner && owner == GetModuleHandleW(L"d3d11.dll");
}
uintptr_t GameModuleBase(const void* caller) {
    const auto p = reinterpret_cast<uintptr_t>(caller);
    const unsigned n = g_game_module_count.load(std::memory_order_acquire);
    for (unsigned i=0;i<n;++i) if(p>=g_game_modules[i].begin && p<g_game_modules[i].end) return g_game_modules[i].begin;
    return 0;
}
bool RegisterGameModule(const void* address) {
    if (!address) return false;
    HMODULE module=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address),&module)) return false;
    const auto base=reinterpret_cast<const unsigned char*>(module);
    const auto dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt=reinterpret_cast<const IMAGE_NT_HEADERS*>(base+dos->e_lfanew);
    const uintptr_t begin=reinterpret_cast<uintptr_t>(base), end=begin+nt->OptionalHeader.SizeOfImage;
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    const unsigned n=g_game_module_count.load(std::memory_order_relaxed);
    for(unsigned i=0;i<n;++i) if(g_game_modules[i].begin==begin) return true;
    if(n==g_game_modules.size()) return false;
    g_game_modules[n]={begin,end};
    g_game_module_count.store(n+1,std::memory_order_release);
    return true;
}
namespace {
std::wstring module_path(HMODULE module) {
    wchar_t path[1024] = {};
    const DWORD n = GetModuleFileNameW(module, path, _countof(path));
    return n && n < _countof(path) ? std::wstring(path, n) : std::wstring{};
}
std::wstring folder_of(const std::wstring& path) { return path.substr(0, path.find_last_of(L"\\/") + 1); }
bool inside(const std::wstring& path, const std::wstring& folder) {
    return !folder.empty() && path.size() > folder.size() && _wcsnicmp(path.c_str(), folder.c_str(), folder.size()) == 0;
}
std::wstring game_home() {
    std::wstring home = folder_of(module_path(GetModuleHandleW(nullptr)));
    // The program often sits in a folder of its own inside the game's: Game\Binaries\Win64, Game\bin\x64.
    for (int up = 0; up < 2 && home.size() > 3; ++up) {
        const std::wstring above = folder_of(home.substr(0, home.size() - 1)), last = home.substr(above.size(), home.size() - above.size() - 1);
        bool inner = false;
        for (const wchar_t* usual : {L"win64", L"binaries", L"bin", L"bin64", L"x64", L"retail", L"x86_64"}) inner |= _wcsicmp(last.c_str(), usual) == 0;
        if (!inner) break;
        home = above;
    }
    return home;
}
void learn_module(const void* address, const char* why, bool in_game_folder) {
    if (!address || GameModuleBase(address)) return;
    HMODULE module = nullptr; // a class procedure of the other character set is a handle, not code: it has no module
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(address), &module) || !module) return;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&LearnGameModules), &self);
    if (module == self) return; // NeuralAlias itself always sees the real sizes
    const std::wstring path = module_path(module);
    wchar_t windows[MAX_PATH] = {};
    const UINT n = GetSystemWindowsDirectoryW(windows, _countof(windows));
    if (path.empty() || (n && n < _countof(windows) && inside(path, std::wstring(windows, n) + L"\\"))) return;
    if (in_game_folder) {
        if (!inside(path, game_home())) return; // another program's overlay
        const std::wstring name = path.substr(folder_of(path).size());
        for (const wchar_t* wrapper : {L"dxgi.dll", L"d3d11.dll", L"d3d12.dll"})
            if (_wcsicmp(name.c_str(), wrapper) == 0) return; // stands in for Windows' own file
    }
    const bool ok = RegisterGameModule(address);
    na::eventlog::Emit("small_window", "game_module file=%ls why=%s registered=%d",
                       path.substr(folder_of(path).size()).c_str(), why, ok ? 1 : 0);
}
}
bool GameInputCaller(const void* caller) {
    if (GameCaller(caller)) return true;
    const auto p = reinterpret_cast<uintptr_t>(caller);
    if (t_native || !p || (p >= g_module_begin && p < g_module_end)) return false;
    // One answer per library, kept: a game asks thousands of times a second.
    struct Known { uintptr_t begin = 0, end = 0; bool game = false; };
    static std::array<Known, 64> known{};
    static std::atomic<unsigned> count{0};
    static std::mutex learning;
    const auto find = [&](unsigned n) { for (unsigned i = 0; i < n; ++i) if (p >= known[i].begin && p < known[i].end) return int(known[i].game); return -1; };
    if (const int answer = find(count.load(std::memory_order_acquire)); answer >= 0) return answer != 0;
    std::lock_guard<std::mutex> lock(learning);
    const unsigned n = count.load(std::memory_order_relaxed);
    if (const int answer = find(n); answer >= 0) return answer != 0;
    HMODULE module = nullptr;
    if (n == known.size() || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(caller), &module) || !module) return false;
    const auto base = reinterpret_cast<const unsigned char*>(module);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const std::wstring path = module_path(module), name = path.substr(folder_of(path).size());
    const std::wstring home = game_home();
    bool game = !path.empty() && inside(path, home);
    for (const wchar_t* other : {L"dxgi", L"d3d", L"dinput", L"xinput", L"version.", L"winmm.", L"reshade", L"opengl32"})
        game = game && _wcsnicmp(name.c_str(), other, wcslen(other)) != 0;
    known[n] = {reinterpret_cast<uintptr_t>(base), reinterpret_cast<uintptr_t>(base) + nt->OptionalHeader.SizeOfImage, game};
    count.store(n + 1, std::memory_order_release);
    return game;
}
void LearnGameModules(HWND hwnd, const void* swapchain_caller) {
    const NativeScope native;
    // The class's procedure, not the window's current one: overlays put theirs on the window, never on the class.
    if (hwnd && IsWindow(hwnd)) {
        learn_module(reinterpret_cast<const void*>(GetClassLongPtrW(hwnd, GCLP_WNDPROC)), "window", false);
        learn_module(reinterpret_cast<const void*>(GetClassLongPtrA(hwnd, GCLP_WNDPROC)), "window", false);
    }
    learn_module(swapchain_caller, "swap_chain", true);
}
bool InstallSizeHooks() {
    std::lock_guard<std::mutex> install(g_install_mutex);
    if (g_installed) return true;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&InstallSizeHooks), &module)) return false;
    const auto base = reinterpret_cast<const unsigned char*>(module);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    g_module_begin = reinterpret_cast<uintptr_t>(base);
    g_module_end = g_module_begin + nt->OptionalHeader.SizeOfImage;
    if(!RegisterGameModule(GetModuleHandleW(nullptr))) return false;
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (!u || !na::hooking::Initialize()) return false;
    if (!na::hooking::BeginInstallWait("native-present size")) { na::hooking::Shutdown(); return false; }
    const auto c = reinterpret_cast<void*>(GetProcAddress(u, "GetClientRect"));
    const auto w = reinterpret_cast<void*>(GetProcAddress(u, "GetWindowRect"));
    const bool ok = c && w && na::hooking::PrepareHook(c, reinterpret_cast<void*>(&client_detour), reinterpret_cast<void**>(&g_client)) &&
        na::hooking::PrepareHook(w, reinterpret_cast<void*>(&window_detour), reinterpret_cast<void**>(&g_window));
    const auto sp = reinterpret_cast<void*>(GetProcAddress(u, "SetWindowPos"));
    const auto mv = reinterpret_cast<void*>(GetProcAddress(u, "MoveWindow"));
    const bool moves = ok && sp && mv && na::hooking::PrepareHook(sp, reinterpret_cast<void*>(&setpos_detour), reinterpret_cast<void**>(&g_setpos)) &&
        na::hooking::PrepareHook(mv, reinterpret_cast<void*>(&move_detour), reinterpret_cast<void**>(&g_move));
    const auto lw = reinterpret_cast<void*>(GetProcAddress(u, "SetWindowLongPtrW"));
    const auto la = reinterpret_cast<void*>(GetProcAddress(u, "SetWindowLongPtrA"));
    const bool styles = !g_hold_wanted.load() || (moves && lw && la && na::hooking::PrepareHook(lw, reinterpret_cast<void*>(&setlong_detour<&g_setlong_w>), reinterpret_cast<void**>(&g_setlong_w)) &&
        na::hooking::PrepareHook(la, reinterpret_cast<void*>(&setlong_detour<&g_setlong_a>), reinterpret_cast<void**>(&g_setlong_a)));
    if (!ok || !moves || !styles) { na::hooking::AbandonInstall(); na::hooking::Shutdown(); return false; }
    if (!na::hooking::CommitInstall()) { na::hooking::Shutdown(); return false; }
    g_installed = true;
    return true;
}
bool Attach(HWND hwnd, Size output, Size render) {
    if (!hwnd || !IsWindow(hwnd) || !valid(output) || !valid(render)) return false;
    DWORD pid = 0; GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.enabled && g_state.hwnd == hwnd) return same(output, g_state.output) && same(render, g_state.render);
    g_mode_owner = nullptr;
    g_owed = false;
    g_state = {hwnd, output, render, {}, ++g_next, 0, true};
    g_heard = g_settle_posted = {};
    g_mode_valid = false;
    return true;
}
void Detach(HWND hwnd) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_state.hwnd == hwnd) { g_heard = g_settle_posted = {}; g_state = {}; g_mode_owner = nullptr; g_owed = false; g_mode_valid = false; ++g_next; }
}
SizeState GetSizeState() { std::lock_guard<std::mutex> lock(g_mutex); return g_state; }
void ObserveWindowMode(HWND hwnd, bool windowed) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const NativeScope native;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE) & (WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE);
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!for_window(g_state, hwnd)) return;
    if (!g_mode_valid || g_windowed != windowed || g_window_style != style || g_monitor != monitor) {
        g_windowed = windowed; g_window_style = style; g_monitor = monitor; g_mode_valid = true;
        g_state.mode_generation = ++g_next;
    }
}
bool GetInputGeometry(InputGeometry* out, bool told) {
    if (!out) return false;
    const auto s = GetSizeState();
    if (!s.enabled) return false;
    NativeScope native;
    RECT r{}; POINT origin{};
    if (!real_client(s.hwnd, &r) || r.right <= r.left || r.bottom <= r.top || !ClientToScreen(s.hwnd, &origin)) return false;
    r.left += origin.x; r.right += origin.x; r.top += origin.y; r.bottom += origin.y;
    const View v = view(s);
    Size size{v.now.client.w, v.now.client.h};
    if (!told) {
        // While a size is being asked for, or taken back until the game has heard so, the game may go by the old one or by
        // the new one: its buffers, its size messages and its size queries change at different moments. The mouse is given
        // on the smaller of them, so it is never at or past an edge the game knows (a map scrolls there) unless the player
        // put it there. Once all agree this is the one size. Buffers of the game's own size say nothing about its window.
        const auto least = [&size](Size other) {
            if (!valid(other)) return;
            size.w = (std::min)(size.w, other.w);
            size.h = (std::min)(size.h, other.h);
        };
        if (v.now.level || !same(s.render, s.output)) least(s.render);
        std::lock_guard<std::mutex> lock(g_mutex);
        least(g_heard);
    }
    *out = {r, size, s.generation};
    return true;
}
bool RewriteClientRect(HWND hwnd, RECT* r) {
    const auto s = GetSizeState();
    if (!r || !for_window(s, hwnd)) return false;
    const View v = view(s);
    if (!rewritten(v)) return false;
    const auto size = v.now.client;
    *r = {0, 0, static_cast<LONG>(size.w), static_cast<LONG>(size.h)};
    ++g_client_queries; return true;
}
bool RewriteWindowRect(HWND hwnd, RECT* r) {
    const auto s = GetSizeState();
    if (!r || !for_window(s, hwnd)) return false;
    RECT client{};
    const View v = view(s);
    if (!rewritten(v) || !real_client(hwnd, &client)) return false;
    const auto size = v.now.client;
    if (IsIconic(hwnd)) {
        const RECT f = restored_frame(hwnd);
        r->right = bounded(int64_t(r->left) + (f.right - f.left) + size.w);
        r->bottom = bounded(int64_t(r->top) + (f.bottom - f.top) + size.h);
        ++g_window_queries; return true;
    }
    r->right = bounded(int64_t(r->right) - (client.right - client.left) + size.w);
    r->bottom = bounded(int64_t(r->bottom) - (client.bottom - client.top) + size.h);
    ++g_window_queries; return true;
}
bool RewriteDesc(DXGI_SWAP_CHAIN_DESC* d) {
    if (!d) return false;
    const auto s = GetSizeState();
    if (!for_window(s, d->OutputWindow)) return false;
    const View v = view(s);
    if (!v.now.level || g_staged.load()) return false; // the real chain has the size the game gave it
    const auto size = v.now.client;
    d->BufferDesc.Width = size.w; d->BufferDesc.Height = size.h;
    ++g_desc_queries; return true;
}
bool RewriteDesc1(HWND hwnd, DXGI_SWAP_CHAIN_DESC1* d) {
    if (!d) return false;
    const auto s = GetSizeState();
    if (!for_window(s, hwnd)) return false;
    const View v = view(s);
    if (!v.now.level || g_staged.load()) return false;
    const auto size = v.now.client;
    d->Width = size.w; d->Height = size.h;
    ++g_desc_queries; return true;
}
UINT ResizeMessage() {
    static const UINT id = RegisterWindowMessageW(L"NeuralAlias.RenderSmall.Resize.v1");
    return id;
}
bool RewriteResizeTarget(HWND hwnd, DXGI_MODE_DESC* mode) {
    if (!mode) return false;
    const auto s = GetSizeState();
    if (!for_window(s, hwnd)) return false;
    // Any mode the size of the smaller screen the game is told about: the real target stays the full size in every window
    // mode. Not during a real window resize: the physical size is changing then.
    const View v = view(s);
    if (!v.now.level || s.request_window || mode->Width != v.now.client.w || mode->Height != v.now.client.h) return false;
    mode->Width = v.now.screen.w; mode->Height = v.now.screen.h;
    ++g_s_resize_target;
    return true;
}
UINT DisplayChangeMessage() {
    static const UINT id = RegisterWindowMessageW(L"NeuralAlias.RenderSmall.DisplayChange.v1");
    return id;
}
UINT PositionMessage() {
    static const UINT id = RegisterWindowMessageW(L"NeuralAlias.RenderSmall.Position.v1");
    return id;
}
namespace {
UINT settle_message(bool position) {
    static const UINT ids[2] = {RegisterWindowMessageW(L"NeuralAlias.RenderSmall.SettleSize.v1"),
                                RegisterWindowMessageW(L"NeuralAlias.RenderSmall.SettlePosition.v1")};
    return ids[position ? 1 : 0];
}
void note_heard(Size size, bool ours) {
    NoteToldSize(size);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (ours || valid(g_heard) || valid(g_state.mode)) g_heard = size;
    g_owed = false;
}
}
bool SizeOutOfStep() {
    const auto s = GetSizeState();
    if (!s.enabled) return false;
    const Size size = told_client(s);
    std::lock_guard<std::mutex> lock(g_mutex);
    return valid(size) && (g_owed || (valid(g_heard) && !same(g_heard, size)));
}
bool SettleHeardSize() {
    const auto s = GetSizeState();
    if (!s.enabled || s.request || IsIconic(s.hwnd)) return false; // settled by the request, or not now
    const Size size = told_client(s);
    const HWND hwnd = s.hwnd;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!valid(size) || (!g_owed && (!valid(g_heard) || same(g_heard, size)))) { g_settle_posted = {}; return false; }
        if (same(g_settle_posted, size)) return false; // on its way
        g_settle_posted = size;
    }
    const WPARAM told = (static_cast<WPARAM>(size.w) << 16) | size.h;
    const bool position = PostMessageW(hwnd, settle_message(true), told, 0) != FALSE;
    if (!PostMessageW(hwnd, settle_message(false), told, 0) && !position) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_settle_posted = {};
        return false;
    }
    return true;
}
bool FollowWithResize(uint64_t token) {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_state.enabled || !token || g_state.request != token) return false;
        hwnd = g_state.hwnd;
    }
    // As Windows does for a real resize: the changed position first, then the size.
    const bool position = PositionMessage() && PostMessageW(hwnd, PositionMessage(), static_cast<WPARAM>(token), 0);
    return PostMessageW(hwnd, ResizeMessage(), static_cast<WPARAM>(token), 0) || position;
}
TrueSizeScope::TrueSizeScope(bool on) : on_(on) { if (on_) ++t_true_size; }
TrueSizeScope::~TrueSizeScope() { if (on_) --t_true_size; }
uint64_t RequestStaged(Size render) {
    if (!valid(render)) return 0;
    const Size full = FullSize();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_state.enabled || g_state.request) return 0;
    g_state.requested = render; g_state.request = ++g_next; g_state.request_delivered = true; g_state.request_window = false;
    g_request_tick = GetTickCount64();
    g_state.request_output = valid(full) ? full : g_state.output;
    g_staged_screen.store(false);
    g_staged.store(true);
    ++g_requests;
    return g_state.request;
}
void SetStaged(bool on) { g_staged.store(on); }
bool TurnStaged(uint64_t token) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_state.enabled || !token || g_state.request != token || g_state.request_window) return false;
    g_state.request_delivered = true;
    g_request_tick = GetTickCount64();
    g_staged_screen.store(false);
    g_staged.store(true);
    return true;
}
bool StagedScreenToo() {
    const SizeState s = GetSizeState();
    if (!g_staged.load() || !s.enabled || !s.request) return false;
    g_staged_screen.store(true);
    return PostMessageW(s.hwnd, DisplayChangeMessage(), static_cast<WPARAM>(s.request), 0) && FollowWithResize(s.request);
}
bool AdoptRounding(Size asked) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto close = [](UINT a, UINT b) { return (a > b ? a - b : b - a) <= 16; };
    if (!g_state.enabled || !g_state.request || !g_state.request_delivered || g_state.request_window || g_staged.load() || !valid(asked)) return false;
    const Size told = g_state.requested, full = g_state.request_output;
    if (same(told, full) || same(told, asked) || !close(asked.w, told.w) || !close(asked.h, told.h) || asked.w >= full.w || asked.h >= full.h) return false;
    g_state.requested = asked;
    return true;
}
bool WithdrawStaged() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_staged.exchange(false) || !g_state.request) return false;
    g_state.request = 0; g_state.requested = {}; g_state.request_delivered = false; g_state.request_window = false; g_request_tick = 0; g_state.request_output = {};
    if (valid(g_heard)) { g_owed = true; g_settle_posted = {}; }
    ++g_failed;
    return true;
}
void PrepareToHoldGameWindow() { g_hold_wanted.store(true); }
void HoldGameWindow(bool on) { g_hold_window.store(on); }
bool SendSizeNow() {
    const SizeState s = GetSizeState();
    if (!s.enabled || !s.hwnd) return false;
    const Size told = told_client(s);
    const WPARAM size = (static_cast<WPARAM>(told.w) << 16) | told.h;
    // Posted, never sent. A game that draws beside its window may hold a lock across Present which its window procedure waits
    // for; and one that resizes on the window's own thread would be asked to rebuild again from inside its own rebuild.
    bool done = false;
    for (const bool position : {true, false}) {
        const UINT msg = s.request ? position ? PositionMessage() : ResizeMessage() : settle_message(position);
        done |= PostMessageW(s.hwnd, msg, s.request ? static_cast<WPARAM>(s.request) : size, 0) != FALSE;
    }
    return done;
}
bool TellScreenAgain() {
    const SizeState s = GetSizeState();
    if (!s.enabled || !s.hwnd) return false;
    if (s.request) {
        const bool display = PostMessageW(s.hwnd, DisplayChangeMessage(), static_cast<WPARAM>(s.request), 0) != FALSE;
        return FollowWithResize(s.request) || display;
    }
    { std::lock_guard<std::mutex> lock(g_mutex); g_owed = true; g_settle_posted = {}; }
    const NativeScope native;
    PostMessageW(s.hwnd, WM_DISPLAYCHANGE, 32, MAKELPARAM(static_cast<WORD>(GetSystemMetrics(SM_CXSCREEN)), static_cast<WORD>(GetSystemMetrics(SM_CYSCREEN))));
    return SettleHeardSize();
}
uint64_t RequestRenderSize(Size render, bool force, bool display_change_first) {
    const UINT message = display_change_first ? DisplayChangeMessage() : ResizeMessage();
    if (!valid(render) || !message) return 0;
    HWND hwnd = nullptr; uint64_t token = 0;
    const Size full = FullSize();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_state.enabled || g_state.request || (!force && same(render, g_state.render))) return 0;
        hwnd = g_state.hwnd; token = ++g_next;
        g_state.requested = render; g_state.request = token; g_state.request_delivered = false; g_state.request_window = false;
        g_request_tick = GetTickCount64();
        g_state.request_output = valid(full) ? full : g_state.output;
    }
    ++g_requests;
    if (PostMessageW(hwnd, message, static_cast<WPARAM>(token), 0)) return token;
    CompleteResize(token, false, {}); return 0;
}
uint64_t BeginWindowResize(HWND hwnd, Size output, Size render) {
    if (!valid(output) || !valid(render)) return 0;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!for_window(g_state,hwnd) || !real_output(g_state,output)) return 0;
    if (!g_state.request && same(output,g_state.output) && same(render,g_state.render)) return 0;
    // ResizeTarget/display transitions can notify WM_SIZE without changing
    // the physical extent. Its scale is still the old committed scale; it
    // must not replace our pending logical target with that old render size.
    if (g_state.request && !g_state.request_window && same(output,g_state.request_output)) return g_state.request;
    if (g_state.request && g_state.request_delivered && same(output,g_state.request_output) && same(render,g_state.requested)) return g_state.request;
    g_staged.store(false);
    g_state.requested=render; g_state.request=++g_next; g_state.request_delivered=true; g_state.request_window=true;
    g_request_tick=GetTickCount64(); g_state.request_output=output; ++g_requests;
    return g_state.request;
}
bool EndLevelNow(HWND hwnd) {
    const Size full = FullSize();
    if (!valid(LevelSize()) || !valid(full)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!for_window(g_state,hwnd)) return false;
    g_state.requested=g_state.request_output=full; g_state.request=++g_next; g_state.request_delivered=g_state.request_window=true;
    g_request_tick=GetTickCount64(); ++g_requests; g_owed=true; g_settle_posted={};
    return true;
}
MessageAction PrepareSizeMessage(HWND hwnd, UINT& msg, WPARAM& wp, LPARAM& lp, WINDOWPOS& scratch) {
    auto s = GetSizeState();
    if (!for_window(s, hwnd)) return MessageAction::Forward;
    const bool settle = msg == settle_message(true) || msg == settle_message(false);
    if (settle || msg == ResizeMessage() || msg == DisplayChangeMessage() || msg == PositionMessage()) {
        if (settle) {
            const Size now = told_client(s);
            if (s.request || IsIconic(hwnd) || wp != ((static_cast<WPARAM>(now.w) << 16) | now.h)) {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_settle_posted = {}; // overtaken: asked again while it is still needed
                return MessageAction::Consume;
            }
            msg = msg == settle_message(true) ? PositionMessage() : ResizeMessage();
        } else if (!s.request || static_cast<uint64_t>(wp) != s.request) return MessageAction::Consume;
        else {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_state.request != s.request || g_state.hwnd != hwnd) return MessageAction::Consume;
            // Posted before the window was minimized: not told now; the size is told again on the way back.
            if (IsIconic(hwnd)) return MessageAction::Consume;
            g_state.request_delivered = true; s.request_delivered = true;
        }
        if (msg == DisplayChangeMessage()) {
            // From here every screen answer carries the new size. The message itself carries the primary display's,
            // scaled like every other one (left real when the game is told the real screen, or sits on another display).
            const NativeScope native;
            msg = WM_DISPLAYCHANGE; wp = 32;
            lp = MAKELPARAM(static_cast<WORD>(GetSystemMetrics(SM_CXSCREEN)), static_cast<WORD>(GetSystemMetrics(SM_CYSCREEN)));
            ScreenMap m;
            if (GetScreenMap(&m) && m.primary) lp = display_lparam(m, lp);
            ++g_s_display_change;
            return MessageAction::Changed;
        }
        if (msg == PositionMessage()) {
            // Windowing libraries (SDL among them) read the window's size again only when its position or size changed.
            // The real window stays where it is; the size carried and the one it reads are the told size.
            RECT w{}, r{};
            const BOOL got = g_window ? g_window(hwnd, &w) : GetWindowRect(hwnd, &w);
            if (!got || !real_client(hwnd, &r)) return MessageAction::Consume;
            const auto size = told_client(s);
            scratch = {};
            scratch.hwnd = hwnd;
            scratch.x = w.left; scratch.y = w.top;
            scratch.cx = bounded(int64_t(w.right - w.left) - (r.right - r.left) + size.w);
            scratch.cy = bounded(int64_t(w.bottom - w.top) - (r.bottom - r.top) + size.h);
            // SWP_NOCLIENTSIZE | SWP_NOCLIENTMOVE: Windows' default handling must not add a WM_SIZE of the real window.
            scratch.flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | 0x0800 | 0x1000;
            msg = WM_WINDOWPOSCHANGED; wp = 0; lp = reinterpret_cast<LPARAM>(&scratch);
            ++g_position_messages;
            note_heard(size, true);
            return MessageAction::Changed;
        }
        note_heard(told_client(s), true);
        // This changes the logical render canvas, not the OS window state.
        // SIZE_MAXIMIZED asks some engines to restore their monitor dimensions
        // and ignore our smaller client extent. Real WM_SIZE keeps its wParam.
        msg = WM_SIZE; wp = SIZE_RESTORED;
    } else if (msg == WM_SIZE) {
        if (wp == SIZE_MINIMIZED || !LOWORD(lp) || !HIWORD(lp)) return MessageAction::Forward;
        const View v = view(s);
        if (!rewritten(v)) { note_heard({LOWORD(lp), HIWORD(lp)}, false); return MessageAction::Forward; }
        note_heard({v.now.client.w, v.now.client.h}, false);
    } else if (msg == WM_WINDOWPOSCHANGED) {
        if (!lp) return MessageAction::Forward;
        scratch = *reinterpret_cast<const WINDOWPOS*>(lp);
        if ((scratch.flags & SWP_NOSIZE) || IsIconic(hwnd)) return MessageAction::Forward;
        RECT r{};
        if (!real_client(hwnd, &r)) return MessageAction::Forward;
        const View v = view(s);
        const Size size{v.now.client.w, v.now.client.h};
        if (!rewritten(v)) { note_heard(size, false); return MessageAction::Forward; }
        scratch.cx = bounded(int64_t(scratch.cx) - (r.right - r.left) + size.w);
        scratch.cy = bounded(int64_t(scratch.cy) - (r.bottom - r.top) + size.h);
        lp = reinterpret_cast<LPARAM>(&scratch); ++g_position_messages;
        note_heard(size, false);
        return MessageAction::Changed;
    } else if (msg == WM_DISPLAYCHANGE) {
        // lParam = primary display resolution: the virtual screen's, like every other screen size.
        ScreenMap m;
        if (!GetScreenMap(&m) || !m.primary) return MessageAction::Forward;
        lp = display_lparam(m, lp);
        ++g_s_display_change;
        return MessageAction::Changed;
    } else return MessageAction::Forward;
    const auto size = told_client(s);
    lp = MAKELPARAM(size.w, size.h); ++g_size_messages;
    return MessageAction::Changed;
}
Size ToldSize() { const auto s = GetSizeState(); return s.enabled ? told_client(s) : Size{}; }
Size LevelSize() {
    const auto s = GetSizeState();
    if (!s.enabled) return {};
    const auto v = view(s);
    return v.now.level && !g_staged.load() ? Size{v.now.client.w, v.now.client.h} : Size{};
}
Size FullSize() {
    const auto s = GetSizeState();
    if (!s.enabled) return {};
    const auto v = view(s);
    return valid(v.mode) ? v.mode : v.window;
}
Size ChainSizeFor(Size asked, bool ours) {
    const auto s = GetSizeState();
    if (!s.enabled) return asked;
    const auto v = view(s);
    const auto c = told::ChainFor(v.now, {v.mode.w, v.mode.h}, {asked.w, asked.h}, ours);
    return {c.w, c.h};
}
Size MeantMode(Size picked) {
    const auto s = GetSizeState();
    if (!s.enabled) return picked;
    if (g_staged.load() && !g_staged_screen.load()) return picked; // the list it picked from is the real one
    const auto m = told::MeantMode(view(s).now, {picked.w, picked.h});
    return {m.w, m.h};
}
bool SetFullscreenMode(HWND hwnd, const void* owner, Size mode) {
    const Size before = ToldSize();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!valid(mode) || !for_window(g_state, hwnd)) return false;
    g_mode_owner = owner;
    if (same(g_state.mode, mode)) return false;
    g_state.mode = mode;
    if (!same(before, mode)) { g_owed = true; g_settle_posted = {}; }
    return true;
}
void ClearFullscreenMode(const void* owner) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!valid(g_state.mode) || g_mode_owner != owner) return;
    g_state.mode = {}; g_mode_owner = nullptr;
    g_owed = true; g_settle_posted = {};
}
bool SizeOwed() { std::lock_guard<std::mutex> lock(g_mutex); return g_owed; }
bool CompleteResize(uint64_t token, bool success, Size actual) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_state.enabled || !token || g_state.request != token) return false;
    // Asked back to full size, a game may take one of its own (its resolution setting): that is full size for it.
    g_staged.store(false);
    const bool own = same(g_state.requested, g_state.request_output);
    const bool accepted = success && valid(actual) && (own || same(actual, g_state.requested));
    if (accepted) { g_state.render = actual; g_state.output = own ? actual : g_state.request_output; g_state.generation = token; ++g_completed; }
    else ++g_failed;
    g_state.request = 0; g_state.requested = {}; g_state.request_delivered = false; g_state.request_window = false; g_request_tick = 0; g_state.request_output = {};
    return accepted;
}
bool ExpireResize(uint32_t timeout_ms, uint64_t now_ms) {
    if (!now_ms) now_ms = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_state.request || now_ms < g_request_tick || now_ms-g_request_tick < timeout_ms) return false;
    g_staged.store(false);
    g_state.request = 0; g_state.requested = {}; g_state.request_delivered = false; g_state.request_window = false; g_request_tick = 0; g_state.request_output = {};
    ++g_failed; return true;
}
bool CommitBuffers(HWND hwnd, Size output, Size actual) {
    if (!valid(output) || !valid(actual)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!for_window(g_state, hwnd) || g_state.request || !real_output(g_state, output)) return false;
    if (!same(g_state.render, actual) || !same(g_state.output, output)) {
        g_state.render = actual; g_state.output = output; g_state.generation = ++g_next;
    }
    return true;
}
SizeStats GetSizeStats() {
    return {g_client_queries.load(), g_window_queries.load(), g_desc_queries.load(),
        g_size_messages.load(), g_position_messages.load(), g_requests.load(), g_completed.load(), g_failed.load()};
}
uint64_t LastRequestTick() { std::lock_guard<std::mutex> lock(g_mutex); return g_state.request ? g_request_tick : 0; }
void FormatSizeStatus(char* out, uint32_t capacity) {
    if (!out || !capacity) return;
    const auto s = GetSizeState(); const auto c = GetSizeStats(); const Size told = ToldSize();
    std::snprintf(out, capacity,
        "native_size on=%u output=%ux%u render=%ux%u requested=%ux%u told=%ux%u fullscreen_mode=%ux%u generation=%llu pending=%llu queries{client=%llu window=%llu desc=%llu} messages{size=%llu pos=%llu} resize{asked=%llu ok=%llu failed=%llu} mode_generation=%llu",
        s.enabled ? 1u : 0u, s.output.w,s.output.h,s.render.w,s.render.h,s.requested.w,s.requested.h,told.w,told.h,s.mode.w,s.mode.h,
        static_cast<unsigned long long>(s.generation),static_cast<unsigned long long>(s.request),
        static_cast<unsigned long long>(c.client_queries),static_cast<unsigned long long>(c.window_queries),
        static_cast<unsigned long long>(c.desc_queries),static_cast<unsigned long long>(c.size_messages),
        static_cast<unsigned long long>(c.position_messages),static_cast<unsigned long long>(c.requests),
        static_cast<unsigned long long>(c.completed),static_cast<unsigned long long>(c.failed),
        static_cast<unsigned long long>(s.mode_generation));
}
bool GetScreenMap(ScreenMap* out) {
    if (!out) return false;
    const SizeState s = GetSizeState();
    // Fullscreen gate: before the game's window exists, or when the attached window is gone, the boot screen answers.
    if (!s.enabled || !s.hwnd || !IsWindow(s.hwnd)) return boot_map(out);
    View v = view(s);
    if (g_staged.load() && !g_staged_screen.load()) { const Size was = valid(v.mode) ? v.mode : v.window; v.now.level = false; v.now.client = {was.w, was.h}; } // the screen is not smaller yet
    if (!rewritten(v)) return false;
    const Size a{v.now.client.w, v.now.client.h}, real = v.window;
    if (!valid(a) || !valid(real) || (same(a, real) && !v.now.level)) return false;
    if ((!valid(v.mode) && (a.w > real.w || a.h > real.h)) || real.w < kSmallestOutput || real.h < kSmallestOutput) {
        // A smaller picture of ours is never larger than the real window: with such a pair the real screen is told.
        static na::eventlog::Edge refused;
        if (refused.Changed((int64_t(a.w) << 48) ^ (int64_t(a.h) << 32) ^ (int64_t(real.w) << 16) ^ int64_t(real.h)))
            na::eventlog::Emit("virtual_screen", "refused game=%ux%u physical=%ux%u: not a smaller screen; the real one is told", a.w, a.h, real.w, real.h);
        return false;
    }
    ScreenMap m;
    m.hwnd = s.hwnd; m.advertised = a; m.output = real;
    m.full = {v.now.screen.w, v.now.screen.h}; m.pretended = valid(v.mode); m.level = v.now.level;
    m.sx = double(a.w) / real.w; m.sy = double(a.h) / real.h;
    {
        const NativeScope native;
        const bool iconic = IsIconic(s.hwnd) != FALSE;
        if (!iconic && !ClientToScreen(s.hwnd, &m.origin)) return false;
        m.monitor = MonitorFromWindow(s.hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{}; mi.cbSize = sizeof mi;
        if (!m.monitor || !GetMonitorInfoW(m.monitor, &mi)) return false;
        m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        m.monitor_rect = mi.rcMonitor; m.work_rect = mi.rcWork;
        wcsncpy_s(m.device, _countof(m.device), mi.szDevice, _TRUNCATE);
        // A minimized window stands at -32000: its place is where it was last seen.
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!iconic) { g_seen_origin = m.origin; g_seen_window = s.hwnd; }
        else m.origin = g_seen_window == s.hwnd ? g_seen_origin : POINT{mi.rcMonitor.left, mi.rcMonitor.top};
    }
    // One event per change of the virtual screen (scale, monitor or origin).
    static na::eventlog::Edge edge;
    const int64_t key = (int64_t(m.full.w) << 9) ^ (int64_t(m.level) << 1) ^ int64_t(m.pretended) ^ (int64_t(a.w) << 48) ^ (int64_t(a.h) << 32) ^ (int64_t(real.w) << 16) ^ int64_t(real.h) ^
        (int64_t(reinterpret_cast<uintptr_t>(m.monitor)) << 7) ^ (int64_t(m.origin.x) << 20) ^ (int64_t(m.origin.y) << 40);
    if (edge.Changed(key)) {
        const RECT told_rect = MapScreenRect(m, m.monitor_rect);
        na::eventlog::Emit("virtual_screen", "game=%ux%u full=%ux%u level=%d pretended_fullscreen=%d physical=%ux%u scale=%.4fx%.4f monitor=%ldx%ld->%ldx%ld origin=%ld,%ld primary=%d device=%ls",
            a.w, a.h, m.full.w, m.full.h, m.level ? 1 : 0, m.pretended ? 1 : 0, real.w, real.h, m.sx, m.sy, m.monitor_rect.right - m.monitor_rect.left, m.monitor_rect.bottom - m.monitor_rect.top,
            told_rect.right - told_rect.left, told_rect.bottom - told_rect.top, m.origin.x, m.origin.y, m.primary ? 1 : 0, m.device);
    }
    *out = m;
    return true;
}
namespace {
told::Ratio screen_ratio(const ScreenMap& m) {
    if (!m.pretended) return {m.sx, m.sy};
    const auto length = [](LONG a, LONG b) { return b > a ? static_cast<uint32_t>(b - a) : 0u; };
    return told::ScreenRatio({m.advertised.w, m.advertised.h}, {m.output.w, m.output.h},
        {length(m.monitor_rect.left, m.monitor_rect.right), length(m.monitor_rect.top, m.monitor_rect.bottom)}, true);
}
}
RECT MapScreenRect(const ScreenMap& m, RECT r) {
    const auto s = screen_ratio(m);
    const POINT o = m.pretended ? POINT{m.monitor_rect.left, m.monitor_rect.top} : m.origin;
    return {to_virtual(r.left, o.x, s.x), to_virtual(r.top, o.y, s.y), to_virtual(r.right, o.x, s.x), to_virtual(r.bottom, o.y, s.y)};
}
namespace {
bool listed_mode(const ScreenMap& m, UINT* w, UINT* h) {
    // Told it is in a window, a game follows that window. Its own list stays whole: a saved size missing from it could be replaced
    // when the player confirms the game's video settings.
    if (!m.level || g_hold_window.load(std::memory_order_relaxed)) return false;
    const auto e = told::ListedMode({{m.advertised.w, m.advertised.h}, {m.full.w, m.full.h}, true}, {*w, *h});
    *w = e.w; *h = e.h;
    return true;
}
}
bool RewriteMonitorInfo(HMONITOR monitor, MONITORINFO* info) {
    ScreenMap m;
    if (!info || !monitor || !GetScreenMap(&m) || monitor != m.monitor) return false;
    info->rcMonitor = MapScreenRect(m, info->rcMonitor);
    info->rcWork = MapScreenRect(m, info->rcWork);
    ++g_s_monitor; return true;
}
bool RewriteDisplayModeW(const wchar_t* device, DWORD index, DWORD* w, DWORD* h) {
    ScreenMap m;
    if (!w || !h || !GetScreenMap(&m) || !same_device(m, device)) return false;
    if (index == ENUM_CURRENT_SETTINGS && m.pretended) { *w = m.advertised.w; *h = m.advertised.h; ++g_s_modes; return true; }
    UINT mw = *w, mh = *h;
    if (!listed_mode(m, &mw, &mh)) return false;
    *w = mw; *h = mh;
    ++g_s_modes; return true;
}
bool RewriteDisplayModeA(const char* device, DWORD index, DWORD* w, DWORD* h) {
    if (!device) return RewriteDisplayModeW(nullptr, index, w, h);
    wchar_t wide[64] = {};
    if (!MultiByteToWideChar(CP_ACP, 0, device, -1, wide, 63)) return false;
    return RewriteDisplayModeW(wide, index, w, h);
}
bool RewriteScreenMetric(int index, int* value) {
    ScreenMap m;
    if (!value || !GetScreenMap(&m)) return false;
    const bool x = index == SM_CXSCREEN || index == SM_CXFULLSCREEN || index == SM_CXMAXIMIZED || index == SM_CXVIRTUALSCREEN;
    const bool y = index == SM_CYSCREEN || index == SM_CYFULLSCREEN || index == SM_CYMAXIMIZED || index == SM_CYVIRTUALSCREEN;
    if (!x && !y) return false;
    // Primary-display metrics; the virtual-desktop size only when this is the only display.
    if (!m.primary) return false;
    if (index == SM_CXVIRTUALSCREEN || index == SM_CYVIRTUALSCREEN) {
        const NativeScope native;
        if (GetSystemMetrics(SM_CMONITORS) != 1) return false;
    }
    const auto s = screen_ratio(m);
    *value = scaled(*value, x ? s.x : s.y);
    ++g_s_metrics; return true;
}
bool RewriteOutputRect(HMONITOR monitor, RECT* desktop) {
    ScreenMap m;
    if (!desktop || !monitor || !GetScreenMap(&m) || monitor != m.monitor) return false;
    *desktop = MapScreenRect(m, *desktop);
    ++g_s_outputs; return true;
}
bool RewriteOutputMode(HMONITOR monitor, UINT* w, UINT* h) {
    ScreenMap m;
    if (!w || !h || !monitor || !GetScreenMap(&m) || monitor != m.monitor) return false;
    if (!listed_mode(m, w, h)) return false;
    ++g_s_output_modes; return true;
}
bool RewriteGameWindowPos(HWND hwnd, int* x, int* y, int* cx, int* cy, UINT flags) {
    ScreenMap m;
    if (!hwnd || !x || !y || !cx || !cy || !GetScreenMap(&m) || hwnd != m.hwnd) return false;
    RECT wr{}, cr{};
    {
        const NativeScope native;
        const BOOL got_window = g_window ? g_window(hwnd, &wr) : GetWindowRect(hwnd, &wr);
        if (!got_window || !real_client(hwnd, &cr)) return false;
    }
    LONG frame_w = (wr.right - wr.left) - (cr.right - cr.left), frame_h = (wr.bottom - wr.top) - (cr.bottom - cr.top);
    LONG off_x = m.origin.x - wr.left, off_y = m.origin.y - wr.top;
    if (IsIconic(hwnd)) {
        const RECT f = restored_frame(hwnd);
        frame_w = f.right - f.left; frame_h = f.bottom - f.top;
        off_x = -f.left; off_y = -f.top;
    }
    const int was_x = *x, was_y = *y, was_cx = *cx, was_cy = *cy;
    bool clamped = false;
    if (!(flags & SWP_NOSIZE)) {
        // The window frame is real in the game's view too; only the client is scaled.
        LONG w = bounded(std::llround(double(*cx - frame_w) / m.sx)), h = bounded(std::llround(double(*cy - frame_h) / m.sy));
        const LONG mw = m.monitor_rect.right - m.monitor_rect.left, mh = m.monitor_rect.bottom - m.monitor_rect.top;
        if (w > mw) { w = mw; clamped = true; }
        if (h > mh) { h = mh; clamped = true; }
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        *cx = frame_w + w; *cy = frame_h + h;
    }
    if (!(flags & SWP_NOMOVE)) {
        *x = to_physical(*x + off_x, m.origin.x, m.sx) - off_x;
        *y = to_physical(*y + off_y, m.origin.y, m.sy) - off_y;
    }
    ++g_s_moves; if (clamped) ++g_s_clamped;
    na::eventlog::Emit("virtual_screen", "window_pos game=%d,%d %dx%d physical=%d,%d %dx%d flags=0x%x clamped=%d",
        was_x, was_y, was_cx, was_cy, *x, *y, *cx, *cy, flags, clamped ? 1 : 0);
    return true;
}
bool RewriteWindowLimits(HWND hwnd, const MINMAXINFO& before, MINMAXINFO* info) {
    ScreenMap m;
    if (!hwnd || !info || !GetScreenMap(&m) || hwnd != m.hwnd) return false;
    RECT f{};
    if (IsIconic(hwnd)) f = restored_frame(hwnd);
    else {
        RECT w{}, c{};
        const BOOL got = g_window ? g_window(hwnd, &w) : GetWindowRect(hwnd, &w);
        if (!got || !real_client(hwnd, &c)) return false;
        f = {0, 0, (w.right - w.left) - (c.right - c.left), (w.bottom - w.top) - (c.bottom - c.top)};
    }
    const LONG fw = f.right - f.left, fh = f.bottom - f.top;
    bool changed = false;
    const auto size = [&changed](LONG was, LONG& v, LONG frame, double s) {
        if (v == was) return; // Windows' own value: the real screen's
        v = bounded(int64_t(frame) + std::llround(double(int64_t(v) - frame) / s));
        changed = true;
    };
    size(before.ptMaxSize.x, info->ptMaxSize.x, fw, m.sx);
    size(before.ptMaxSize.y, info->ptMaxSize.y, fh, m.sy);
    size(before.ptMinTrackSize.x, info->ptMinTrackSize.x, fw, m.sx);
    size(before.ptMinTrackSize.y, info->ptMinTrackSize.y, fh, m.sy);
    // A fixed smallest size (1024x768, say) never forces the window past the size it really has.
    const LONG most_w = bounded(int64_t(fw) + m.output.w), most_h = bounded(int64_t(fh) + m.output.h);
    if (info->ptMinTrackSize.x != before.ptMinTrackSize.x) info->ptMinTrackSize.x = (std::min)(info->ptMinTrackSize.x, most_w);
    if (info->ptMinTrackSize.y != before.ptMinTrackSize.y) info->ptMinTrackSize.y = (std::min)(info->ptMinTrackSize.y, most_h);
    size(before.ptMaxTrackSize.x, info->ptMaxTrackSize.x, fw, m.sx);
    size(before.ptMaxTrackSize.y, info->ptMaxTrackSize.y, fh, m.sy);
    size(before.ptMaxPosition.x, info->ptMaxPosition.x, 0, m.sx);
    size(before.ptMaxPosition.y, info->ptMaxPosition.y, 0, m.sy);
    return changed;
}
bool RewriteClientArea(HWND hwnd, const RECT& window, RECT* client) {
    ScreenMap m;
    if (!hwnd || !client || IsIconic(hwnd) || !GetScreenMap(&m) || hwnd != m.hwnd) return false;
    // A client area made from the window (the frame taken off, or nothing) fills it as it is; one made from the size the
    // game believes it has fills it only once scaled back. Whichever comes closer to the window is what was meant.
    const auto axis_real = [](LONG whole, LONG part, double s) -> LONG {
        const double back = double(part) / s;
        return std::abs(double(whole) - back) < std::abs(double(whole) - part) ? static_cast<LONG>(std::lround(back)) : part;
    };
    const LONG w = client->right - client->left, h = client->bottom - client->top;
    const LONG rw = axis_real(window.right - window.left, w, m.sx), rh = axis_real(window.bottom - window.top, h, m.sy);
    if (w <= 0 || h <= 0 || (rw == w && rh == h)) return false;
    client->right = client->left + rw; client->bottom = client->top + rh;
    return true;
}
ScreenStats GetScreenStats() {
    return {g_s_monitor.load(), g_s_modes.load(), g_s_metrics.load(), g_s_outputs.load(), g_s_output_modes.load(),
            g_s_moves.load(), g_s_clamped.load(), g_s_display_change.load(), g_s_resize_target.load()};
}
void FormatScreenStatus(char* out, uint32_t capacity) {
    if (!out || !capacity) return;
    const auto c = GetScreenStats();
    ScreenMap m; const bool on = GetScreenMap(&m);
    const RECT v = on ? MapScreenRect(m, m.monitor_rect) : RECT{};
    std::snprintf(out, capacity,
        "virtual_screen on=%u scale=%.4fx%.4f monitor=%ldx%ld->%ldx%ld primary=%u rewrites{monitor=%llu display_modes=%llu metrics=%llu outputs=%llu output_modes=%llu window_moves=%llu clamped=%llu display_change=%llu resize_target=%llu}",
        on ? 1u : 0u, on ? m.sx : 1.0, on ? m.sy : 1.0,
        on ? m.monitor_rect.right - m.monitor_rect.left : 0L, on ? m.monitor_rect.bottom - m.monitor_rect.top : 0L,
        on ? v.right - v.left : 0L, on ? v.bottom - v.top : 0L, on && m.primary ? 1u : 0u,
        static_cast<unsigned long long>(c.monitor), static_cast<unsigned long long>(c.display_modes),
        static_cast<unsigned long long>(c.metrics), static_cast<unsigned long long>(c.outputs),
        static_cast<unsigned long long>(c.output_modes), static_cast<unsigned long long>(c.window_moves),
        static_cast<unsigned long long>(c.clamped), static_cast<unsigned long long>(c.display_change),
        static_cast<unsigned long long>(c.resize_target));
}
bool SetBootScreen(double scale) {
    g_boot_scale.store(scale > 0.0 && scale < 1.0 ? scale : 0.0);
    return scale > 0.0 && scale < 1.0;
}
double BootScreenScale() { return g_boot_scale.load(); }
bool InstallWindowCreationHook() {
    std::lock_guard<std::mutex> install(g_install_mutex);
    if (g_creation_installed) return true;
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (!u || !na::hooking::Initialize()) return false;
    if (!na::hooking::BeginInstallWait("native-present window creation")) return false;
    const auto w = reinterpret_cast<void*>(GetProcAddress(u, "CreateWindowExW"));
    const auto a = reinterpret_cast<void*>(GetProcAddress(u, "CreateWindowExA"));
    const bool ok = w && a && na::hooking::PrepareHook(w, reinterpret_cast<void*>(&create_w_detour), reinterpret_cast<void**>(&g_create_w)) &&
        na::hooking::PrepareHook(a, reinterpret_cast<void*>(&create_a_detour), reinterpret_cast<void**>(&g_create_a));
    if (!ok) { na::hooking::AbandonInstall(); return false; }
    if (!na::hooking::CommitInstall()) return false;
    g_creation_installed = true;
    return true;
}
WindowCreationStats GetWindowCreationStats() { return {g_win_seen.load(), g_win_mapped.load(), g_win_attached.load()}; }
bool SetAdvertisedForTest(Size render) {
    if (!valid(render)) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_state.enabled || !g_state.hwnd) return false;
    g_state.request = 0; g_state.requested = {}; g_state.request_delivered = false; g_state.request_window = false;
    g_state.render = render; g_state.generation = ++g_next;
    return true;
}
} // namespace na::native_present
