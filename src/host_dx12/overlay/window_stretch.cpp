#include "window_stretch.hpp"
#include "core/window_stretch.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/native_present/size_spoof.hpp"

#include <atomic>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <string>
#include <type_traits>

namespace na::overlay::stretch {
namespace {

constexpr wchar_t kLayers[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";
constexpr DWORD kMessageStarts = 3;        // the message on screen appears at a game's first three stretched starts
constexpr ULONGLONG kMessageAfterMs = 5000, kMessageMs = 9000;

std::atomic<HWND> g_window{nullptr};
std::atomic<uint64_t> g_picture{0}; // width << 32 | height

struct State {
    bool ready = false;     // measured twice with the same answer
    bool stretched = false;
    bool set_at_start = false; // Windows' setting was on when this game started
    bool on = false;        // our record: the player switched it on here
    bool changed = false;   // switched in this session: it counts from the next start
    uint32_t told_w = 0, told_h = 0, screen_w = 0, screen_h = 0;
};
std::mutex g_m;
State g_state;

// ---- Windows' functions, looked up: they are missing before Windows 10 1607, where nothing is said.
struct Api {
    using Context = DPI_AWARENESS_CONTEXT;
    Context (WINAPI* set_thread)(Context) = nullptr;
    Context (WINAPI* window_context)(HWND) = nullptr;
    DPI_AWARENESS (WINAPI* awareness)(Context) = nullptr;
    UINT (WINAPI* window_dpi)(HWND) = nullptr;
    HRESULT (WINAPI* monitor_dpi)(HMONITOR, int, UINT*, UINT*) = nullptr;
    bool Load()
    {
        const HMODULE user = GetModuleHandleW(L"user32.dll"), scaling = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto get = [](HMODULE m, const char* name, auto& fn) {
            fn = m ? reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
            return fn != nullptr;
        };
        return get(user, "SetThreadDpiAwarenessContext", set_thread) && get(user, "GetWindowDpiAwarenessContext", window_context) &&
               get(user, "GetAwarenessFromDpiAwarenessContext", awareness) && get(user, "GetDpiForWindow", window_dpi) &&
               get(scaling, "GetDpiForMonitor", monitor_dpi);
    }
};

// ---- The setting and our record of it, one key per program.
std::wstring game_exe()
{
    wchar_t path[1024] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, 1024);
    return n && n < 1024 ? std::wstring(path, n) : std::wstring();
}
std::wstring record_key(const std::wstring& exe)
{
    uint64_t h = 14695981039346656037ull; // FNV-1a: a path cannot be a key's name
    for (const wchar_t c : exe) h = (h ^ static_cast<uint64_t>(towlower(c))) * 1099511628211ull;
    wchar_t name[80];
    swprintf_s(name, L"Software\\NeuralAlias\\Scaling\\%016llx", static_cast<unsigned long long>(h));
    return name;
}
bool read_text(const wchar_t* key, const wchar_t* value, std::wstring& out)
{
    wchar_t text[1024] = {};
    DWORD bytes = sizeof text;
    out.clear();
    if (RegGetValueW(HKEY_CURRENT_USER, key, value, RRF_RT_REG_SZ, nullptr, text, &bytes) != ERROR_SUCCESS) return false;
    out = text;
    return true;
}
DWORD read_number(const wchar_t* key, const wchar_t* value)
{
    DWORD n = 0, bytes = sizeof n;
    return RegGetValueW(HKEY_CURRENT_USER, key, value, RRF_RT_REG_DWORD, nullptr, &n, &bytes) == ERROR_SUCCESS ? n : 0;
}
bool write_text(const wchar_t* key, const wchar_t* value, const std::wstring& text)
{
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, value, REG_SZ, text.c_str(), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
bool write_number(const wchar_t* key, const wchar_t* value, DWORD n)
{
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, value, REG_DWORD, &n, sizeof n) == ERROR_SUCCESS;
}

bool switch_on(const std::wstring& exe)
{
    const std::wstring key = record_key(exe);
    std::wstring before;
    read_text(kLayers, exe.c_str(), before);
    const std::wstring wrote = na::stretch::WithFullSize(before);
    // The record first: the uninstaller must be able to undo whatever follows.
    return write_text(key.c_str(), L"Exe", exe) && write_text(key.c_str(), L"Before", before) && write_text(key.c_str(), L"Wrote", wrote) &&
           write_number(key.c_str(), L"On", 1) && write_text(kLayers, exe.c_str(), wrote);
}
bool switch_off(const std::wstring& exe)
{
    const std::wstring key = record_key(exe);
    std::wstring now, wrote, before;
    read_text(kLayers, exe.c_str(), now);
    read_text(key.c_str(), L"Wrote", wrote);
    read_text(key.c_str(), L"Before", before);
    const std::wstring back = na::stretch::TakenBack(now, wrote, before);
    const LSTATUS result = back.empty() ? RegDeleteKeyValueW(HKEY_CURRENT_USER, kLayers, exe.c_str()) : ERROR_SUCCESS;
    const bool done = back.empty() ? result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND : write_text(kLayers, exe.c_str(), back);
    return done && write_number(key.c_str(), L"On", 0);
}

// ---- Measuring, on our own thread, which itself handles scaling and so sees real screen pixels.
struct Reading {
    na::stretch::Measured m;
    uint32_t client_h = 0, picture_h = 0;
};
bool operator==(const Reading& a, const Reading& b) { return a.m == b.m && a.client_h == b.client_h && a.picture_h == b.picture_h; }
bool measure(const Api& api, HWND window, Reading& out)
{
    const na::native_present::NativeScope native; // the real window, not the one a smaller-window game is told
    if (!window || !IsWindow(window) || !IsWindowVisible(window) || IsIconic(window)) return false;
    const auto context = api.window_context(window);
    if (!context) return false;
    RECT real{}, told{}, client{};
    if (!GetWindowRect(window, &real)) return false;
    UINT dpi_x = 96, dpi_y = 96;
    if (FAILED(api.monitor_dpi(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), 0 /* effective */, &dpi_x, &dpi_y))) return false;
    const auto ours = api.set_thread(context);
    const bool read = ours && GetWindowRect(window, &told) && GetClientRect(window, &client);
    if (ours) api.set_thread(ours);
    if (!read || client.right < 640 || client.bottom < 360) return false; // a launcher's or a helper's window
    const uint64_t picture = g_picture.load(std::memory_order_relaxed);
    out.m.handles_scaling = api.awareness(context) == DPI_AWARENESS_PER_MONITOR_AWARE;
    out.m.monitor_dpi = dpi_x;
    out.m.window_dpi = api.window_dpi(window);
    out.m.real_w = static_cast<uint32_t>(real.right - real.left);
    out.m.told_w = static_cast<uint32_t>(told.right - told.left);
    out.m.picture_w = static_cast<uint32_t>(picture >> 32);
    out.m.client_w = static_cast<uint32_t>(client.right);
    out.client_h = static_cast<uint32_t>(client.bottom);
    out.picture_h = static_cast<uint32_t>(picture);
    return true;
}

// ---- The message on screen: a small window of our own that takes no input and no focus. Only a window or a borderless
// picture can be stretched, so it is always visible where it is needed, whatever the game draws with.
constexpr wchar_t kMessage[] = L"Windows is stretching this game, so it looks softer than it should.\nPress Home for the fix.";
LRESULT CALLBACK message_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        const HDC dc = BeginPaint(w, &ps);
        RECT r{};
        GetClientRect(w, &r);
        const HBRUSH back = CreateSolidBrush(RGB(20, 28, 26));
        FillRect(dc, &r, back);
        DeleteObject(back);
        const HFONT font = CreateFontW(-r.bottom / 4, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        const HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(223, 245, 230));
        RECT text = r;
        DrawTextW(dc, kMessage, -1, &text, DT_CENTER | DT_CALCRECT | DT_NOPREFIX);
        const LONG top = (r.bottom - (text.bottom - text.top)) / 2;
        text = {0, top, r.right, r.bottom};
        DrawTextW(dc, kMessage, -1, &text, DT_CENTER | DT_NOPREFIX);
        SelectObject(dc, old);
        DeleteObject(font);
        EndPaint(w, &ps);
        return 0;
    }
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(w, msg, wp, lp);
}
bool in_front(HWND game)
{
    const HWND front = GetForegroundWindow();
    return front && front == GetAncestor(game, GA_ROOT);
}
bool show_message(HWND game, UINT dpi)
{
    const na::native_present::NativeScope native;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&message_proc), &self);
    WNDCLASSW wc{};
    wc.lpfnWndProc = &message_proc;
    wc.hInstance = self;
    wc.lpszClassName = L"NeuralAliasMessage";
    RegisterClassW(&wc); // a second time it exists already
    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    const int w = MulDiv(560, dpi, 96), h = MulDiv(76, dpi, 96);
    const HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP,
                                        (mi.rcMonitor.left + mi.rcMonitor.right - w) / 2, mi.rcMonitor.top + MulDiv(40, dpi, 96), w, h, nullptr, nullptr, self, nullptr);
    if (!window) return false;
    SetLayeredWindowAttributes(window, 0, 235, LWA_ALPHA);
    if (const HRGN round = CreateRoundRectRgn(0, 0, w + 1, h + 1, h / 3, h / 3); round && !SetWindowRgn(window, round, FALSE)) DeleteObject(round);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);
    for (const ULONGLONG until = GetTickCount64() + kMessageMs; GetTickCount64() < until && in_front(game);) {
        for (MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&msg);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 200, QS_ALLINPUT);
    }
    DestroyWindow(window);
    return true;
}

