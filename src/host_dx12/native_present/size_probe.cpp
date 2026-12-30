#include "host_dx12/native_present/size_probe.hpp"
#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace na::native_present {
namespace {
constexpr uint32_t kApis = static_cast<uint32_t>(SizeApi::Count);
constexpr uint32_t kSites = 8;
constexpr uint64_t kAfterRequestMs = 3000;
const char* const kNames[kApis] = {"client", "window", "monitor_from_window", "monitor_info", "enum_display_settings",
                                   "system_metrics", "output_desc", "output_desc1", "mode_list", "mode_list1", "swap_chain_desc", "swap_chain_desc1", "fullscreen_state", "device_caps", "closest_mode"};
struct Site { uintptr_t module = 0, rva = 0; uint64_t calls = 0; };
struct Entry {
    uint64_t calls = 0, after_request = 0, other_sites = 0;
    uint32_t w = 0, h = 0;
    Site sites[kSites];
};
std::mutex g_m;
Entry g_e[kApis];
struct Answer { uint32_t w = 0, h = 0; uint64_t calls = 0; };
constexpr uint32_t kAnswers = 4;
struct Pick { Answer answers[kAnswers]; uint64_t others = 0; };
Pick g_pick[kApis];
struct Recent { uint8_t api = 0; uint32_t w = 0, h = 0; };
constexpr uint32_t kRecent = 8;
thread_local Recent t_recent[kRecent];
thread_local uint32_t t_recent_n = 0;
int g_fs_last = -1;                       // -1: never asked
uint64_t g_fs_changes[2] = {}, g_fs_at[2] = {}; // [0] to windowed, [1] to fullscreen; GetTickCount64
std::atomic<bool> g_installed{false};
thread_local unsigned t_inside = 0; // our own calls inside a detour are not counted twice

struct Inside { Inside() { ++t_inside; } ~Inside() { --t_inside; } };

using MonitorFromWindowFn = HMONITOR(WINAPI*)(HWND, DWORD);
using GetMonitorInfoWFn = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
using GetMonitorInfoAFn = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
using EnumDisplaySettingsWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*);
using EnumDisplaySettingsAFn = BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*);
using EnumDisplaySettingsExWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
using GetSystemMetricsFn = int(WINAPI*)(int);
using OutputGetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput*, DXGI_OUTPUT_DESC*);
using OutputGetDesc1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput6*, DXGI_OUTPUT_DESC1*);
using OutputModeListFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput*, DXGI_FORMAT, UINT, UINT*, DXGI_MODE_DESC*);
using OutputModeList1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput1*, DXGI_FORMAT, UINT, UINT*, DXGI_MODE_DESC1*);
MonitorFromWindowFn o_mfw = nullptr;
GetMonitorInfoWFn o_gmiw = nullptr;
GetMonitorInfoAFn o_gmia = nullptr;
EnumDisplaySettingsWFn o_edsw = nullptr;
EnumDisplaySettingsAFn o_edsa = nullptr;
EnumDisplaySettingsExWFn o_edsexw = nullptr;
GetSystemMetricsFn o_gsm = nullptr;
using EnumDisplaySettingsExAFn = BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*, DWORD);
using GetWindowInfoFn = BOOL(WINAPI*)(HWND, PWINDOWINFO);
using ClosestModeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput*, const DXGI_MODE_DESC*, DXGI_MODE_DESC*, IUnknown*);
using ClosestMode1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGIOutput1*, const DXGI_MODE_DESC1*, DXGI_MODE_DESC1*, IUnknown*);
EnumDisplaySettingsExAFn o_edsexa = nullptr;
GetWindowInfoFn o_wininfo = nullptr;
ClosestModeFn o_closest = nullptr;
ClosestMode1Fn o_closest1 = nullptr;
OutputGetDescFn o_desc = nullptr;
OutputGetDesc1Fn o_desc1 = nullptr;
OutputModeListFn o_modes = nullptr;
OutputModeList1Fn o_modes1 = nullptr;

