// Windows: the game window's mouse, keys and controller for the glass menu on Vulkan, and the
// input lock. The recipe is the DX overlay's (src/host_dx12/overlay/overlay.cpp, "A44 input
// lock"), without the parts that belong to render-small:
//  - the game window's procedure is replaced so that, while the menu is open, mouse and key
//    messages stop there;
//  - games also read input past their window (raw input, GetAsyncKeyState, GetKeyboardState,
//    cursor position and re-centring, DirectInput, XInput): those entry points are detoured once
//    and, while the menu is open, show the game a still pointer, no buttons, no keys and a
//    resting controller. Only the menu's own reads (t_own_read) see the real ones.
// Home and Escape are read by polling, not from messages: a game that takes raw input only gets
// no key messages at all. Every controller (Xbox, PlayStation, Nintendo, plain HID) is read by
// core/gamepad on its own thread; holding Select for two seconds opens and closes the menu like Home.
#include "vk_menu_input.hpp"

#include "core/gamepad/pad_reader.hpp"

#include <windows.h>
#include <unknwn.h>

#include <MinHook.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace na::vkmenu::input {
namespace {

enum PadBit : uint32_t { kPadUp = 1, kPadDown = 2, kPadLeft = 4, kPadRight = 8, kPadAccept = 16, kPadBack = 32, kPadPrevious = 64, kPadNext = 128 };
constexpr UINT kMsgCursor = WM_APP + 0x3A7; // "bring the pointer in line with the menu": handled on the window's thread

struct PadState { // XINPUT_STATE, declared here so no XInput header or import is needed
    DWORD packet;
    WORD buttons;
    BYTE left_trigger, right_trigger;
    SHORT lx, ly, rx, ry;
};
using PfnXInputGetState = DWORD(WINAPI*)(DWORD, PadState*);
using PfnGetRawInputData = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using PfnGetRawInputBuffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using PfnGetCursorPos = BOOL(WINAPI*)(LPPOINT);
using PfnSetCursorPos = BOOL(WINAPI*)(int, int);
using PfnSetCursor = HCURSOR(WINAPI*)(HCURSOR);
using PfnGetAsyncKeyState = SHORT(WINAPI*)(int);
using PfnGetKeyboardState = BOOL(WINAPI*)(PBYTE);
using PfnGetKeyState = SHORT(WINAPI*)(int);

void (*g_log)(const char*) = nullptr;
std::mutex g_mu; // window and hook set-up
HWND g_hwnd = nullptr;
WNDPROC g_game_proc = nullptr;
bool g_unicode = true;
std::atomic<bool> g_open{false};
std::atomic<uint32_t> g_guards{0};
bool g_hooks_tried = false;
thread_local bool t_own_read = false; // the menu itself is reading input

PfnGetRawInputData g_real_raw_data = nullptr;
PfnGetRawInputBuffer g_real_raw_buffer = nullptr;
PfnGetCursorPos g_real_get_cursor_pos = nullptr;
PfnSetCursorPos g_real_set_cursor_pos = nullptr;
PfnSetCursor g_real_set_cursor = nullptr;
PfnGetAsyncKeyState g_real_async = nullptr;
PfnGetKeyboardState g_real_keyboard = nullptr;
PfnGetKeyState g_real_key = nullptr;
constexpr int kPadLibraries = 3;
PfnXInputGetState g_real_pad[kPadLibraries] = {};
std::atomic<PfnXInputGetState> g_menu_pad{nullptr};

std::atomic<LONG> g_frozen_x{0}, g_frozen_y{0}; // what the game sees as the pointer while the menu is open
std::atomic<int> g_wheel_x120{0};               // wheel movement since the last Poll
std::atomic<bool> g_raw_wheel{false};           // the wheel arrives as raw input: do not count its message too

// The pointer (window thread only, except the flags).
HCURSOR g_menu_cursor = nullptr;
std::atomic<HCURSOR> g_game_cursor{nullptr};
std::atomic<DWORD> g_cursor_thread{0};
std::atomic<bool> g_cursor_owned{false}, g_cursor_message_pending{false};
int g_cursor_shows = 0;
RECT g_saved_clip{};
bool g_saved_clip_valid = false;

bool g_home_was_down = false, g_escape_was_down = false;
std::atomic<bool> g_select_held{false}; // Select was held two seconds (set on the controller thread)

void Say(const char* fmt, ...)
{
    if (!g_log) return;
    char line[300];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    g_log(line);
}

inline bool Locked() { return g_open.load(std::memory_order_acquire) && !t_own_read; }
inline BOOL RealGetCursorPos(LPPOINT p) { return g_real_get_cursor_pos ? g_real_get_cursor_pos(p) : GetCursorPos(p); }
inline SHORT RealAsync(int vk) { return g_real_async ? g_real_async(vk) : GetAsyncKeyState(vk); }
inline HCURSOR RealSetCursor(HCURSOR c) { return g_real_set_cursor ? g_real_set_cursor(c) : SetCursor(c); }

void NeutraliseRaw(RAWINPUT* ri)
{
    if (!ri) return;
    if (ri->header.dwType == RIM_TYPEMOUSE) {
        ri->data.mouse.lLastX = 0;
        ri->data.mouse.lLastY = 0;
        ri->data.mouse.usButtonFlags = 0;
        ri->data.mouse.usButtonData = 0;
        ri->data.mouse.ulRawButtons = 0;
    } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
        ri->data.keyboard.Flags |= RI_KEY_BREAK; // every key reads as released
    }
}
UINT WINAPI DetourGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT header)
{
    const UINT r = g_real_raw_data(h, cmd, data, size, header);
    if (r != static_cast<UINT>(-1) && data && cmd == RID_INPUT && r >= sizeof(RAWINPUTHEADER) && Locked()) NeutraliseRaw(static_cast<RAWINPUT*>(data));
    return r;
}
UINT WINAPI DetourGetRawInputBuffer(PRAWINPUT data, PUINT size, UINT header)
{
    const UINT r = g_real_raw_buffer(data, size, header);
    if (r != static_cast<UINT>(-1) && r != 0 && data && Locked()) {
        RAWINPUT* p = data;
        for (UINT i = 0; i < r; ++i) {
            NeutraliseRaw(p);
            // NEXTRAWINPUTBLOCK: 8-byte aligned on x64.
            const uintptr_t next = reinterpret_cast<uintptr_t>(reinterpret_cast<BYTE*>(p) + p->header.dwSize);
            p = reinterpret_cast<RAWINPUT*>((next + sizeof(uint64_t) - 1) & ~(sizeof(uint64_t) - 1));
        }
    }
    return r;
}
BOOL WINAPI DetourGetCursorPos(LPPOINT p)
{
    if (p && Locked()) {
        p->x = g_frozen_x.load(std::memory_order_relaxed);
        p->y = g_frozen_y.load(std::memory_order_relaxed);
        return TRUE;
    }
    return g_real_get_cursor_pos(p);
}
BOOL WINAPI DetourSetCursorPos(int x, int y)
{
    if (Locked()) return TRUE; // the game may not re-centre the menu's pointer
    return g_real_set_cursor_pos(x, y);
}
HCURSOR WINAPI DetourSetCursor(HCURSOR cursor)
{
    // Remember what the window's owner last wanted, including "none" (a pointer the game draws itself).
    if (g_cursor_owned.load(std::memory_order_acquire) && !t_own_read && GetCurrentThreadId() == g_cursor_thread.load()) g_game_cursor.store(cursor);
    return g_real_set_cursor(Locked() && g_menu_cursor ? g_menu_cursor : cursor);
}
SHORT WINAPI DetourGetAsyncKeyState(int vk) { return Locked() ? 0 : g_real_async(vk); }
SHORT WINAPI DetourGetKeyState(int vk) { return Locked() ? 0 : g_real_key(vk); }
BOOL WINAPI DetourGetKeyboardState(PBYTE state)
{
    const BOOL r = g_real_keyboard(state);
    if (r && state && Locked()) std::memset(state, 0, 256);
    return r;
}
template <int I> DWORD WINAPI DetourPad(DWORD index, PadState* state)
{
    const DWORD r = g_real_pad[I](index, state);
    if (r == ERROR_SUCCESS && state) {
        // Select held back; a quick press reaches the game on release. Asked on every read, also
        // while the menu is open (a resting controller), so the gate sees each press from its start.
        const bool resting = Locked();
        uint32_t packet = state->packet;
        const WORD shown = na::pad::ForGame(index, state->buttons, resting, &packet);
        if (resting) {
            state->left_trigger = state->right_trigger = 0;
            state->lx = state->ly = state->rx = state->ry = 0;
        }
        state->buttons = shown;
        state->packet = packet;
    }
    return r;
}