void judged(const Reading& r, const std::wstring& exe, const std::wstring& key)
{
    const bool stretched = na::stretch::Stretched(r.m);
    bool on = false, set = false;
    const auto real = [&](uint32_t told) { return r.m.told_w ? static_cast<uint32_t>((uint64_t(told) * r.m.real_w + r.m.told_w / 2) / r.m.told_w) : told; };
    {
        std::lock_guard<std::mutex> lock(g_m);
        g_state.ready = true;
        g_state.stretched = stretched;
        g_state.told_w = r.m.client_w;
        g_state.told_h = r.client_h;
        g_state.screen_w = real(r.m.client_w);
        g_state.screen_h = real(r.client_h);
        on = g_state.on;
        set = g_state.set_at_start;
    }
    const uint32_t percent = (r.m.monitor_dpi * 100 + 48) / 96;
    na::eventlog::Emit("window_stretch", "stretched=%d handles_scaling=%d screen_scaling=%u%% window_dpi=%u monitor_dpi=%u game_window=%ux%u on_screen=%ux%u picture=%ux%u "
                       "windows_setting_at_start=%d switched_on_here=%d", stretched ? 1 : 0, r.m.handles_scaling ? 1 : 0, percent, r.m.window_dpi, r.m.monitor_dpi,
                       r.m.client_w, r.client_h, real(r.m.client_w), real(r.client_h), r.m.picture_w, r.picture_h, set ? 1 : 0, on ? 1 : 0);
    // One line for Report a Bug (installer/engine/na-bug-report.ps1), which has no other way to know.
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t line[300];
    _snwprintf_s(line, _TRUNCATE, L"%04u-%02u-%02u %s: %s, game %ux%u, on screen %ux%u, display scaling %u%%", t.wYear, t.wMonth, t.wDay,
                 exe.substr(exe.find_last_of(L'\\') + 1).c_str(), stretched ? L"STRETCHED BY WINDOWS" : L"not stretched", r.m.client_w, r.client_h,
                 real(r.m.client_w), real(r.client_h), percent);
    write_text(key.c_str(), L"Measured", line);
}