bool counted(const void* caller) { return !t_inside && GameCaller(caller); }
uint32_t rect_w(const RECT& r) { return r.right > r.left ? static_cast<uint32_t>(r.right - r.left) : 0; }
uint32_t rect_h(const RECT& r) { return r.bottom > r.top ? static_cast<uint32_t>(r.bottom - r.top) : 0; }

// The monitor an output belongs to, read with the original GetDesc (no rewrite, not counted).
HMONITOR output_monitor(IDXGIOutput* o) {
    DXGI_OUTPUT_DESC d{};
    Inside in; NativeScope native;
    const HRESULT hr = o_desc ? o_desc(o, &d) : o->GetDesc(&d);
    return SUCCEEDED(hr) ? d.Monitor : nullptr;
}
HMONITOR WINAPI mfw_detour(HWND w, DWORD f) {
    const void* c = _ReturnAddress();
    HMONITOR m; { Inside in; m = o_mfw(w, f); }
    if (counted(c)) NoteSizeQuery(SizeApi::MonitorFromWindowCall, c, 0, 0);
    return m;
}
BOOL WINAPI gmiw_detour(HMONITOR m, LPMONITORINFO i) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_gmiw(m, i); }
    if (ok && i && counted(c)) { RewriteMonitorInfo(m, i); NoteSizeQuery(SizeApi::MonitorInfo, c, rect_w(i->rcMonitor), rect_h(i->rcMonitor)); }
    return ok;
}
BOOL WINAPI gmia_detour(HMONITOR m, LPMONITORINFO i) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_gmia(m, i); }
    if (ok && i && counted(c)) { RewriteMonitorInfo(m, i); NoteSizeQuery(SizeApi::MonitorInfo, c, rect_w(i->rcMonitor), rect_h(i->rcMonitor)); }
    return ok;
}
BOOL WINAPI edsw_detour(LPCWSTR d, DWORD n, DEVMODEW* dm) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_edsw(d, n, dm); }
    if (ok && dm && counted(c)) RewriteDisplayModeW(d, n, &dm->dmPelsWidth, &dm->dmPelsHeight);
    if (ok && dm && counted(c)) NoteSizeQuery(SizeApi::DisplaySettings, c, dm->dmPelsWidth, dm->dmPelsHeight);
    return ok;
}
BOOL WINAPI edsa_detour(LPCSTR d, DWORD n, DEVMODEA* dm) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_edsa(d, n, dm); }
    if (ok && dm && counted(c)) RewriteDisplayModeA(d, n, &dm->dmPelsWidth, &dm->dmPelsHeight);
    if (ok && dm && counted(c)) NoteSizeQuery(SizeApi::DisplaySettings, c, dm->dmPelsWidth, dm->dmPelsHeight);
    return ok;
}
BOOL WINAPI edsexw_detour(LPCWSTR d, DWORD n, DEVMODEW* dm, DWORD f) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_edsexw(d, n, dm, f); }
    if (ok && dm && counted(c)) RewriteDisplayModeW(d, n, &dm->dmPelsWidth, &dm->dmPelsHeight);
    if (ok && dm && counted(c)) NoteSizeQuery(SizeApi::DisplaySettings, c, dm->dmPelsWidth, dm->dmPelsHeight);
    return ok;
}
BOOL WINAPI edsexa_detour(LPCSTR d, DWORD n, DEVMODEA* dm, DWORD f) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_edsexa(d, n, dm, f); }
    if (ok && dm && counted(c)) RewriteDisplayModeA(d, n, &dm->dmPelsWidth, &dm->dmPelsHeight);
    if (ok && dm && counted(c)) NoteSizeQuery(SizeApi::DisplaySettings, c, dm->dmPelsWidth, dm->dmPelsHeight);
    return ok;
}
// Both rectangles in one call: the same answers GetWindowRect and GetClientRect give.
BOOL WINAPI wininfo_detour(HWND w, PWINDOWINFO i) {
    const void* c = _ReturnAddress();
    BOOL ok; { Inside in; ok = o_wininfo(w, i); }
    if (ok && i && counted(c)) {
        RewriteWindowRect(w, &i->rcWindow);
        RECT client{};
        if (RewriteClientRect(w, &client)) { i->rcClient.right = i->rcClient.left + client.right; i->rcClient.bottom = i->rcClient.top + client.bottom; }
        NoteSizeQuery(SizeApi::WindowRect, c, rect_w(i->rcWindow), rect_h(i->rcWindow));
    }
    return ok;
}
int WINAPI gsm_detour(int index) {
    const void* c = _ReturnAddress();
    int v = o_gsm(index);
    // Only the screen-size metrics; every other index passes straight through.
    if (index == SM_CXSCREEN || index == SM_CYSCREEN || index == SM_CXFULLSCREEN || index == SM_CYFULLSCREEN ||
        index == SM_CXVIRTUALSCREEN || index == SM_CYVIRTUALSCREEN) {
        if (counted(c)) {
            RewriteScreenMetric(index, &v);
            const bool x = index == SM_CXSCREEN || index == SM_CXFULLSCREEN || index == SM_CXVIRTUALSCREEN;
            NoteSizeQuery(SizeApi::SystemMetrics, c, x ? static_cast<uint32_t>(v) : 0, x ? 0 : static_cast<uint32_t>(v));
        }
    }
    return v;
}
HRESULT STDMETHODCALLTYPE desc_detour(IDXGIOutput* o, DXGI_OUTPUT_DESC* d) {
    const void* c = _ReturnAddress();
    HRESULT hr; { Inside in; hr = o_desc(o, d); }
    if (SUCCEEDED(hr) && d && counted(c)) RewriteOutputRect(d->Monitor, &d->DesktopCoordinates);
    if (SUCCEEDED(hr) && d && counted(c)) NoteSizeQuery(SizeApi::OutputGetDesc, c, rect_w(d->DesktopCoordinates), rect_h(d->DesktopCoordinates));
    return hr;
}
HRESULT STDMETHODCALLTYPE desc1_detour(IDXGIOutput6* o, DXGI_OUTPUT_DESC1* d) {
    const void* c = _ReturnAddress();
    HRESULT hr; { Inside in; hr = o_desc1(o, d); }
    if (SUCCEEDED(hr) && d && counted(c)) RewriteOutputRect(d->Monitor, &d->DesktopCoordinates);
    if (SUCCEEDED(hr) && d && counted(c)) NoteSizeQuery(SizeApi::OutputGetDesc1, c, rect_w(d->DesktopCoordinates), rect_h(d->DesktopCoordinates));
    return hr;
}
// Mode lists: the largest mode returned (the native candidate a game would pick).
HRESULT STDMETHODCALLTYPE modes_detour(IDXGIOutput* o, DXGI_FORMAT f, UINT fl, UINT* n, DXGI_MODE_DESC* m) {
    const void* c = _ReturnAddress();
    HRESULT hr; { Inside in; hr = o_modes(o, f, fl, n, m); }
    if (SUCCEEDED(hr) && n && counted(c)) {
        if (m && *n) { const HMONITOR mon = output_monitor(o); for (UINT i = 0; i < *n; ++i) RewriteOutputMode(mon, &m[i].Width, &m[i].Height); }
        uint32_t w = 0, h = 0;
        if (m) for (UINT i = 0; i < *n; ++i) if (m[i].Width * m[i].Height > w * h) { w = m[i].Width; h = m[i].Height; }
        NoteSizeQuery(SizeApi::OutputModeList, c, w, h);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE modes1_detour(IDXGIOutput1* o, DXGI_FORMAT f, UINT fl, UINT* n, DXGI_MODE_DESC1* m) {
    const void* c = _ReturnAddress();
    HRESULT hr; { Inside in; hr = o_modes1(o, f, fl, n, m); }
    if (SUCCEEDED(hr) && n && counted(c)) {
        if (m && *n) { const HMONITOR mon = output_monitor(o); for (UINT i = 0; i < *n; ++i) RewriteOutputMode(mon, &m[i].Width, &m[i].Height); }
        uint32_t w = 0, h = 0;
        if (m) for (UINT i = 0; i < *n; ++i) if (m[i].Width * m[i].Height > w * h) { w = m[i].Width; h = m[i].Height; }
        NoteSizeQuery(SizeApi::OutputModeList1, c, w, h);
    }
    return hr;
}
// The one mode of the list nearest to a size. The game picks from the list it is told, so its size is looked up as the real
// mode it stands for, and the mode found is told as the list tells it.
template <class Mode, class Call> HRESULT closest(IDXGIOutput* o, const void* c, const Mode* want, Mode* found, Call call) {
    const bool game = counted(c);
    Mode real{};
    const Mode* ask = want;
    HMONITOR mon = nullptr;
    if (game && want && found) {
        mon = output_monitor(o);
        UINT w = want->Width, h = want->Height;
        if (w && h && RewriteOutputMode(mon, &w, &h)) {
            const Size meant = MeantMode({want->Width, want->Height});
            real = *want; real.Width = meant.w; real.Height = meant.h;
            ask = &real;
        }
    }
    HRESULT hr; { Inside in; hr = call(ask); }
    if (SUCCEEDED(hr) && game && found) {
        RewriteOutputMode(mon, &found->Width, &found->Height);
        NoteSizeQuery(SizeApi::ClosestMode, c, found->Width, found->Height);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE closest_detour(IDXGIOutput* o, const DXGI_MODE_DESC* want, DXGI_MODE_DESC* found, IUnknown* device) {
    return closest(o, _ReturnAddress(), want, found, [&](const DXGI_MODE_DESC* ask) { return o_closest(o, ask, found, device); });
}
HRESULT STDMETHODCALLTYPE closest1_detour(IDXGIOutput1* o, const DXGI_MODE_DESC1* want, DXGI_MODE_DESC1* found, IUnknown* device) {
    return closest(o, _ReturnAddress(), want, found, [&](const DXGI_MODE_DESC1* ask) { return o_closest1(o, ask, found, device); });
}
// SDL2 (2.26.5) takes a display mode's size from GetDeviceCaps on the display's own context, over what EnumDisplaySettings
// said. Only contexts the game made with CreateDC for a display by name are known here, only HORZRES and VERTRES change.
using CreateDCWFn = HDC(WINAPI*)(LPCWSTR, LPCWSTR, LPCWSTR, const DEVMODEW*);
using GetDeviceCapsFn = int(WINAPI*)(HDC, int);
using DeleteDCFn = BOOL(WINAPI*)(HDC);
using CreateDCAFn = HDC(WINAPI*)(LPCSTR, LPCSTR, LPCSTR, const DEVMODEA*);
CreateDCWFn o_createdc = nullptr;
CreateDCAFn o_createdca = nullptr;
GetDeviceCapsFn o_caps = nullptr;
DeleteDCFn o_deletedc = nullptr;
struct DisplayDc { HDC dc = nullptr; wchar_t device[32] = {}; };
constexpr size_t kDcs = 32;
std::mutex g_dc_m;
DisplayDc g_dcs[kDcs];
std::atomic<uint32_t> g_dc_count{0};
std::atomic<uint64_t> g_caps_told{0};
void note_display_dc(HDC dc, LPCWSTR driver, LPCWSTR device, const void* c) {
    const wchar_t* name = device && !wcsncmp(device, L"\\\\.\\DISPLAY", 11) ? device : driver && !wcsncmp(driver, L"\\\\.\\DISPLAY", 11) ? driver : nullptr;
    if (dc && name && counted(c)) {
        std::lock_guard<std::mutex> lock(g_dc_m);
        for (DisplayDc& d : g_dcs) if (!d.dc || d.dc == dc) {
            if (!d.dc) g_dc_count.fetch_add(1);
            d.dc = dc; wcsncpy_s(d.device, name, _TRUNCATE); break;
        }
    }
}
HDC WINAPI createdc_detour(LPCWSTR driver, LPCWSTR device, LPCWSTR port, const DEVMODEW* mode) {
    const void* c = _ReturnAddress();
    HDC dc; { Inside in; dc = o_createdc(driver, device, port, mode); }
    note_display_dc(dc, driver, device, c);
    return dc;
}
HDC WINAPI createdca_detour(LPCSTR driver, LPCSTR device, LPCSTR port, const DEVMODEA* mode) {
    const void* c = _ReturnAddress();
    HDC dc; { Inside in; dc = o_createdca(driver, device, port, mode); }
    wchar_t names[2][64] = {};
    if (driver) MultiByteToWideChar(CP_ACP, 0, driver, -1, names[0], 63);
    if (device) MultiByteToWideChar(CP_ACP, 0, device, -1, names[1], 63);
    note_display_dc(dc, driver ? names[0] : nullptr, device ? names[1] : nullptr, c);
    return dc;
}
BOOL WINAPI deletedc_detour(HDC dc) {
    if (dc && g_dc_count.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(g_dc_m);
        for (DisplayDc& d : g_dcs) if (d.dc == dc) { d = {}; g_dc_count.fetch_sub(1); break; }
    }
    return o_deletedc(dc);
}
int WINAPI caps_detour(HDC dc, int index) {
    const void* c = _ReturnAddress();
    const int v = o_caps(dc, index);
    if ((index != HORZRES && index != VERTRES) || !counted(c)) return v;
    wchar_t device[32] = {};
    {
        std::lock_guard<std::mutex> lock(g_dc_m);
        for (const DisplayDc& d : g_dcs) if (d.dc == dc) { wcscpy_s(device, d.device); break; }
    }
    // Every other context of the screen (GetDC, a window's) has the primary display's size, as GetSystemMetrics does.
    if (!device[0] && (GetObjectType(dc) != OBJ_DC || o_caps(dc, TECHNOLOGY) != DT_RASDISPLAY)) return v;
    DWORD w = static_cast<DWORD>(o_caps(dc, HORZRES)), h = static_cast<DWORD>(o_caps(dc, VERTRES));
    const bool told = RewriteDisplayModeW(device[0] ? device : nullptr, ENUM_CURRENT_SETTINGS, &w, &h);
    NoteSizeQuery(SizeApi::DeviceCaps, c, w, h);
    if (!told) return v;
    g_caps_told.fetch_add(1, std::memory_order_relaxed);
    return static_cast<int>(index == HORZRES ? w : h);
}
const char* module_name(uintptr_t base, char* out, size_t n) {
    char path[MAX_PATH] = {};
    if (!base || !GetModuleFileNameA(reinterpret_cast<HMODULE>(base), path, MAX_PATH)) { std::snprintf(out, n, "?"); return out; }
    const char* s = std::strrchr(path, '\\');
    std::snprintf(out, n, "%s", s ? s + 1 : path);
    return out;
}
// IDXGIOutput vtable slots (IUnknown 3 + IDXGIObject 4): GetDesc 7, GetDisplayModeList 8;
// FindClosestMatchingMode 9; IDXGIOutput1::GetDisplayModeList1 19, FindClosestMatchingMode1 20; IDXGIOutput6::GetDesc1 27.
constexpr uint32_t kDescSlot = 7, kModesSlot = 8, kClosestSlot = 9, kModes1Slot = 19, kClosest1Slot = 20, kDesc1Slot = 27;
} // namespace

void NoteFullscreenAnswer(const void* caller, bool fullscreen)
{
    NoteSizeQuery(SizeApi::FullscreenState, caller, 0, 0);
    std::lock_guard<std::mutex> lock(g_m);
    if (g_fs_last != -1 && (g_fs_last == 1) != fullscreen) { ++g_fs_changes[fullscreen ? 1 : 0]; g_fs_at[fullscreen ? 1 : 0] = GetTickCount64(); }
    g_fs_last = fullscreen ? 1 : 0;
}
void NoteSizeQuery(SizeApi api, const void* caller, uint32_t w, uint32_t h)
{
    const uint32_t a = static_cast<uint32_t>(api);
    if (a >= kApis) return;
    uintptr_t base = GameModuleBase(caller); // registered game modules: no loader lock per call
    if (!base) {
        HMODULE m = nullptr;
        if (caller && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                         static_cast<LPCWSTR>(caller), &m)) base = reinterpret_cast<uintptr_t>(m);
    }
    const uintptr_t rva = reinterpret_cast<uintptr_t>(caller) - base;
    if (w || h) {
        Recent& newest = t_recent[t_recent_n % kRecent];
        if (newest.api != a || newest.w != w || newest.h != h) t_recent[++t_recent_n % kRecent] = {static_cast<uint8_t>(a), w, h};
    }
    const uint64_t req = LastRequestTick();
    const bool after = req && GetTickCount64() - req <= kAfterRequestMs;
    std::lock_guard<std::mutex> lock(g_m);
    Entry& e = g_e[a];
    ++e.calls;
    if (after) ++e.after_request;
    if (w) e.w = w;
    if (h) e.h = h;
    if (w || h || api == SizeApi::FullscreenState) {
        Pick& pick = g_pick[a];
        bool kept = false;
        for (Answer& x : pick.answers) if (!x.calls || (x.w == w && x.h == h)) { x.w = w; x.h = h; ++x.calls; kept = true; break; }
        if (!kept) ++pick.others;
    }
    for (Site& s : e.sites) {
        if (s.calls && s.module == base && s.rva == rva) { ++s.calls; return; }
        if (!s.calls) { s.module = base; s.rva = rva; s.calls = 1; return; }
    }
    ++e.other_sites;
}

bool InstallSizeProbe()
{
    if (g_installed.load()) return true;
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (!u || !na::hooking::Initialize()) return false;
    RegisterGameModule(GetModuleHandleW(nullptr)); // the game's EXE (also done by InstallSizeHooks)
    // A DXGI output only to read its vtable (shared by the game's outputs of this class).
    Microsoft::WRL::ComPtr<IDXGIFactory1> f;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
    Microsoft::WRL::ComPtr<IDXGIOutput> out;
    Microsoft::WRL::ComPtr<IDXGIOutput1> out1;
    Microsoft::WRL::ComPtr<IDXGIOutput6> out6;
    {
        NativeScope native;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumAdapters1(0, &ad)) && SUCCEEDED(ad->EnumOutputs(0, &out))) {
            out.As(&out1);
            out.As(&out6);
        }
    }
    if (!na::hooking::BeginInstallWait("native-present size probe")) return false;
    auto user = [&](const char* name, void* detour, void** orig) {
        void* t = reinterpret_cast<void*>(GetProcAddress(u, name));
        return t && na::hooking::PrepareHook(t, detour, orig);
    };
    bool ok = user("MonitorFromWindow", reinterpret_cast<void*>(&mfw_detour), reinterpret_cast<void**>(&o_mfw)) &&
              user("GetMonitorInfoW", reinterpret_cast<void*>(&gmiw_detour), reinterpret_cast<void**>(&o_gmiw)) &&
              user("GetMonitorInfoA", reinterpret_cast<void*>(&gmia_detour), reinterpret_cast<void**>(&o_gmia)) &&
              user("EnumDisplaySettingsW", reinterpret_cast<void*>(&edsw_detour), reinterpret_cast<void**>(&o_edsw)) &&
              user("EnumDisplaySettingsA", reinterpret_cast<void*>(&edsa_detour), reinterpret_cast<void**>(&o_edsa)) &&
              user("EnumDisplaySettingsExW", reinterpret_cast<void*>(&edsexw_detour), reinterpret_cast<void**>(&o_edsexw)) &&
              user("EnumDisplaySettingsExA", reinterpret_cast<void*>(&edsexa_detour), reinterpret_cast<void**>(&o_edsexa)) &&
              user("GetWindowInfo", reinterpret_cast<void*>(&wininfo_detour), reinterpret_cast<void**>(&o_wininfo)) &&
              user("GetSystemMetrics", reinterpret_cast<void*>(&gsm_detour), reinterpret_cast<void**>(&o_gsm));
    // DXGI is optional: the user32 probes stay useful without it.
    if (ok && out) {
        if (!na::hooking::PrepareVTableSlot(out.Get(), kDescSlot, reinterpret_cast<void*>(&desc_detour), reinterpret_cast<void**>(&o_desc)) ||
            !na::hooking::PrepareVTableSlot(out.Get(), kModesSlot, reinterpret_cast<void*>(&modes_detour), reinterpret_cast<void**>(&o_modes)) ||
            !na::hooking::PrepareVTableSlot(out.Get(), kClosestSlot, reinterpret_cast<void*>(&closest_detour), reinterpret_cast<void**>(&o_closest)))
            ok = false;
        if (ok && out1 && (!na::hooking::PrepareVTableSlot(out1.Get(), kModes1Slot, reinterpret_cast<void*>(&modes1_detour), reinterpret_cast<void**>(&o_modes1)) ||
                           !na::hooking::PrepareVTableSlot(out1.Get(), kClosest1Slot, reinterpret_cast<void*>(&closest1_detour), reinterpret_cast<void**>(&o_closest1))))
            ok = false;
        if (ok && out6 && !na::hooking::PrepareVTableSlot(out6.Get(), kDesc1Slot, reinterpret_cast<void*>(&desc1_detour), reinterpret_cast<void**>(&o_desc1)))
            ok = false;
    }
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    auto gdi_hook = [&](const char* name, void* detour, void** orig) {
        void* t = gdi ? reinterpret_cast<void*>(GetProcAddress(gdi, name)) : nullptr;
        return t && na::hooking::PrepareHook(t, detour, orig);
    };
    if (ok && gdi) ok = gdi_hook("CreateDCW", reinterpret_cast<void*>(&createdc_detour), reinterpret_cast<void**>(&o_createdc)) &&
                        gdi_hook("CreateDCA", reinterpret_cast<void*>(&createdca_detour), reinterpret_cast<void**>(&o_createdca)) &&
                        gdi_hook("DeleteDC", reinterpret_cast<void*>(&deletedc_detour), reinterpret_cast<void**>(&o_deletedc)) &&
                        gdi_hook("GetDeviceCaps", reinterpret_cast<void*>(&caps_detour), reinterpret_cast<void**>(&o_caps));
    if (!ok) { na::hooking::AbandonInstall(); return false; }
    if (!na::hooking::CommitInstall()) return false;
    g_installed.store(true);
    return true;
}
bool SizeProbeInstalled() { return g_installed.load(); }