// DirectInput 8 keyboard and mouse (IDirectInputDevice8::GetDeviceState / GetDeviceData): shared
// by every device, found through a keyboard device of our own (A and W interfaces).
using PfnDI8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using PfnDIGetDeviceState = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPVOID);
using PfnDIGetDeviceData = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*, LPDWORD, DWORD);
constexpr int kDiSlots = 2; // [0] W, [1] A
PfnDIGetDeviceState g_real_di_state[kDiSlots] = {};
PfnDIGetDeviceData g_real_di_data[kDiSlots] = {};
void* g_di_targets[kDiSlots * 2] = {};
template <int I> HRESULT STDMETHODCALLTYPE DetourDIGetDeviceState(void* self, DWORD cb, LPVOID data)
{
    const HRESULT r = g_real_di_state[I](self, cb, data);
    if (SUCCEEDED(r) && data && cb && Locked()) std::memset(data, 0, cb);
    return r;
}
template <int I> HRESULT STDMETHODCALLTYPE DetourDIGetDeviceData(void* self, DWORD cb, void* events, LPDWORD inout, DWORD flags)
{
    const HRESULT r = g_real_di_data[I](self, cb, events, inout, flags);
    if (SUCCEEDED(r) && inout && Locked()) *inout = 0; // drained, not delivered
    return r;
}