DWORD WINAPI watch(void*)
{
    static Api api;
    if (!api.Load() || !api.set_thread(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        na::eventlog::Emit("window_stretch", "not measured: this Windows has no per-window display scaling");
        return 0;
    }
    const std::wstring exe = game_exe(), key = record_key(exe);
    if (exe.empty()) return 0;
    {
        std::wstring layers;
        read_text(kLayers, exe.c_str(), layers);
        std::lock_guard<std::mutex> lock(g_m);
        g_state.set_at_start = na::stretch::HasFullSize(layers);
        g_state.on = read_number(key.c_str(), L"On") != 0;
    }
    Reading last{}, said{};
    bool have_last = false, have_said = false, message_done = false;
    ULONGLONG stretched_since = 0;
    for (;; Sleep(1000)) {
        Reading now{};
        const HWND window = g_window.load(std::memory_order_relaxed);
        if (!measure(api, window, now)) { have_last = false; continue; }
        const bool settled = have_last && now == last;
        last = now;
        have_last = true;
        if (!settled) continue;
        if (!have_said || !(now == said)) { said = now; have_said = true; judged(now, exe, key); }
        if (!na::stretch::Stretched(now.m)) { stretched_since = 0; continue; }
        if (!stretched_since) stretched_since = GetTickCount64();
        if (message_done || GetTickCount64() - stretched_since < kMessageAfterMs || !in_front(window)) continue;
        bool wanted;
        {
            std::lock_guard<std::mutex> lock(g_m);
            wanted = !g_state.on && !g_state.set_at_start && !g_state.changed; // nothing to press Home for otherwise
        }
        message_done = true;
        const DWORD shown = read_number(key.c_str(), L"Messages");
        if (!wanted || shown >= kMessageStarts || !show_message(window, now.m.monitor_dpi)) continue;
        write_number(key.c_str(), L"Messages", shown + 1);
        na::eventlog::Emit("window_stretch", "message shown on screen (%lu of %lu)", shown + 1, kMessageStarts);
    }
}

} // namespace