void FormatSizeProbe(char* out, uint32_t capacity)
{
    if (!out || !capacity) return;
    out[0] = 0;
    if (!g_installed.load()) return;
    std::lock_guard<std::mutex> lock(g_m);
    size_t n = static_cast<size_t>(std::snprintf(out, capacity, "size_probe"));
    for (uint32_t a = 0; a < kApis && n < capacity; ++a) {
        const Entry& e = g_e[a];
        if (!e.calls) continue;
        int k = std::snprintf(out + n, capacity - n, " %s{n=%llu after_req=%llu last=%ux%u", kNames[a], static_cast<unsigned long long>(e.calls),
                              static_cast<unsigned long long>(e.after_request), e.w, e.h);
        if (k < 0) return;
        n += static_cast<size_t>(k);
        if (a == static_cast<uint32_t>(SizeApi::FullscreenState) && n < capacity) {
            k = std::snprintf(out + n, capacity - n, " answer=%s to_windowed=%llu@%llu to_fullscreen=%llu@%llu", g_fs_last == 1 ? "TRUE" : "FALSE",
                              static_cast<unsigned long long>(g_fs_changes[0]), static_cast<unsigned long long>(g_fs_at[0]),
                              static_cast<unsigned long long>(g_fs_changes[1]), static_cast<unsigned long long>(g_fs_at[1]));
            if (k < 0) return;
            n += static_cast<size_t>(k);
        }
        for (const Site& s : e.sites) {
            if (!s.calls || n >= capacity) continue;
            char mod[64];
            k = std::snprintf(out + n, capacity - n, " %s+0x%llx:%llu", module_name(s.module, mod, sizeof mod), static_cast<unsigned long long>(s.rva),
                              static_cast<unsigned long long>(s.calls));
            if (k < 0) return;
            n += static_cast<size_t>(k);
        }
        if (n < capacity) {
            k = std::snprintf(out + n, capacity - n, e.other_sites ? " other=%llu}" : "}", static_cast<unsigned long long>(e.other_sites));
            if (k < 0) return;
            n += static_cast<size_t>(k);
        }
    }
}
void MarkSizePick()
{
    std::lock_guard<std::mutex> lock(g_m);
    for (Pick& p : g_pick) p = Pick{};
}
void FormatSizePick(char* out, uint32_t capacity)
{
    if (!out || !capacity) return;
    out[0] = 0;
    if (!g_installed.load()) return;
    std::lock_guard<std::mutex> lock(g_m);
    size_t n = static_cast<size_t>(std::snprintf(out, capacity, "size_answers since_the_pick"));
    const auto add = [&](const char* format, auto... args) {
        if (n >= capacity) return;
        const int k = std::snprintf(out + n, capacity - n, format, args...);
        if (k > 0) n += static_cast<size_t>(k);
    };
    for (uint32_t a = 0; a < kApis; ++a) {
        const Pick& p = g_pick[a];
        if (!p.answers[0].calls) continue;
        add(" %s{", kNames[a]);
        for (const Answer& x : p.answers) if (x.calls) add("%s%ux%u:%llu", &x == p.answers ? "" : " ", x.w, x.h, static_cast<unsigned long long>(x.calls));
        if (p.others) add(" others:%llu", static_cast<unsigned long long>(p.others));
        add("}");
    }
}
void FormatRecentSizes(char* out, uint32_t capacity)
{
    if (!out || !capacity) return;
    out[0] = 0;
    size_t n = 0;
    for (uint32_t i = 0; i < kRecent && i < t_recent_n && n < capacity; ++i) {
        const Recent& r = t_recent[(t_recent_n - i) % kRecent];
        const int k = std::snprintf(out + n, capacity - n, "%s%s=%ux%u", i ? " " : "", kNames[r.api], r.w, r.h);
        if (k > 0) n += static_cast<size_t>(k);
    }
}
void ResetSizeProbeForTest()
{
    std::lock_guard<std::mutex> lock(g_m);
    for (Entry& e : g_e) e = Entry{};
    for (Pick& p : g_pick) p = Pick{};
    g_fs_last = -1; g_fs_changes[0] = g_fs_changes[1] = g_fs_at[0] = g_fs_at[1] = 0;
}
} // namespace na::native_present