bool Detour(void* target, void* detour, void** original)
{
    if (!target) return false;
    if (MH_CreateHook(target, detour, original) != MH_OK) return false;
    if (MH_EnableHook(target) != MH_OK) { MH_RemoveHook(target); *original = nullptr; return false; }
    return true;
}

uint32_t InstallDirectInput()
{
    // Only where the game already uses it: nothing is loaded into a game for the menu's sake.
    HMODULE m = GetModuleHandleW(L"dinput8.dll");
    if (!m) return 0;
    auto create = reinterpret_cast<PfnDI8Create>(reinterpret_cast<void*>(GetProcAddress(m, "DirectInput8Create")));
    if (!create) return 0;
    static const GUID kIID_DI8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID kIID_DI8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    using PfnCreateDevice = HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, void**, void*);
    const GUID* iids[kDiSlots] = {&kIID_DI8W, &kIID_DI8A};
    void* states[kDiSlots] = {reinterpret_cast<void*>(&DetourDIGetDeviceState<0>), reinterpret_cast<void*>(&DetourDIGetDeviceState<1>)};
    void* datas[kDiSlots] = {reinterpret_cast<void*>(&DetourDIGetDeviceData<0>), reinterpret_cast<void*>(&DetourDIGetDeviceData<1>)};
    uint32_t n = 0;
    for (int i = 0; i < kDiSlots; ++i) {
        void* di = nullptr;
        if (FAILED(create(GetModuleHandleW(nullptr), 0x0800, *iids[i], &di, nullptr)) || !di) continue;
        void** di_vt = *reinterpret_cast<void***>(di);
        void* dev = nullptr;
        if (SUCCEEDED(reinterpret_cast<PfnCreateDevice>(di_vt[3])(di, kSysKeyboard, &dev, nullptr)) && dev) {
            void** vt = *reinterpret_cast<void***>(dev);
            void* st = vt[9], *dt = vt[10]; // GetDeviceState, GetDeviceData
            bool st_done = false, dt_done = false; // the A and W interfaces may share one implementation
            for (void* t : g_di_targets) { st_done |= t == st; dt_done |= t == dt; }
            if (!st_done && Detour(st, states[i], reinterpret_cast<void**>(&g_real_di_state[i]))) { g_di_targets[i * 2] = st; ++n; }
            if (!dt_done && Detour(dt, datas[i], reinterpret_cast<void**>(&g_real_di_data[i]))) { g_di_targets[i * 2 + 1] = dt; ++n; }
            static_cast<IUnknown*>(dev)->Release();
        }
        static_cast<IUnknown*>(di)->Release();
    }
    return n;
}