void Note(IDXGISwapChain* chain, UINT flags)
{
    static std::atomic<uint32_t> count{0};
    if (!chain || (flags & DXGI_PRESENT_TEST) || count.fetch_add(1, std::memory_order_relaxed) % 32) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(chain->GetDesc(&desc)) || !desc.OutputWindow) return;
    g_picture.store(uint64_t(desc.BufferDesc.Width) << 32 | desc.BufferDesc.Height, std::memory_order_relaxed);
    g_window.store(desc.OutputWindow, std::memory_order_relaxed);
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    if (const HANDLE t = CreateThread(nullptr, 0, &watch, nullptr, 0, nullptr)) {
        SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(t);
    }
}

Notice Get()
{
    Notice n;
    std::lock_guard<std::mutex> lock(g_m);
    const State& s = g_state;
    n.on = s.on;
    n.offered = s.on || s.changed || (s.ready && s.stretched && !s.set_at_start);
    if (!s.ready) return n;
    const unsigned long long told = 1ull * s.told_w * s.told_h, screen = 1ull * s.screen_w * s.screen_h;
    if (s.changed && s.on && s.stretched)
        std::snprintf(n.text, sizeof n.text, "Done. Restart the game and it can use the whole %ux%u screen. That is %llu%% more pixels to draw, so it may run slower.",
                      s.screen_w, s.screen_h, told ? (screen * 100 + told / 2) / told - 100 : 0ull);
    else if (s.changed && !s.on)
        std::snprintf(n.text, sizeof n.text, "Taken back. It counts from the game's next start.");
    else if (s.stretched && (s.on || s.set_at_start))
        std::snprintf(n.text, sizeof n.text, "Windows still stretches this game from %ux%u to %ux%u, although its scaling setting is on.",
                      s.told_w, s.told_h, s.screen_w, s.screen_h);
    else if (s.stretched)
        std::snprintf(n.text, sizeof n.text, "Windows is stretching this game from %ux%u to %ux%u, so it looks softer. This does not come from NeuralAlias.",
                      s.told_w, s.told_h, s.screen_w, s.screen_h);
    return n;
}

void Toggle()
{
    const std::wstring exe = game_exe();
    if (exe.empty()) return;
    bool on;
    {
        std::lock_guard<std::mutex> lock(g_m);
        on = !g_state.on;
    }
    const bool done = on ? switch_on(exe) : switch_off(exe);
    if (done) {
        std::lock_guard<std::mutex> lock(g_m);
        g_state.on = on;
        g_state.changed = true;
    }
    na::eventlog::Emit("window_stretch", "action=%s result=%s", on ? "full_size_on" : "full_size_off", done ? "from the next start" : "Windows refused the change");
}

} // namespace na::overlay::stretch