// Once per process. The detours live in this DLL, so it must never be unloaded again (the Vulkan
// loader would unload a layer when the game destroys its instance): it is pinned first.
void InstallGuards()
{
    if (g_hooks_tried) return;
    g_hooks_tried = true;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&InstallGuards), &self)) {
        Say("menu: input: this DLL could not be pinned (error %lu); the game's input is guarded at its window only", GetLastError());
        return;
    }
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        Say("menu: input: the detour library did not start (%d); the game's input is guarded at its window only", static_cast<int>(init));
        return;
    }
    HMODULE u = GetModuleHandleW(L"user32.dll");
    const struct { const char* name; void* detour; void** original; } specs[] = {
        {"GetRawInputData", reinterpret_cast<void*>(&DetourGetRawInputData), reinterpret_cast<void**>(&g_real_raw_data)},
        {"GetRawInputBuffer", reinterpret_cast<void*>(&DetourGetRawInputBuffer), reinterpret_cast<void**>(&g_real_raw_buffer)},
        {"GetCursorPos", reinterpret_cast<void*>(&DetourGetCursorPos), reinterpret_cast<void**>(&g_real_get_cursor_pos)},
        {"SetCursorPos", reinterpret_cast<void*>(&DetourSetCursorPos), reinterpret_cast<void**>(&g_real_set_cursor_pos)},
        {"GetAsyncKeyState", reinterpret_cast<void*>(&DetourGetAsyncKeyState), reinterpret_cast<void**>(&g_real_async)},
        {"GetKeyboardState", reinterpret_cast<void*>(&DetourGetKeyboardState), reinterpret_cast<void**>(&g_real_keyboard)},
        {"GetKeyState", reinterpret_cast<void*>(&DetourGetKeyState), reinterpret_cast<void**>(&g_real_key)},
        {"SetCursor", reinterpret_cast<void*>(&DetourSetCursor), reinterpret_cast<void**>(&g_real_set_cursor)},
    };
    uint32_t n = 0;
    char missing[160] = {};
    for (const auto& s : specs) {
        void* target = u ? reinterpret_cast<void*>(GetProcAddress(u, s.name)) : nullptr;
        if (Detour(target, s.detour, s.original)) ++n;
        else std::snprintf(missing + std::strlen(missing), sizeof missing - std::strlen(missing), " %s", s.name);
    }
    const uint32_t di = InstallDirectInput();
    // The controller: every XInput library the game has loaded, and the usual one even if it has
    // not (yet), so a game that loads it later gets the guarded copy; the menu reads through the first.
    LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // kept for the game's life
    const wchar_t* pads[kPadLibraries] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    void* pad_detours[kPadLibraries] = {reinterpret_cast<void*>(&DetourPad<0>), reinterpret_cast<void*>(&DetourPad<1>), reinterpret_cast<void*>(&DetourPad<2>)};
    uint32_t pad = 0;
    for (int i = 0; i < kPadLibraries; ++i) {
        HMODULE m = GetModuleHandleW(pads[i]);
        void* target = m ? reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState")) : nullptr;
        if (target && Detour(target, pad_detours[i], reinterpret_cast<void**>(&g_real_pad[i]))) {
            ++pad;
            if (!g_menu_pad.load()) g_menu_pad.store(g_real_pad[i]);
        }
    }
    g_guards.store(n + di + pad, std::memory_order_release);
    Say("menu: input: %u of 8 keyboard and mouse paths guarded%s%s, DirectInput %u, controller libraries %u", n, missing[0] ? "; not guarded:" : "", missing, di, pad);
}

// Window thread only. Always brings the pointer in line with the menu's state now, so quick
// open/close cannot take it twice or give back a pointer after a reopen.
void SyncCursor()
{
    if (g_open.load(std::memory_order_acquire)) {
        if (!g_cursor_owned.load()) {
            g_cursor_thread.store(GetCurrentThreadId());
            g_game_cursor.store(GetCursor());
            g_saved_clip_valid = GetClipCursor(&g_saved_clip) != FALSE;
            while (g_cursor_shows < 64) { ++g_cursor_shows; if (ShowCursor(TRUE) >= 0) break; }
            g_cursor_owned.store(true, std::memory_order_release);
        }
        ClipCursor(nullptr);
        RealSetCursor(g_menu_cursor);
    } else if (g_cursor_owned.exchange(false, std::memory_order_acq_rel)) {
        while (g_cursor_shows > 0) { ShowCursor(FALSE); --g_cursor_shows; }
        RealSetCursor(g_game_cursor.load());
        if (g_saved_clip_valid) ClipCursor(&g_saved_clip);
        g_saved_clip_valid = false;
    }
}
void RequestCursorSync()
{
    HWND hwnd = g_hwnd;
    if (hwnd && !g_cursor_message_pending.exchange(true))
        if (!PostMessageW(hwnd, kMsgCursor, 0, 0)) g_cursor_message_pending.store(false);
}

LRESULT CallGame(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    WNDPROC next = g_game_proc;
    if (!next) return g_unicode ? DefWindowProcW(hwnd, msg, wp, lp) : DefWindowProcA(hwnd, msg, wp, lp);
    return g_unicode ? CallWindowProcW(next, hwnd, msg, wp, lp) : CallWindowProcA(next, hwnd, msg, wp, lp);
}

LRESULT CALLBACK MenuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == kMsgCursor) {
        g_cursor_message_pending.store(false);
        SyncCursor();
        return 0;
    }
    if (!g_open.load(std::memory_order_acquire)) return CallGame(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_INPUT: {
        // The wheel of a mouse the game reads raw; then the required clean-up, and the game is not called.
        RAWINPUT ri{};
        UINT size = sizeof(ri);
        t_own_read = true;
        const UINT got = g_real_raw_data ? g_real_raw_data(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER))
                                         : GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER));
        t_own_read = false;
        if (got != static_cast<UINT>(-1) && ri.header.dwType == RIM_TYPEMOUSE && (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL)) {
            g_raw_wheel.store(true);
            g_wheel_x120.fetch_add(static_cast<SHORT>(ri.data.mouse.usButtonData));
        }
        return g_unicode ? DefWindowProcW(hwnd, msg, wp, lp) : DefWindowProcA(hwnd, msg, wp, lp);
    }
    case WM_MOUSEWHEEL:
        if (!g_raw_wheel.load()) g_wheel_x120.fetch_add(GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_MOUSEHWHEEL:
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP:
    case WM_CHAR: case WM_SYSCHAR:
        return 0;
    case WM_SETCURSOR:
        SyncCursor();
        return TRUE;
    default:
        return CallGame(hwnd, msg, wp, lp);
    }
}

void LetGoOfWindow()
{
    if (!g_hwnd) return;
    if (IsWindow(g_hwnd) && g_game_proc) {
        // Only if nobody replaced it after us: otherwise their chain still runs through ours.
        const LONG_PTR now = g_unicode ? GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC) : GetWindowLongPtrA(g_hwnd, GWLP_WNDPROC);
        if (now == reinterpret_cast<LONG_PTR>(&MenuWndProc)) {
            if (g_unicode) SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_game_proc));
            else SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_game_proc));
        }
    }
    g_hwnd = nullptr;
    g_game_proc = nullptr;
}

} // namespace

void SetWindow(void* window, void (*log)(const char*))
{
    std::lock_guard<std::mutex> l(g_mu);
    if (log) g_log = log;
    HWND hwnd = static_cast<HWND>(window);
    if (hwnd == g_hwnd) return;
    if (g_open.load()) { // never leave a game without its pointer
        g_open.store(false);
        if (g_hwnd && IsWindow(g_hwnd)) SendMessageTimeoutW(g_hwnd, kMsgCursor, 0, 0, SMTO_ABORTIFHUNG, 200, nullptr);
    }
    LetGoOfWindow();
    if (!hwnd || !IsWindow(hwnd)) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) { Say("menu: input: the game's window belongs to another process; the menu has no mouse or keys"); return; }
    if (!g_menu_cursor) g_menu_cursor = LoadCursorW(nullptr, IDC_ARROW);
    InstallGuards();
    // Every controller, read on its own thread; through the guarded XInput's unhooked entry when there is one.
    na::pad::Config readers{};
    readers.xinput_get_state = reinterpret_cast<void*>(g_menu_pad.load());
    readers.on_open = [] { g_select_held.store(true, std::memory_order_release); };
    readers.log = [](const char* line) { Say("menu: %s", line); };
    na::pad::Start(readers);
    g_unicode = IsWindowUnicode(hwnd) != FALSE;
    g_hwnd = hwnd;
    const LONG_PTR previous = g_unicode ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MenuWndProc))
                                        : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MenuWndProc));
    g_game_proc = reinterpret_cast<WNDPROC>(previous);
    if (!previous) {
        Say("menu: input: the game window's procedure could not be replaced (error %lu); clicks may reach the game", GetLastError());
        g_hwnd = hwnd; // polling still works
    }
}

void Poll(bool menu_open, Frame& out)
{
    out = Frame{};
    HWND hwnd = g_hwnd;
    if (!hwnd || !IsWindow(hwnd)) return;
    out.have_window = true;
    t_own_read = true;
    // The picture's window may sit inside the game's top window: the one in front is its root.
    const bool focused = GetForegroundWindow() == GetAncestor(hwnd, GA_ROOT);
    // Home opens and closes; only while the game is the window in front.
    const bool home = focused && (RealAsync(VK_HOME) & 0x8000) != 0;
    // Ctrl+Delete held, Home pressed: the picture tools' buttons (as on DX); the menu stays as it is.
    const bool with_keys = home && (RealAsync(VK_CONTROL) & 0x8000) != 0 && (RealAsync(VK_DELETE) & 0x8000) != 0;
    out.reveal = home && !g_home_was_down && with_keys;
    out.toggle = home && !g_home_was_down && !with_keys;
    g_home_was_down = home;
    // Select held two seconds on any controller: the same as Home, while the game is in front.
    if (g_select_held.exchange(false, std::memory_order_acq_rel) && focused) out.toggle = !out.toggle;
    if (menu_open) {
        const bool escape = focused && (RealAsync(VK_ESCAPE) & 0x8000) != 0;
        out.escape = escape && !g_escape_was_down;
        g_escape_was_down = escape;
        RECT client{};
        POINT p{};
        if (GetClientRect(hwnd, &client) && RealGetCursorPos(&p) && ScreenToClient(hwnd, &p)) {
            out.client_w = static_cast<float>(client.right - client.left);
            out.client_h = static_cast<float>(client.bottom - client.top);
            out.have_mouse = true;
            out.mouse_x = static_cast<float>(p.x);
            out.mouse_y = static_cast<float>(p.y);
        }
        if (focused) {
            const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
            out.buttons[0] = (RealAsync(swapped ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
            out.buttons[1] = (RealAsync(swapped ? VK_LBUTTON : VK_RBUTTON) & 0x8000) != 0;
            out.buttons[2] = (RealAsync(VK_MBUTTON) & 0x8000) != 0;
        }
        out.wheel = static_cast<float>(g_wheel_x120.exchange(0)) / 120.0f;
        // The system pointer is the menu's pointer; if the game hid it again the menu draws its own,
        // and a pointer the game locked to one spot is freed so it can reach the menu.
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        out.draw_pointer = !(GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0);
        RECT clip{};
        if (GetClipCursor(&clip) && (clip.right - clip.left) < 8 && (clip.bottom - clip.top) < 8) ClipCursor(nullptr);
        {
            bool connected = false;
            const na::pad::State pads = na::pad::Read(&connected); // every controller at once
            if (connected) {
                const SHORT dead = 7849 * 2; // a clear push, not a resting stick (XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE * 2)
                if ((pads.buttons & na::pad::kUp) || pads.ly > dead) out.pad |= kPadUp;
                if ((pads.buttons & na::pad::kDown) || pads.ly < -dead) out.pad |= kPadDown;
                if ((pads.buttons & na::pad::kLeft) || pads.lx < -dead) out.pad |= kPadLeft;
                if ((pads.buttons & na::pad::kRight) || pads.lx > dead) out.pad |= kPadRight;
                if (pads.buttons & na::pad::kConfirm) out.pad |= kPadAccept;
                if (pads.buttons & na::pad::kCancel) out.pad |= kPadBack;
                if (pads.buttons & na::pad::kShoulderL) out.pad |= kPadPrevious;
                if (pads.buttons & na::pad::kShoulderR) out.pad |= kPadNext;
            }
        }
    } else {
        g_escape_was_down = false;
        g_wheel_x120.store(0);
    }
    t_own_read = false;
}

void SetOpen(bool open)
{
    if (open) {
        POINT frozen{};
        t_own_read = true;
        if (RealGetCursorPos(&frozen)) { g_frozen_x.store(frozen.x); g_frozen_y.store(frozen.y); }
        t_own_read = false;
    }
    g_open.store(open, std::memory_order_release);
    RequestCursorSync(); // the pointer belongs to the window's thread
}

uint32_t Guards() { return g_guards.load(std::memory_order_acquire); }

} // namespace na::vkmenu::input
