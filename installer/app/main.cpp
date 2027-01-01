// NeuralAlias desktop installer: a small frameless window whose face is a web page (installer/ui) drawn by WebView2.
// This file is the program behind the page: it finds the games on this PC, reads the graphics card, knows where
// NeuralAlias is already installed, and runs the install step (installer/engine) when Install or Uninstall is pressed.
// It installs nothing by itself and is never loaded by a game.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <dwmapi.h>
#include <dxgi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winhttp.h>
#include <propkey.h>
#include <propvarutil.h>

#include "WebView2.h"

#include "json.hpp"
#include "finders.hpp"
#include "library.hpp"
#include "pe.hpp"
#include "update.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace na;
using namespace na::installer;

namespace {

const wchar_t* const kClass = L"NeuralAliasInstallerWindow";
// The taskbar remembers an ID's relaunch icon. "NeuralAlias.DesktopInstaller" was registered by packages whose folders are
// gone, so Windows drew a blank page for it; this ID only ever points at the icon file in the state folder.
constexpr wchar_t kAppId[] = L"NeuralAlias.Installer";
const wchar_t* const kHost = L"neuralalias.example"; // the page's make-believe address; it never leaves this PC
const UINT WM_APP_JSON = WM_APP + 1;
const UINT WM_APP_REPORT_DONE = WM_APP + 2;
const int kBaseW = 1440, kBaseH = 884; // the window the design was drawn for, before screen scaling

// ---- small helpers --------------------------------------------------------------------------------------------
std::wstring widen(std::string_view s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string narrow(std::wstring_view w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::string u8(const fs::path& p) { return narrow(p.wstring()); }
std::string read_file(const fs::path& p, unsigned long long limit = 16ull << 20) { return pe::slurp(p, limit); }
fs::path g_window_log;
// One line per event in installer\window-log.txt, so a window that went away can say why (kept under 256 KB).
void note(const std::string& what)
{
    if (g_window_log.empty()) return;
    std::error_code ec;
    if (fs::file_size(g_window_log, ec) > 256 * 1024 && !ec) fs::remove(g_window_log, ec);
    SYSTEMTIME t{};
    GetLocalTime(&t);
    char stamp[64];
    std::snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d:%02d.%03d pid=%lu ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (unsigned long)GetCurrentProcessId());
    std::ofstream(g_window_log, std::ios::binary | std::ios::app) << stamp << what << "\r\n";
}
LONG WINAPI on_crash(EXCEPTION_POINTERS* info)
{
    char line[160];
    std::snprintf(line, sizeof line, "CRASH code=0x%08lX address=%p", info && info->ExceptionRecord ? (unsigned long)info->ExceptionRecord->ExceptionCode : 0ul,
                  info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionAddress : nullptr);
    note(line);
    return EXCEPTION_CONTINUE_SEARCH;
}

void write_file(const fs::path& p, std::string_view text)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(text.data(), (std::streamsize)text.size());
}
fs::path known_folder(REFKNOWNFOLDERID id)
{
    PWSTR raw = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) out = raw;
    CoTaskMemFree(raw);
    return out;
}
std::wstring reg_string(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view = 0)
{
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE | view, &h) != ERROR_SUCCESS) return {};
    wchar_t buf[1024] = {};
    DWORD size = sizeof buf - sizeof(wchar_t), type = 0;
    const LSTATUS st = RegQueryValueExW(h, value, nullptr, &type, (BYTE*)buf, &size);
    RegCloseKey(h);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return {};
    return buf;
}
std::vector<std::wstring> reg_subkeys(HKEY root, const wchar_t* key, REGSAM view = 0)
{
    std::vector<std::wstring> out;
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_ENUMERATE_SUB_KEYS | view, &h) != ERROR_SUCCESS) return out;
    for (DWORD i = 0; i < 4096; ++i) {
        wchar_t name[256] = {};
        DWORD n = 255;
        if (RegEnumKeyExW(h, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        out.emplace_back(name);
    }
    RegCloseKey(h);
    return out;
}

// A callback object WebView2 can call. One template covers every "…Handler" interface it uses.
template <typename Iface, typename... Args>
class Handler final : public Iface {
public:
    Handler(REFIID iid, std::function<HRESULT(Args...)> fn) : iid_(iid), fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, iid_)) { *out = static_cast<Iface*>(this); AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --refs_;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Args... args) override { return fn_(args...); }

private:
    IID iid_;
    std::function<HRESULT(Args...)> fn_;
    std::atomic<ULONG> refs_{ 1 };
};

// ---- what the program holds -----------------------------------------------------------------------------------
HWND g_hwnd = nullptr;
ICoreWebView2Controller* g_controller = nullptr;
ICoreWebView2* g_webview = nullptr;
fs::path g_exe_dir, g_data, g_state, g_web;
Catalog g_catalog;
Build g_build;
std::mutex g_lock;
std::vector<Entry> g_games;
// Held while a game's folder is read, and by an install or uninstall from start to end: a file that is being read
// cannot be removed. Taken before g_lock, never after it.
std::recursive_mutex g_folders;
std::atomic<bool> g_busy{ false }, g_scanning{ false };
bool g_reporting = false; // UI thread only. Reports never block the game library.
std::string g_gpu_json = "{\"dlss\":[1,1,1],\"fsr\":[1,1]}", g_gpu_text;

void post(std::string json, UINT message = WM_APP_JSON)
{
    if (!g_hwnd) return;
    auto* heap = new std::string(std::move(json));
    if (!PostMessageW(g_hwnd, message, 0, (LPARAM)heap)) delete heap;
}

// ---- graphics card --------------------------------------------------------------------------------------------
// First cut of the plan's section 4a table, from the card's own name. A part is struck only when the table says
// that kind of card cannot run it; anything unknown is left available.
void read_gpu()
{
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void**)&factory)) || !factory) return;
    DXGI_ADAPTER_DESC1 best{};
    LARGE_INTEGER best_driver{};
    bool found = false;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) break;
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (!found || d.DedicatedVideoMemory > best.DedicatedVideoMemory)) {
            best = d;
            found = true;
            best_driver.QuadPart = 0;
            adapter->CheckInterfaceSupport(IID_IDXGIDevice, &best_driver);
        }
        adapter->Release();
    }
    factory->Release();
    if (!found) return;

    const std::string name = narrow(best.Description);
    std::string upper = name;
    for (char& c : upper) if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    const auto number_after = [&](const char* word) {
        const size_t at = upper.find(word);
        if (at == std::string::npos) return -1;
        size_t i = at + std::strlen(word);
        while (i < upper.size() && upper[i] == ' ') ++i;
        int n = 0, digits = 0;
        while (i < upper.size() && upper[i] >= '0' && upper[i] <= '9') { n = n * 10 + (upper[i] - '0'); ++i; ++digits; }
        return digits ? n : -1;
    };
    int dlss[3] = { 1, 1, 1 }, fsr[2] = { 1, 1 };
    std::string driver;
    if (best.VendorId == 0x10DE) {
        const bool rtx = upper.find("RTX") != std::string::npos;
        const int model = number_after("RTX");
        if (!rtx) { dlss[0] = dlss[1] = dlss[2] = 0; fsr[1] = 0; }
        else if (model >= 5000) { }
        else if (model >= 4000) { dlss[2] = 0; }
        else if (model >= 2000) { dlss[1] = dlss[2] = 0; }
        const unsigned sub = HIWORD(best_driver.LowPart), build = LOWORD(best_driver.LowPart);
        if (best_driver.QuadPart) {
            const unsigned v = (sub % 10) * 10000 + build;
            char text[32];
            std::snprintf(text, sizeof text, "%u.%02u", v / 100, v % 100);
            driver = text;
        }
    } else {
        dlss[0] = dlss[1] = dlss[2] = 0;
        if (best.VendorId == 0x1002) { const int model = number_after("RX"); if (model > 0 && model < 5000) fsr[1] = 0; }
        if (best_driver.QuadPart) {
            char text[48];
            std::snprintf(text, sizeof text, "%u.%u.%u.%u", (unsigned)HIWORD(best_driver.HighPart), (unsigned)LOWORD(best_driver.HighPart), (unsigned)HIWORD(best_driver.LowPart), (unsigned)LOWORD(best_driver.LowPart));
            driver = text;
        }
    }
    bool current = false;
    if (best.VendorId == 0x10DE && !g_catalog.min_nvidia_driver.empty() && !driver.empty())
        current = std::atof(driver.c_str()) >= std::atof(g_catalog.min_nvidia_driver.c_str());
    char nums[96];
    std::snprintf(nums, sizeof nums, "{\"dlss\":[%d,%d,%d],\"fsr\":[%d,%d]", dlss[0], dlss[1], dlss[2], fsr[0], fsr[1]);
    g_gpu_json = std::string(nums) + ",\"name\":" + json::quote(name) + ",\"driver\":" + json::quote(driver) + ",\"driverCurrent\":" + (current ? "true" : "false") + "}";
    g_gpu_text = name + (driver.empty() ? "" : ", driver " + driver);
}

// ---- finding the games ----------------------------------------------------------------------------------------
using Found = std::vector<LauncherGame>;

// ---- the hands ------------------------------------------------------------------------------------------------
// Every hand looks for games by a different trace. Launcher hands read the launcher's own records and are trusted.
// The other hands also see programs that are not games, so what they find must show enough game evidence
// (installer/core/finders.cpp) before it is inspected; Windows' own game list vouches for what it lists.

const REGSAM kViews[] = { KEY_WOW64_64KEY, KEY_WOW64_32KEY };

// Value names and their text, for registry keys whose value names are program paths.
std::vector<std::pair<std::wstring, std::wstring>> reg_values(HKEY root, const wchar_t* key, REGSAM view = 0)
{
    std::vector<std::pair<std::wstring, std::wstring>> out;
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE | view, &h) != ERROR_SUCCESS) return out;
    DWORD max_name = 0, max_data = 0;
    RegQueryInfoKeyW(h, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &max_name, &max_data, nullptr, nullptr);
    std::wstring name(max_name + 2, L'\0');
    std::vector<BYTE> data(std::min<DWORD>(max_data, 1u << 16) + 4);
    for (DWORD i = 0; i < 20000; ++i) {
        DWORD n = (DWORD)name.size(), size = (DWORD)data.size() - 2, type = 0;
        const LSTATUS st = RegEnumValueW(h, i, name.data(), &n, nullptr, &type, data.data(), &size);
        if (st == ERROR_NO_MORE_ITEMS) break;
        if (st != ERROR_SUCCESS && st != ERROR_MORE_DATA) continue;
        std::wstring text;
        if (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) { data[size] = 0; data[size + 1] = 0; text = (const wchar_t*)data.data(); }
        out.emplace_back(std::wstring(name.c_str(), n), std::move(text));
    }
    RegCloseKey(h);
    return out;
}
DWORD reg_dword(HKEY root, const wchar_t* key, const wchar_t* value, REGSAM view = 0)
{
    DWORD v = 0, size = sizeof v;
    return RegGetValueW(root, key, value, RRF_RT_REG_DWORD | (view == KEY_WOW64_32KEY ? RRF_SUBKEY_WOW6432KEY : view == KEY_WOW64_64KEY ? RRF_SUBKEY_WOW6464KEY : 0), nullptr, &v, &size) == ERROR_SUCCESS ? v : 0;
}
std::vector<fs::path> fixed_drives()
{
    std::vector<fs::path> out;
    wchar_t drives[512] = {};
    GetLogicalDriveStringsW(511, drives);
    for (const wchar_t* d = drives; *d; d += wcslen(d) + 1) if (GetDriveTypeW(d) == DRIVE_FIXED) out.emplace_back(d);
    return out;
}
// A program path as Windows writes it in its records: quotes, an icon index after a comma, arguments, "%VAR%".
fs::path program_from(std::wstring text)
{
    if (text.empty()) return {};
    if (text.find(L'%') != std::wstring::npos) {
        wchar_t buf[2048] = {};
        if (ExpandEnvironmentStringsW(text.c_str(), buf, 2047)) text = buf;
    }
    if (text[0] == L'"') { const size_t end = text.find(L'"', 1); text = text.substr(1, end == std::wstring::npos ? std::wstring::npos : end - 1); }
    std::wstring low = text;
    for (wchar_t& c : low) c = (wchar_t)towlower(c);
    const size_t at = low.find(L".exe");
    if (at == std::wstring::npos) return {};
    return fs::path(text.substr(0, at + 4));
}
std::wstring lower_w(std::wstring s)
{
    for (wchar_t& c : s) c = (wchar_t)towlower(c);
    return s;
}

// Steam: every library folder Steam lists (both copies of its list), each library's install records.
void find_steam(Found& out)
{
    std::vector<fs::path> roots;
    for (const std::wstring& r : { reg_string(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"),
                                   reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", KEY_WOW64_32KEY),
                                   reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", KEY_WOW64_64KEY) }) {
        if (r.empty()) continue;
        std::wstring w = r;
        std::replace(w.begin(), w.end(), L'/', L'\\');
        roots.emplace_back(w);
    }
    for (const fs::path& pf : { known_folder(FOLDERID_ProgramFilesX86), known_folder(FOLDERID_ProgramFiles) }) if (!pf.empty()) roots.push_back(pf / "Steam");
    std::error_code ec;
    std::vector<std::string> seen_roots;
    std::vector<std::string> seen;
    for (const fs::path& steam : roots) {
        if (!fs::is_directory(steam / "steamapps", ec)) continue;
        const std::string rk = path_key(steam);
        if (std::find(seen_roots.begin(), seen_roots.end(), rk) != seen_roots.end()) continue;
        seen_roots.push_back(rk);
        std::vector<fs::path> libraries{ steam };
        for (const fs::path& list : { steam / "steamapps" / "libraryfolders.vdf", steam / "config" / "libraryfolders.vdf" })
            for (const fs::path& p : steam_library_folders(read_file(list))) libraries.push_back(p);
        for (const fs::path& lib : libraries) {
            const std::string key = path_key(lib);
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            const fs::path apps = lib / "steamapps";
            for (const auto& e : fs::directory_iterator(apps, fs::directory_options::skip_permission_denied, ec)) {
                const std::wstring name = e.path().filename().wstring();
                if (name.rfind(L"appmanifest_", 0) != 0 || e.path().extension() != L".acf") continue;
                LauncherGame g;
                if (!steam_game_from_manifest(read_file(e.path(), 1u << 20), apps, g)) continue;
                g.cover = steam_cover(steam, g.id.substr(6));
                out.push_back(std::move(g));
            }
        }
    }
}
// Epic: the launcher's per-game records, then its own list of installed items (which survives a broken record).
void find_epic(Found& out)
{
    const fs::path data = known_folder(FOLDERID_ProgramData);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(data / "Epic" / "EpicGamesLauncher" / "Data" / "Manifests", fs::directory_options::skip_permission_denied, ec)) {
        if (e.path().extension() != L".item") continue;
        json::Value v;
        if (!json::parse(read_file(e.path(), 1u << 20), v)) continue;
        const std::string name = v.str("DisplayName"), where = v.str("InstallLocation"), app = v.str("AppName");
        if (name.empty() || where.empty() || v.boolean("bIsIncompleteInstall")) continue;
        // Epic lists engines and add-on content the same way as games; its own categories tell them apart.
        if (const json::Value* kinds = v.get("AppCategories"); kinds && kinds->type == json::Value::Arr && !kinds->a.empty()) {
            bool game = false, other = false;
            for (const json::Value& k : kinds->a) { const std::string c = lower(k.s); game |= c == "games"; other |= c == "engines" || c == "plugins" || c == "assets" || c == "software"; }
            if (other && !game) continue;
        }
        LauncherGame g;
        g.id = "epic:" + (app.empty() ? name : app);
        g.name = name;
        g.root = fs::path(widen(where));
        g.exe_hint = v.str("LaunchExecutable");
        out.push_back(std::move(g));
    }
    for (LauncherGame& g : epic_installed_list(read_file(data / "Epic" / "UnrealEngineLauncher" / "LauncherInstalled.dat", 4u << 20))) out.push_back(std::move(g));
}
void find_gog(Found& out)
{
    const wchar_t* base = L"SOFTWARE\\GOG.com\\Games";
    for (const REGSAM view : kViews)
        for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, base, view)) {
            const std::wstring key = std::wstring(base) + L"\\" + id;
            const std::wstring name = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"gameName", view);
            const std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"path", view);
            if (name.empty() || where.empty() || !reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"dependsOn", view).empty()) continue;
            LauncherGame g;
            g.id = "gog:" + narrow(id);
            g.name = narrow(name);
            g.root = where;
            g.exe_hint = narrow(reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"exeFile", view));
            out.push_back(std::move(g));
        }
}
void find_ea(Found& out)
{
    for (const REGSAM view : kViews)
        for (const wchar_t* base : { L"SOFTWARE\\EA Games", L"SOFTWARE\\Electronic Arts", L"SOFTWARE\\Origin Games", L"SOFTWARE\\Electronic Arts\\EA Games" }) {
            for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, base, view)) {
                const std::wstring key = std::wstring(base) + L"\\" + id;
                std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"Install Dir", view);
                if (where.empty()) where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"InstallDir", view);
                if (where.empty()) continue;
                std::wstring name = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"DisplayName", view);
                if (name.empty()) name = id;
                LauncherGame g;
                g.id = "ea:" + narrow(id);
                g.name = narrow(name);
                g.root = where;
                out.push_back(std::move(g));
            }
        }
}
void find_ubisoft(Found& out)
{
    const wchar_t* base = L"SOFTWARE\\Ubisoft\\Launcher\\Installs";
    for (const REGSAM view : kViews)
        for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, base, view)) {
            const std::wstring key = std::wstring(base) + L"\\" + id;
            std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"InstallDir", view);
            if (where.empty()) continue;
            std::replace(where.begin(), where.end(), L'/', L'\\');
            while (!where.empty() && where.back() == L'\\') where.pop_back();
            LauncherGame g;
            g.id = "ubisoft:" + narrow(id);
            g.root = where;
            g.name = name_for_root(g.root);
            out.push_back(std::move(g));
        }
}
// Xbox app: the folders each drive's .GamingRoot names (XboxGames unless the player chose another), plus
// ModifiableWindowsApps. Games there can take an add-on; games inside WindowsApps cannot.
void find_xbox(Found& out)
{
    std::error_code ec;
    for (const fs::path& drive : fixed_drives()) {
        std::vector<fs::path> homes{ drive / "XboxGames" };
        for (const std::string& f : gaming_root_folders(read_file(drive / ".GamingRoot", 1u << 16))) homes.push_back(drive / fs::path(widen(f)));
        homes.push_back(drive / "Program Files" / "ModifiableWindowsApps");
        std::vector<std::string> seen;
        for (const fs::path& home : homes) {
            const std::string hk = path_key(home);
            if (std::find(seen.begin(), seen.end(), hk) != seen.end()) continue;
            seen.push_back(hk);
            for (const auto& e : fs::directory_iterator(home, fs::directory_options::skip_permission_denied, ec)) {
                if (!e.is_directory(ec)) continue;
                LauncherGame g;
                g.id = "xbox:" + narrow(e.path().filename().wstring());
                g.name = narrow(e.path().filename().wstring());
                g.root = fs::is_directory(e.path() / "Content", ec) ? e.path() / "Content" : e.path();
                g.xbox = path_key(g.root).find("\\windowsapps\\") != std::string::npos;
                g.caveat = "Xbox app game: if Install is refused, allow mods for it in the Xbox app first.";
                out.push_back(std::move(g));
            }
        }
    }
}
// Launchers that keep their list in a text file or a registry key of their own: Legendary and Heroic (Epic and GOG
// games through another launcher), itch, Rockstar.
void find_other_launchers(Found& out)
{
    const fs::path roaming = known_folder(FOLDERID_RoamingAppData), home = known_folder(FOLDERID_Profile);
    for (const fs::path& f : { roaming / "heroic" / "legendaryConfig" / "legendary" / "installed.json", home / ".config" / "legendary" / "installed.json",
                               roaming / "legendary" / "installed.json" })
        for (LauncherGame& g : legendary_installed(read_file(f, 8u << 20))) out.push_back(std::move(g));
    for (LauncherGame& g : heroic_gog_installed(read_file(roaming / "heroic" / "gog_store" / "installed.json", 8u << 20))) out.push_back(std::move(g));
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(roaming / "itch" / "apps", fs::directory_options::skip_permission_denied, ec)) {
        if (!e.is_directory(ec)) continue;
        LauncherGame g;
        g.id = "itch:" + narrow(e.path().filename().wstring());
        g.root = e.path();
        g.name = name_for_root(g.root);
        out.push_back(std::move(g));
    }
    for (const REGSAM view : kViews)
        for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Rockstar Games", view)) {
            const std::wstring key = L"SOFTWARE\\Rockstar Games\\" + id;
            const std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"InstallFolder", view);
            if (where.empty()) continue;
            LauncherGame g;
            g.id = "rockstar:" + narrow(id);
            g.root = where;
            g.name = narrow(id);
            out.push_back(std::move(g));
        }
}
// Windows' list of installed programs (what Settings > Apps shows). Every launcher writes here, and so does every
// other program, so these need game evidence.
void find_installed_programs(Found& out)
{
    struct Place { HKEY root; REGSAM view; };
    for (const Place p : { Place{ HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY }, Place{ HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY }, Place{ HKEY_CURRENT_USER, 0 } }) {
        const wchar_t* base = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
        for (const std::wstring& id : reg_subkeys(p.root, base, p.view)) {
            const std::wstring key = std::wstring(base) + L"\\" + id;
            if (reg_dword(p.root, key.c_str(), L"SystemComponent", p.view) == 1) continue;
            if (!reg_string(p.root, key.c_str(), L"ParentKeyName", p.view).empty()) continue; // an update to another program
            const std::wstring name = reg_string(p.root, key.c_str(), L"DisplayName", p.view);
            if (name.empty()) continue;
            LauncherGame g;
            g.generic = true;
            g.name = narrow(name);
            if (store_uninstaller(narrow(reg_string(p.root, key.c_str(), L"UninstallString", p.view)), g_catalog)) g.vouched = kGameEvidence;
            std::error_code ec;
            const fs::path icon = program_from(reg_string(p.root, key.c_str(), L"DisplayIcon", p.view));
            std::wstring where = reg_string(p.root, key.c_str(), L"InstallLocation", p.view);
            if (!where.empty() && where.front() == L'"') where = where.substr(1, where.find(L'"', 1) - 1);
            while (!where.empty() && (where.back() == L'\\' || where.back() == L'/')) where.pop_back();
            if (!where.empty() && fs::is_directory(where, ec)) g.root = where;
            if (!icon.empty() && fs::is_regular_file(icon, ec) && !helper_program(lower(narrow(icon.stem().wstring())))) {
                if (g.root.empty() || path_inside(path_key(icon), path_key(g.root))) { g.exe_path = icon; if (g.root.empty()) g.root = game_root_for_exe(icon); }
            }
            if (g.root.empty()) continue;
            out.push_back(std::move(g));
        }
    }
}
// Program paths from Windows' own records. `vouch` is how far the record itself says "this is a game".
void from_programs(Found& out, const std::vector<std::pair<fs::path, std::string>>& programs, int vouch)
{
    std::error_code ec;
    std::vector<std::string> roots;
    for (const auto& pr : programs) {
        const fs::path& exe = pr.first;
        if (exe.empty() || lower_w(exe.extension().wstring()) != L".exe" || system_path(exe) || !fs::is_regular_file(exe, ec)) continue;
        const std::string stem = lower(narrow(exe.stem().wstring()));
        if (helper_program(stem)) continue;
        if (std::find(g_catalog.not_game_programs.begin(), g_catalog.not_game_programs.end(), stem) != g_catalog.not_game_programs.end()) continue;
        const fs::path root = game_root_for_exe(exe);
        const std::string key = path_key(root);
        if (std::find(roots.begin(), roots.end(), key) != roots.end()) continue;
        roots.push_back(key);
        LauncherGame g;
        g.generic = true;
        g.vouched = vouch;
        g.root = root;
        g.exe_path = exe;
        g.name = pr.second.empty() ? name_for_root(root) : pr.second;
        if (g.name.size() > 4 && lower(g.name.substr(g.name.size() - 4)) == ".exe") g.name.resize(g.name.size() - 4);
        out.push_back(std::move(g));
    }
}
// Windows' own game list: every program the Game Bar has recognised as a game, with the exact program.
void find_windows_game_list(Found& out)
{
    std::vector<std::pair<fs::path, std::string>> programs;
    const wchar_t* base = L"System\\GameConfigStore\\Children";
    for (const std::wstring& id : reg_subkeys(HKEY_CURRENT_USER, base)) {
        const std::wstring key = std::wstring(base) + L"\\" + id;
        const fs::path exe = program_from(reg_string(HKEY_CURRENT_USER, key.c_str(), L"MatchedExeFullPath"));
        if (!exe.empty()) programs.emplace_back(exe, std::string());
    }
    from_programs(out, programs, kGameEvidence);
}
// Shortcuts in the Start menu and on the desktop, the player's and everyone's.
void find_shortcuts(Found& out)
{
    std::vector<std::pair<fs::path, std::string>> programs;
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&link)) || !link) return;
    IPersistFile* file = nullptr;
    if (FAILED(link->QueryInterface(IID_IPersistFile, (void**)&file)) || !file) { link->Release(); return; }
    std::error_code ec;
    for (const fs::path& top : { known_folder(FOLDERID_Programs), known_folder(FOLDERID_CommonPrograms), known_folder(FOLDERID_Desktop), known_folder(FOLDERID_PublicDesktop) }) {
        if (top.empty()) continue;
        int looked = 0;
        for (fs::recursive_directory_iterator it(top, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            if (it.depth() > 3) { it.disable_recursion_pending(); continue; }
            if (++looked > 4000) break;
            if (lower_w(it->path().extension().wstring()) != L".lnk") continue;
            wchar_t target[MAX_PATH * 2] = {};
            if (FAILED(file->Load(it->path().c_str(), STGM_READ)) || FAILED(link->GetPath(target, MAX_PATH * 2 - 1, nullptr, SLGP_RAWPATH)) || !target[0]) continue;
            programs.emplace_back(program_from(target), narrow(it->path().stem().wstring()));
        }
    }
    file->Release();
    link->Release();
    from_programs(out, programs, 0);
}
// Programs this PC has run that Windows wrote down: per-program graphics settings (players set these for games),
// the names Explorer shows for programs, the compatibility records.
void find_programs_run(Found& out)
{
    std::vector<std::pair<fs::path, std::string>> chosen_gpu, others;
    for (const auto& v : reg_values(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences")) chosen_gpu.emplace_back(program_from(v.first), std::string());
    from_programs(out, chosen_gpu, 1);
    for (const auto& v : reg_values(HKEY_CURRENT_USER, L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache")) {
        const std::wstring suffix = L".FriendlyAppName";
        if (v.first.size() <= suffix.size() || v.first.compare(v.first.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        others.emplace_back(program_from(v.first.substr(0, v.first.size() - suffix.size())), narrow(v.second));
    }
    for (const auto& v : reg_values(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Compatibility Assistant\\Store")) others.emplace_back(program_from(v.first), std::string());
    for (const HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE })
        for (const auto& v : reg_values(root, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers")) others.emplace_back(program_from(v.first), std::string());
    from_programs(out, others, 0);
}
// The folders games are kept in on every drive, for games no record names (copied, moved, or from a store this
// installer does not know).
void find_on_drives(Found& out)
{
    wchar_t windir[MAX_PATH] = {};
    GetWindowsDirectoryW(windir, MAX_PATH);
    const std::string system = path_key(fs::path(windir).root_path());
    for (const fs::path& drive : fixed_drives()) {
        for (const fs::path& dir : sweep_drive(drive, path_key(drive) == system)) {
            LauncherGame g;
            g.generic = true;
            g.root = dir;
            g.name = name_for_root(dir);
            out.push_back(std::move(g));
        }
    }
}
// Games the player added: their own program choice, which also stands for a game a launcher knows.
void find_added(Found& out)
{
    const std::string text = read_file(g_state / "added.txt", 1u << 20);
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        at = end + 1;
        if (line.empty()) continue;
        LauncherGame g;
        g.exe_path = fs::path(widen(line));
        g.root = game_root_for_exe(g.exe_path);
        g.id = "added:" + path_key(g.root);
        g.name = name_for_root(g.root);
        g.added = true;
        out.push_back(std::move(g));
    }
    // Folders added by older installers.
    const std::string folders = read_file(g_state / "folders.txt", 1u << 20);
    at = 0;
    while (at < folders.size()) {
        size_t end = folders.find('\n', at);
        if (end == std::string::npos) end = folders.size();
        std::string line = folders.substr(at, end - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        at = end + 1;
        if (line.empty()) continue;
        LauncherGame g;
        g.root = fs::path(widen(line));
        g.id = "folder:" + line;
        g.name = narrow(g.root.filename().wstring());
        out.push_back(std::move(g));
    }
}

std::string entry_json(const Entry& e) { return game_json(e.game, e.facts, g_catalog, g_build, e.cover_url); }

// The window loads covers from its own folder, so each cover is copied there once.
std::string place_cover(const LauncherGame& g)
{
    if (g.cover.empty()) return {};
    std::error_code ec;
    const std::string leaf = label_for(g.id) + u8(g.cover.extension());
    const fs::path dst = g_web / "covers" / widen(leaf);
    fs::create_directories(dst.parent_path(), ec);
    const auto size = fs::file_size(g.cover, ec);
    if (ec) return {};
    if (!fs::exists(dst, ec) || fs::file_size(dst, ec) != size) {
        fs::copy_file(g.cover, dst, fs::copy_options::overwrite_existing, ec);
        if (ec) return {};
    }
    return "covers/" + leaf + "?" + std::to_string((unsigned long long)size);
}

// A folder as one comparable text, through any link or junction it is reached by.
std::string real_key(const fs::path& p)
{
    std::error_code ec;
    fs::path real = fs::canonical(p, ec);
    if (ec) real = p;
    std::wstring w = real.wstring();
    if (w.rfind(L"\\\\?\\", 0) == 0) w = w.substr(4);
    return path_key(fs::path(w));
}

// Games the player removed from the list: "<id>\t<folder>" per line.
std::vector<std::pair<std::string, std::string>> read_hidden()
{
    std::vector<std::pair<std::string, std::string>> out;
    const std::string text = read_file(g_state / "hidden.txt", 1u << 20);
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const size_t tab = line.find('\t');
        if (!line.empty()) out.emplace_back(line.substr(0, tab), tab == std::string::npos ? std::string() : line.substr(tab + 1));
    }
    return out;
}

// Puts what one hand found into the library. The same game reached by several hands is kept once: the first
// hand's record wins (launchers come first, so their names and covers stay), except that the player's own program
// choice replaces the program a launcher pointed at.
struct Merger {
    std::vector<Entry>& all;
    std::vector<std::pair<std::string, std::string>> hidden;
    std::string log;
    std::vector<std::string> tools{}; // folders a launcher names whose program is known not to be a game
    std::vector<Entry> saved{}; // the last list, when only changes are looked for
    // What is saved about a game still holds while it is the same game in the same place and its program is unchanged.
    Facts read(const LauncherGame& g)
    {
        for (const Entry& s : saved) {
            if (s.game.id != g.id || s.game.root != g.root || s.game.exe_path != g.exe_path || s.game.added != g.added) continue;
            if (s.stamp.empty() || program_stamp(s.facts) != s.stamp) break;
            Facts f = s.facts;
            refresh_install(f);
            return f;
        }
        return inspect(g, g_catalog);
    }
    // Games only the slow search finds (Windows' records, the drives) come from the last list while they are still there.
    void keep_saved(const std::vector<std::string>& read_again)
    {
        int count = 0;
        for (const Entry& s : saved) try {
            const std::string stamp = program_stamp(s.facts);
            if (stamp.empty() || s.game.hand == "Games you added") continue; // those have a list of their own
            std::lock_guard<std::recursive_mutex> reading(g_folders);
            Entry e = s;
            if (stamp == e.stamp) refresh_install(e.facts);
            else {
                e.facts = inspect(e.game, g_catalog); // the game was updated
                if (!e.facts.found) continue;
                e.dir_key = real_key(e.facts.dir);
            }
            // A launcher that was just asked and no longer names its game: gone, unless NeuralAlias is still in there.
            if (!e.facts.installed && std::find(read_again.begin(), read_again.end(), e.game.hand) != read_again.end()) continue;
            bool known = false;
            for (const Entry& o : all) if (o.game.id == e.game.id || o.dir_key == e.dir_key || path_inside(e.root_key, o.root_key) || path_inside(o.root_key, e.root_key)) { known = true; break; }
            for (const auto& h : hidden) if (h.first == e.game.id || (!h.second.empty() && h.second == e.root_key)) known = true;
            if (known) continue;
            all.push_back(std::move(e));
            ++count;
        } catch (...) { // one unreadable game never costs the rest
        }
        log += "From the last list: " + std::to_string(count) + "\r\n";
    }
    int add(Found& found, const char* hand)
    {
        int count = 0, looked = 0, weak = 0;
        const auto began = GetTickCount64();
        bool late = false;
        for (LauncherGame& g : found) {
            // A hand that sees other programs gets a minute; a slow disk never holds the library back for long.
            if (g.generic && GetTickCount64() - began > 60000) { late = true; break; }
            try {
                std::lock_guard<std::recursive_mutex> reading(g_folders);
                ++looked;
                g.hand = hand;
                const std::string rkey = real_key(g.root);
                if (rkey.empty() || (g.generic && system_path(g.root))) continue;
                // The player's program for a game already in the list replaces the program that was chosen for it.
                if (g.added) {
                    bool merged = false;
                    const std::string ekey = real_key(g.exe_path);
                    for (Entry& e : all) {
                        if (!path_inside(ekey, e.root_key) && !path_inside(ekey, e.dir_key)) continue;
                        LauncherGame again = e.game;
                        again.exe_path = g.exe_path;
                        again.added = true;
                        const Facts f = inspect(again, g_catalog);
                        if (f.found) { e.game = std::move(again); e.facts = f; e.dir_key = real_key(f.dir); }
                        merged = true;
                        break;
                    }
                    if (merged) { ++count; continue; }
                }
                bool hide = false;
                for (const auto& h : hidden) if (h.first == g.id || (!h.second.empty() && h.second == rkey)) hide = true;
                if (hide && !g.added) continue;
                // A hand that also sees other programs: nothing inside a game already listed, nothing that holds one.
                bool known = false;
                if (g.generic)
                    for (const Entry& e : all) if (path_inside(rkey, e.root_key) || path_inside(e.root_key, rkey)) { known = true; break; }
                if (known) continue;
                if (g.generic) for (const std::string& t : tools) if (path_inside(rkey, t)) { known = true; break; }
                if (known) { ++weak; continue; }
                if (const auto c = g_catalog.games.find(g.id); c != g_catalog.games.end() && c->second.verdict == "hide") { tools.push_back(rkey); ++weak; continue; }
                Entry e;
                if (g.generic) {
                    // A quick look at the folder first. With no sign at all it is left alone; otherwise its program is
                    // found and the whole is judged, the same way for every hand.
                    const Evidence first = game_evidence(g.root, g.exe_path);
                    std::error_code ec;
                    const bool ours = fs::is_regular_file(g.root / "NeuralAliasHost.ini", ec); // an installed game stays listed, so it can be removed
                    if (first.score + g.vouched < 1 && !ours) { ++weak; continue; }
                    const bool likely = first.score + g.vouched >= kGameEvidence;
                    e.facts = inspect(g, g_catalog, likely ? 200000 : 5000);
                    if (!e.facts.found) { ++weak; continue; }
                    Verdict v = judge(g, e.facts, g_catalog);
                    std::string signs;
                    for (const std::string& s : v.evidence.signs) signs += (signs.empty() ? "" : ", ") + s;
                    const int score = v.evidence.score + g.vouched;
                    if (likely || v.game)
                        log += std::string("  ") + hand + ": " + u8(g.root) + (v.game ? " (evidence " : " NOT A GAME, " + v.why + " (evidence ") + std::to_string(score) + ": " + signs + ")\r\n";
                    if (!v.game) { ++weak; continue; }
                    if (!likely) e.facts = inspect(g, g_catalog); // now the full look, for anti-cheat and DLSS deeper down
                } else {
                    e.facts = read(g);
                }
                if (!e.facts.found) continue;
                // A launcher's own record may name its client or an editor beside its games.
                if (!g.generic && !g.added && !e.facts.installed)
                    if (const std::string why = not_a_game(g.root, e.facts.dir / widen(e.facts.exe), g_catalog, false); !why.empty()) {
                        log += std::string("  ") + hand + ": " + u8(g.root) + " NOT A GAME, " + why + "\r\n";
                        tools.push_back(rkey);
                        ++weak;
                        continue;
                    }
                std::string root_key = rkey;
                if (g.generic) {
                    // The game's own top folder, from the program that was picked; the same game seen from inside
                    // one of its folders becomes one entry.
                    g.root = game_root_for_exe(e.facts.dir / widen(e.facts.exe));
                    root_key = real_key(g.root);
                    if (g.name.empty()) g.name = name_for_root(g.root);
                    for (const Entry& o : all) if (path_inside(root_key, o.root_key) || path_inside(o.root_key, root_key)) { known = true; break; }
                    if (known) continue;
                    if (g.id.empty()) g.id = "path:" + root_key;
                    for (const auto& h : hidden) if (h.first == g.id || h.second == root_key) known = true;
                    if (known) continue;
                }
                const std::string dir = real_key(e.facts.dir);
                bool twice = false;
                for (const Entry& o : all) if (o.dir_key == dir) { twice = true; break; } // the same game known to two launchers
                if (twice) continue;
                e.root_key = root_key;
                e.dir_key = dir;
                e.cover_url = place_cover(g);
                e.game = std::move(g);
                all.push_back(std::move(e));
                ++count;
            } catch (...) {
                // One unreadable game never costs the rest of this hand's games.
            }
        }
        log += std::string(hand) + ": " + std::to_string(looked) + " looked at, " + std::to_string(count) + " new" + (weak ? ", " + std::to_string(weak) + " not games" : std::string()) + (late ? ", stopped after a minute" : "") + "\r\n";
        return count;
    }
};

// The library as the window shows it and as the next start picks it up. The caller holds g_lock.
std::string save_library_locked()
{
    std::string list = "[";
    for (size_t i = 0; i < g_games.size(); ++i) {
        g_games[i].stamp = program_stamp(g_games[i].facts);
        list += (i ? "," : "") + entry_json(g_games[i]);
    }
    list += "]";
    write_file(g_state / "library.json", list);
    write_file(g_state / "library-saved.json", save_list(g_games));
    return list;
}
void post_library_locked()
{
    post("{\"ev\":\"library\",\"games\":" + save_library_locked() + "}");
}

// Everything is read once, on the first start, and whenever the player presses Sync. Any other start asks the
// launchers what changed and takes the rest from the last list: no drive is searched again.
void scan(bool everything)
{
    if (g_scanning.exchange(true)) return;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const auto started = GetTickCount64();
    struct Source { const char* name; void (*find)(Found&); bool quick; };
    const Source sources[] = { { "Steam", find_steam, true }, { "Epic Games", find_epic, true }, { "GOG", find_gog, true }, { "EA app", find_ea, true }, { "Ubisoft Connect", find_ubisoft, true },
        { "Xbox app", find_xbox, true }, { "Other launchers", find_other_launchers, true }, { "Windows game list", find_windows_game_list, false },
        { "Installed programs", find_installed_programs, false }, { "Shortcuts", find_shortcuts, false }, { "Programs you have run", find_programs_run, false },
        { "Game folders on every drive", find_on_drives, false }, { "Games you added", find_added, true } };
    std::vector<Entry> all;
    Merger merge{ all, read_hidden(), {}, {}, {} };
    if (!everything) everything = !load_list(read_file(g_state / "library-saved.json"), merge.saved);
    if (!everything) {
        std::lock_guard<std::mutex> hold(g_lock);
        if (g_games.empty()) g_games = merge.saved;
    }
    std::vector<std::string> read_again;
    for (const Source& s : sources) {
        if (!everything && !s.quick) continue;
        if (!everything && s.find == find_added) merge.keep_saved(read_again); // the player's own program choices come last
        const auto began = GetTickCount64();
        post(std::string("{\"ev\":\"scan\",\"launcher\":") + json::quote(s.name) + ",\"state\":\"now\"}");
        Found found;
        try { s.find(found); } catch (...) { }
        const int count = merge.add(found, s.name);
        merge.log += "  " + std::to_string(GetTickCount64() - began) + " ms\r\n";
        read_again.push_back(s.name);
        post(std::string("{\"ev\":\"scan\",\"launcher\":") + json::quote(s.name) + ",\"state\":\"done\",\"count\":" + std::to_string(count) + "}");
        // A game can be installed to as soon as it is found.
        std::lock_guard<std::mutex> hold(g_lock);
        for (const Entry& e : all) {
            bool known = false;
            for (const Entry& g : g_games) if (g.game.id == e.game.id) { known = true; break; }
            if (!known) g_games.push_back(e);
        }
    }
    {
        // An install or uninstall may have finished since a game was read: our own files are looked at once more.
        std::lock_guard<std::recursive_mutex> reading(g_folders);
        std::lock_guard<std::mutex> hold(g_lock);
        for (Entry& e : all) refresh_install(e.facts);
        g_games = std::move(all);
        post_library_locked();
    }
    write_file(g_state / "scan-log.txt", merge.log + (everything ? "Everything was read. Took " : "Only changes were looked for. Took ") + std::to_string(GetTickCount64() - started) + " ms\r\n");
    CoUninitialize();
    g_scanning = false;
}

// ---- running the install step ---------------------------------------------------------------------------------
std::wstring arg(std::wstring text)
{
    text.erase(std::remove(text.begin(), text.end(), L'"'), text.end());
    while (!text.empty() && text.back() == L'\\') text.pop_back(); // a trailing backslash would swallow the closing quote
    return L"\"" + text + L"\"";
}
std::wstring powershell()
{
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    return std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
}
struct Run { bool started = false, declined = false; DWORD code = 1; };
Run run_script(const fs::path& script, const std::wstring& args, bool elevated, const std::function<void()>& tick)
{
    Run r;
    const std::wstring params = L"-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + arg(script.wstring()) + L" " + args;
    HANDLE process = nullptr;
    if (elevated) {
        const std::wstring exe = powershell();
        SHELLEXECUTEINFOW info{};
        info.cbSize = sizeof info;
        info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        info.hwnd = g_hwnd;
        info.lpVerb = L"runas";
        info.lpFile = exe.c_str();
        info.lpParameters = params.c_str();
        info.nShow = SW_HIDE;
        if (!ShellExecuteExW(&info)) { r.declined = GetLastError() == ERROR_CANCELLED; return r; }
        process = info.hProcess;
    } else {
        std::wstring line = arg(powershell()) + L" " + params;
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return r;
        CloseHandle(pi.hThread);
        process = pi.hProcess;
    }
    if (!process) return r;
    r.started = true;
    while (WaitForSingleObject(process, 120) == WAIT_TIMEOUT) if (tick) tick();
    if (tick) tick();
    GetExitCodeProcess(process, &r.code);
    CloseHandle(process);
    return r;
}
bool can_write(const fs::path& dir)
{
    const std::wstring probe = (dir / L"na-write-test.tmp").wstring();
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD why = GetLastError(); // a file left by an earlier try says the folder can be written; a protected one never does
        return why == ERROR_FILE_EXISTS || why == ERROR_SHARING_VIOLATION || why == ERROR_DISK_FULL;
    }
    CloseHandle(h);
    return true;
}

void job(std::string id, std::string parts, bool install)
{
    Entry e;
    bool have = false;
    // Only this one game is needed, never the whole library.
    for (;;) {
        const bool last = !g_scanning; // read before the look, so a list that came in between is seen
        {
            std::lock_guard<std::mutex> hold(g_lock);
            for (const Entry& g : g_games) if (g.game.id == id) { e = g; have = true; break; }
        }
        if (have || last) break;
        Sleep(50);
    }
    std::unique_lock<std::recursive_mutex> folders(g_folders);
    if (have) {
        const Facts now = inspect(e.game, g_catalog); // what is in its folder at this moment
        if (now.found) e.facts = now;
    }
    const std::string qid = json::quote(id);
    const auto fail = [&](const std::string& why, const std::string& todo) {
        post("{\"ev\":\"done\",\"id\":" + qid + ",\"ok\":false,\"why\":" + json::quote(why) + ",\"todo\":" + json::quote(todo) + "}");
        g_busy = false;
    };
    if (!have) { fail("This game is no longer in the library.", "Press Sync to read the library again."); return; }

    const fs::path progress = g_state / "progress.txt", result = g_state / "result.json";
    std::error_code ec;
    fs::remove(progress, ec);
    fs::remove(result, ec);
    std::wstring args = std::wstring(L"-Action ") + (install ? L"Deploy" : L"Rollback") +
        L" -GameDir " + arg(e.facts.dir.wstring()) + L" -Exe " + arg(widen(e.facts.exe)) +
        L" -Label " + arg(widen(label_for(id))) + L" -Title " + arg(widen(e.game.name)) +
        L" -DataRoot " + arg(g_data.wstring()) + L" -ProgressFile " + arg(progress.wstring()) + L" -ResultFile " + arg(result.wstring());
    if (const auto known = g_catalog.games.find(id); known != g_catalog.games.end() && !known->second.also_close.empty()) {
        std::string list;
        for (const std::string& n : known->second.also_close) list += (list.empty() ? "" : ",") + n;
        args += L" -AlsoClose " + arg(widen(list));
    }
    if (install)
        args += std::wstring(L" -Api ") + (e.facts.dx12 ? L"Dx12" : L"Dx11") + L" -Parts " + arg(widen(parts)) + L" -Store " + arg((g_exe_dir / "store").wstring());
    else if (!e.facts.record.empty())
        args += L" -Record " + arg(e.facts.record.wstring());
    else
        args += L" -NoRecord";

    const bool elevated = !can_write(e.facts.dir);
    if (elevated) post("{\"ev\":\"progress\",\"id\":" + qid + ",\"perm\":true}");
    int last = -1;
    const auto tick = [&] {
        const std::string text = read_file(progress, 1u << 16);
        int step = -1;
        for (size_t at = text.find("step "); at != std::string::npos; at = text.find("step ", at + 5)) step = std::atoi(text.c_str() + at + 5);
        if (step > last) { last = step; post("{\"ev\":\"progress\",\"id\":" + qid + ",\"step\":" + std::to_string(step) + "}"); }
    };
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const Run run = run_script(g_exe_dir / "engine" / "na-engine.ps1", args, elevated, tick);
    CoUninitialize();
    if (run.declined) { fail("Windows permission was not given.", "Nothing was changed. Press Try again and choose Yes on the Windows prompt."); return; }
    if (!run.started) { fail("The install step could not be started.", "Nothing was changed. Use Save a report."); return; }

    json::Value v;
    const bool parsed = json::parse(read_file(result, 1u << 20), v);
    // Read the folder again, so the window shows what is really there now.
    Entry fresh = e;
    fresh.facts = inspect(e.game, g_catalog);
    if (fresh.facts.found) {
        std::lock_guard<std::mutex> hold(g_lock);
        for (Entry& g : g_games) if (g.game.id == id) g.facts = fresh.facts;
        if (!g_scanning) save_library_locked(); // a list still being read is saved when it is whole
    }
    const std::string game = fresh.facts.found ? ",\"game\":" + entry_json(fresh) : "";
    if (parsed && v.boolean("ok"))
        post("{\"ev\":\"done\",\"id\":" + qid + ",\"ok\":true" + game + "}");
    else
        post("{\"ev\":\"done\",\"id\":" + qid + ",\"ok\":false,\"why\":" + json::quote(parsed ? v.str("why", "The step could not finish.") : "The install step stopped without an answer.") +
             ",\"todo\":" + json::quote(parsed ? v.str("todo") : "Nothing was left half done. Use Save a report.") + game + "}");
    g_busy = false;
}

void send_bug(std::string message, std::string reply)
{
    const fs::path words = g_state / "report-words.txt", result = g_state / "report-result.json";
    std::error_code ec;
    fs::remove(result, ec);
    if (ec) {
        post("{\"ev\":\"bugdone\",\"ok\":false,\"why\":\"The previous report receipt is in use. Try again shortly.\"}", WM_APP_REPORT_DONE);
        return;
    }
    write_file(words, message);
    const std::wstring args = L"-MessageFile " + arg(words.wstring()) + L" -Reply " + arg(widen(reply)) +
        L" -ResultFile " + arg(result.wstring()) + L" -Build " + arg(widen(g_build.hash)) + L" -Gpu " + arg(widen(g_gpu_text)) + L" -DataRoot " + arg(g_data.wstring());
    const Run run = run_script(g_exe_dir / "engine" / "na-bug-report.ps1", args, false, nullptr);
    fs::remove(words, ec);
    json::Value v;
    if (run.started && json::parse(read_file(result, 1u << 16), v) && !run.code && v.boolean("ok") && !v.str("id").empty())
        post("{\"ev\":\"bugdone\",\"ok\":true,\"id\":" + json::quote(v.str("id")) + "}", WM_APP_REPORT_DONE);
    else
        post("{\"ev\":\"bugdone\",\"ok\":false,\"why\":" + json::quote(v.str("why", "The report could not be sent. Check your internet connection and try again.")) + "}", WM_APP_REPORT_DONE);
}

void save_report()
{
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t name[96];
    swprintf(name, 96, L"NeuralAlias-install-report-%04d%02d%02d-%02d%02d%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const fs::path dst = known_folder(FOLDERID_Documents) / name;
    std::error_code ec;
    fs::copy_file(g_state / "install-log.txt", dst, fs::copy_options::overwrite_existing, ec);
    post("{\"ev\":\"report\",\"path\":" + json::quote(ec ? "" : "Documents\\" + narrow(name)) + "}");
}

// "Add a game": the player picks the game's program, as with other graphics add-ons. It goes through the same
// checks as every found game (DirectX version, 64-bit, own DLSS, anti-cheat) and is remembered for every later scan.
void remember_line(const fs::path& file, const std::string& line, bool keep)
{
    const std::string text = read_file(file, 1u << 20);
    std::string out;
    bool had = false;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string l = text.substr(at, end - at);
        at = end + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.empty()) continue;
        if (lower(l) == lower(line)) { had = true; if (!keep) continue; }
        out += l + "\r\n";
    }
    if (keep && !had) out += line + "\r\n";
    write_file(file, out);
}
void add_game_from(fs::path exe)
{
    for (int waited = 0; g_scanning && waited < 1200; ++waited) Sleep(100);
    std::error_code ec;
    const auto fail = [](const char* why) { post(std::string("{\"ev\":\"added\",\"ok\":false,\"why\":") + json::quote(why) + "}"); };
    const pe::Info info = pe::read(exe);
    if (!fs::is_regular_file(exe, ec) || !info.ok) { fail("That file is not a program NeuralAlias can read. Choose the game's .exe file."); return; }
    LauncherGame g;
    g.exe_path = exe;
    g.root = game_root_for_exe(exe);
    g.id = "added:" + path_key(g.root);
    g.name = name_for_root(g.root);
    g.added = true;
    remember_line(g_state / "added.txt", u8(exe), true);
    // Taking a game back that was removed from the list.
    {
        const std::string rkey = real_key(g.root);
        std::string keep;
        for (const auto& h : read_hidden()) if (h.second != rkey && h.first != g.id) keep += h.first + "\t" + h.second + "\r\n";
        write_file(g_state / "hidden.txt", keep);
    }
    std::lock_guard<std::recursive_mutex> reading(g_folders);
    std::lock_guard<std::mutex> hold(g_lock);
    Merger merge{ g_games, {}, {}, {}, {} };
    Found one{ g };
    merge.add(one, "Games you added");
    // Which entry now holds this program.
    const std::string ekey = real_key(exe);
    for (const Entry& e : g_games) {
        if (real_key(e.facts.dir / widen(e.facts.exe)) == ekey || (e.game.added && path_inside(ekey, e.root_key))) {
            post_library_locked();
            post("{\"ev\":\"added\",\"ok\":true,\"id\":" + json::quote(e.game.id) + "}");
            return;
        }
    }
    remember_line(g_state / "added.txt", u8(exe), false);
    fail("NeuralAlias could not find a game program there. Choose the game's own .exe file, not a launcher.");
}
void add_game()
{
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void**)&dialog)) || !dialog) return;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_NODEREFERENCELINKS);
    const COMDLG_FILTERSPEC kinds[] = { { L"Game program (*.exe)", L"*.exe" } };
    dialog->SetFileTypes(1, kinds);
    dialog->SetTitle(L"Choose the game's program (.exe)");
    std::wstring chosen;
    if (SUCCEEDED(dialog->Show(g_hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item)) && item) {
            PWSTR raw = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) && raw) chosen = raw;
            CoTaskMemFree(raw);
            item->Release();
        }
    }
    dialog->Release();
    if (chosen.empty()) return;
    std::thread(add_game_from, fs::path(chosen)).detach();
}
void add_folder() { add_game(); } // older windows' name for the same button

// "Remove from list": a game the player added is forgotten; any other game is hidden from later scans until the
// player adds it again. Installed games stay, so they can always be uninstalled.
void forget_game(const std::string& id)
{
    for (int waited = 0; g_scanning && waited < 1200; ++waited) Sleep(100);
    bool rescan = false, everything = false;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        for (size_t i = 0; i < g_games.size(); ++i) {
            Entry& e = g_games[i];
            if (e.game.id != id || e.facts.installed) continue;
            if (e.game.added) {
                remember_line(g_state / "added.txt", u8(e.game.exe_path), false);
                // A launcher's game with the player's own program: it goes back to the launcher's program.
                if (id.rfind("added:", 0) != 0) { rescan = true; everything = e.game.generic; break; }
            } else {
                remember_line(g_state / "hidden.txt", id + "\t" + e.root_key, true);
            }
            g_games.erase(g_games.begin() + (std::ptrdiff_t)i);
            post_library_locked();
            break;
        }
    }
    if (rescan) scan(everything);
}

// ---- update check (core/update.hpp says what is offered) ------------------------------------------------------------
// Once a day at most, on its own thread: two questions to GitHub's public interface, five seconds each, nothing
// sent but this installer's build hash. Any failure (no network, a firewall, GitHub busy, an answer it cannot
// read) offers nothing and asks again at the next start. The offer is a link the player opens; nothing is
// downloaded or replaced here, so an update check can never break an installation.
std::mutex g_update_lock;
std::wstring g_update_page;

std::string https_get(const std::wstring& path)
{
    std::string body;
    HINTERNET session = WinHttpOpen(L"NeuralAlias-Installer", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return body;
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);
    HINTERNET connect = WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    DWORD status = 0, size = sizeof status;
    if (request && WinHttpSendRequest(request, L"Accept: application/vnd.github+json\r\n", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr) &&
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) &&
        status == 200) {
        for (;;) {
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available) || !available || body.size() + available > (4u << 20)) break;
            std::string chunk(available, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(request, chunk.data(), available, &got) || !got) break;
            body.append(chunk.data(), got);
        }
    } else {
        body.clear();
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return status == 200 ? body : std::string();
}

void offer_update(const update::Release& r)
{
    {
        std::lock_guard<std::mutex> hold(g_update_lock);
        g_update_page = widen(r.page);
    }
    post("{\"ev\":\"update\",\"tag\":" + json::quote(r.tag) + "}");
}

void check_for_update()
{
    if (!update::PlausibleHash(g_build.hash)) return;
    const fs::path stamp = g_state / "update-check.json";
    const long long now = (long long)std::time(nullptr);
    json::Value last;
    if (json::parse(read_file(stamp, 64 * 1024), last) && last.type == json::Value::Obj && last.str("build") == g_build.hash) {
        const json::Value* at = last.get("at");
        if (at && at->type == json::Value::Num && now - (long long)at->n >= 0 && now - (long long)at->n < 24 * 3600) {
            update::Release kept;
            kept.tag = last.str("tag");
            kept.page = last.str("page");
            if (!kept.tag.empty() && !kept.page.empty()) offer_update(kept); // asked today: the same answer again
            return;
        }
    }
    const std::wstring repo = widen(std::string(update::kRepository));
    update::Release newest;
    if (!update::NewestRelease(https_get(L"/repos/" + repo + L"/releases?per_page=5"), g_build.hash, newest)) { note("update check: no release answer (offline or busy); asked again next start"); return; }
    bool behind = false;
    if (!newest.names_build) {
        const std::string compared = https_get(L"/repos/" + repo + L"/compare/" + widen(newest.tag) + L"..." + widen(g_build.hash));
        if (compared.empty()) { note("update check: no comparison answer; asked again next start"); return; }
        behind = update::BuildIsBehind(compared);
    }
    std::string record = "{\"build\":" + json::quote(g_build.hash) + ",\"at\":" + std::to_string(now);
    if (behind) record += ",\"tag\":" + json::quote(newest.tag) + ",\"page\":" + json::quote(newest.page);
    write_file(stamp, record + "}");
    note("update check: newest release " + newest.tag + (newest.names_build ? " is this build" : behind ? " is newer: offered" : " is not newer than this build"));
    if (behind) offer_update(newest);
}

// ---- messages from the window ---------------------------------------------------------------------------------
void toggle_max() { ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE); }

void on_message(const std::string& text)
{
    json::Value m;
    if (!json::parse(text, m)) return;
    const std::string cmd = m.str("cmd");
    if (cmd == "ready") {
        std::error_code ec;
        const bool never = fs::exists(g_state / "notes-never", ec);
        post(std::string("{\"ev\":\"hello\",\"gpu\":") + g_gpu_json + ",\"build\":{\"hash\":" + json::quote(g_build.hash) + ",\"have\":{\"dlss\":" + (g_build.dlss ? "true" : "false") +
             ",\"fsr\":" + (g_build.fsr ? "true" : "false") + "}},\"notesNever\":" + (never ? "true" : "false") + "}");
        // What the last scan found shows at once; what changed since then follows quietly.
        const std::string cached = read_file(g_state / "library.json");
        json::Value check;
        if (!cached.empty() && json::parse(cached, check) && check.type == json::Value::Arr && !check.a.empty()) post("{\"ev\":\"library\",\"games\":" + cached + "}");
        std::thread(scan, false).detach();
        static std::atomic<bool> asked{false};
        if (!asked.exchange(true)) std::thread(check_for_update).detach();
    } else if (cmd == "addgame") {
        add_game();
    } else if (cmd == "forget") {
        std::thread(forget_game, m.str("id")).detach();
    } else if (cmd == "sync") {
        if (!g_busy) std::thread(scan, true).detach();
    } else if (cmd == "install" || cmd == "uninstall") {
        if (g_busy.exchange(true)) return;
        std::string parts;
        if (const json::Value* p = m.get("parts"); p && p->type == json::Value::Arr)
            for (const auto& e : p->a) if (e.s == "dlss" || e.s == "fsr") parts += (parts.empty() ? "" : ",") + e.s;
        std::thread(job, m.str("id"), parts, cmd == "install").detach();
    } else if (cmd == "bug") {
        if (g_reporting) return;
        g_reporting = true;
        std::thread(send_bug, m.str("msg"), m.str("mail")).detach();
    } else if (cmd == "savereport") {
        save_report();
    } else if (cmd == "addfolder") {
        add_folder();
    } else if (cmd == "openfolder") {
        // The folder the game's program sits in, in Explorer. Nothing in it is changed.
        std::wstring dir;
        {
            std::lock_guard<std::mutex> hold(g_lock);
            for (const Entry& g : g_games) if (g.game.id == m.str("id")) { dir = g.facts.dir.wstring(); break; }
        }
        if (!dir.empty()) ShellExecuteW(g_hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == "openupdate") {
        // Only the release page the update check found (https://github.com/<this project>/releases/...).
        std::wstring page;
        {
            std::lock_guard<std::mutex> hold(g_update_lock);
            page = g_update_page;
        }
        if (!page.empty()) ShellExecuteW(g_hwnd, L"open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == "notesnever") {
        write_file(g_state / "notes-never", "1");
    } else if (cmd == "win") {
        const std::string a = m.str("a");
        if (a == "min") ShowWindow(g_hwnd, SW_MINIMIZE);
        else if (a == "max") toggle_max();
        else if (a == "close") { note(g_busy ? "close button pressed while a job runs: ignored" : "close button pressed in the window"); if (!g_busy) PostMessageW(g_hwnd, WM_CLOSE, 1, 0); }
        else if (a == "drag") { ReleaseCapture(); SendMessageW(g_hwnd, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, 0); }
    }
}

// ---- the window -----------------------------------------------------------------------------------------------
void fit_webview()
{
    if (!g_controller) return;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    g_controller->put_Bounds(rc);
    // Shrink to fit below the 1440 x 884 design size. The library alone grows in larger windows.
    const double scale = GetDpiForWindow(g_hwnd) / 96.0;
    const double zoom = std::min((rc.right - rc.left) / (kBaseW * scale), (rc.bottom - rc.top) / (kBaseH * scale));
    g_controller->put_ZoomFactor(std::max(0.4, std::min(1.0, zoom)));
}

void start_webview()
{
    const std::wstring user_data = (g_state / "webview").wstring();
    auto* on_env = new Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>(
        IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, [](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(hr) || !env) {
                MessageBoxW(g_hwnd, L"NeuralAlias needs the Microsoft Edge WebView2 Runtime, which was not found on this PC.\n\nInstall it from Microsoft (search for \"WebView2 Runtime\"), then start NeuralAlias again.", L"NeuralAlias", MB_OK | MB_ICONINFORMATION);
                PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
                return S_OK;
            }
            auto* on_controller = new Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>(
                IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, [](HRESULT hr2, ICoreWebView2Controller* controller) -> HRESULT {
                    if (FAILED(hr2) || !controller) { PostMessageW(g_hwnd, WM_CLOSE, 0, 0); return S_OK; }
                    g_controller = controller;
                    g_controller->AddRef();
                    g_controller->get_CoreWebView2(&g_webview);
                    if (!g_webview) { PostMessageW(g_hwnd, WM_CLOSE, 0, 0); return S_OK; }

                    ICoreWebView2Controller2* c2 = nullptr;
                    if (SUCCEEDED(g_controller->QueryInterface(IID_ICoreWebView2Controller2, (void**)&c2)) && c2) {
                        COREWEBVIEW2_COLOR dark{ 255, 12, 17, 16 };
                        c2->put_DefaultBackgroundColor(dark);
                        c2->Release();
                    }
                    ICoreWebView2Settings* settings = nullptr;
                    if (SUCCEEDED(g_webview->get_Settings(&settings)) && settings) {
                        const bool dev = GetEnvironmentVariableW(L"NA_INSTALLER_DEVTOOLS", nullptr, 0) != 0;
                        settings->put_AreDevToolsEnabled(dev ? TRUE : FALSE);
                        settings->put_AreDefaultContextMenusEnabled(dev ? TRUE : FALSE);
                        settings->put_IsStatusBarEnabled(FALSE);
                        settings->put_IsZoomControlEnabled(FALSE);
                        ICoreWebView2Settings3* s3 = nullptr;
                        if (SUCCEEDED(settings->QueryInterface(IID_ICoreWebView2Settings3, (void**)&s3)) && s3) { s3->put_AreBrowserAcceleratorKeysEnabled(dev ? TRUE : FALSE); s3->Release(); }
                        ICoreWebView2Settings9* s9 = nullptr; // lets the page's top bar move the window like a title bar
                        if (SUCCEEDED(settings->QueryInterface(IID_ICoreWebView2Settings9, (void**)&s9)) && s9) { s9->put_IsNonClientRegionSupportEnabled(TRUE); s9->Release(); }
                        settings->Release();
                    }
                    ICoreWebView2_3* w3 = nullptr;
                    if (FAILED(g_webview->QueryInterface(IID_ICoreWebView2_3, (void**)&w3)) || !w3) {
                        MessageBoxW(g_hwnd, L"The Microsoft Edge WebView2 Runtime on this PC is too old. Update it from Microsoft, then start NeuralAlias again.", L"NeuralAlias", MB_OK | MB_ICONINFORMATION);
                        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
                        return S_OK;
                    }
                    w3->SetVirtualHostNameToFolderMapping(kHost, g_web.wstring().c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                    w3->Release();

                    EventRegistrationToken token{};
                    auto* on_msg = new Handler<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*>(
                        IID_ICoreWebView2WebMessageReceivedEventHandler, [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                            PWSTR raw = nullptr;
                            if (args && SUCCEEDED(args->TryGetWebMessageAsString(&raw)) && raw) on_message(narrow(raw));
                            CoTaskMemFree(raw);
                            return S_OK;
                        });
                    g_webview->add_WebMessageReceived(on_msg, &token);
                    on_msg->Release();
                    auto* on_failed = new Handler<ICoreWebView2ProcessFailedEventHandler, ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs*>(
                        IID_ICoreWebView2ProcessFailedEventHandler, [](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                            COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                            if (args) args->get_ProcessFailedKind(&kind);
                            note("the WebView2 page process failed, kind=" + std::to_string((int)kind));
                            return S_OK;
                        });
                    g_webview->add_ProcessFailed(on_failed, &token);
                    on_failed->Release();

                    fit_webview();
                    g_controller->put_IsVisible(TRUE);
                    g_webview->Navigate((std::wstring(L"https://") + kHost + L"/index.html").c_str());
                    return S_OK;
                });
            env->CreateCoreWebView2Controller(g_hwnd, on_controller);
            on_controller->Release();
            return S_OK;
        });
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr, on_env);
    on_env->Release();
    if (FAILED(hr)) {
        MessageBoxW(g_hwnd, L"NeuralAlias needs the Microsoft Edge WebView2 Runtime, which was not found on this PC.\n\nInstall it from Microsoft (search for \"WebView2 Runtime\"), then start NeuralAlias again.", L"NeuralAlias", MB_OK | MB_ICONINFORMATION);
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    }
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_REPORT_DONE:
    case WM_APP_JSON: {
        std::string* text = (std::string*)lp;
        if (g_webview && text) g_webview->PostWebMessageAsJson(widen(*text).c_str());
        delete text;
        if (msg == WM_APP_REPORT_DONE) {
            g_reporting = false;
            if (!IsWindowVisible(hwnd) && !g_busy) DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_SIZE:
        fit_webview();
        return 0;
    case WM_DPICHANGED: {
        const RECT* r = (const RECT*)lp;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: { // maximised: fill the work area, not the task bar
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            MINMAXINFO* info = (MINMAXINFO*)lp;
            info->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            info->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            info->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left;
            info->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top;
        }
        return 0;
    }
    case WM_SETFOCUS:
        if (g_controller) g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_CLOSE:
        if (wp != 1) note("asked to close from outside the window (Alt+F4, the task bar, or another program)");
        if (g_busy) return 0; // an install is never cut off half way
        // Close immediately on screen. Keep the single instance alive until the
        // sender has consumed and cleaned up the draft. Reopening restores it.
        if (g_reporting) { ShowWindow(hwnd, SW_HIDE); return 0; }
        DestroyWindow(hwnd);
        return 0;
    case WM_ENDSESSION:
        if (wp) note("Windows is signing out or shutting down");
        return 0;
    case WM_DESTROY:
        note("window closed");
        if (g_controller) { g_controller->Close(); }
        PostQuitMessage(0);
        return 0;
    case WM_ERASEBKGND: {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        HBRUSH brush = CreateSolidBrush(RGB(12, 17, 16));
        FillRect((HDC)wp, &rc, brush);
        DeleteObject(brush);
        return 1;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void copy_tree(const fs::path& from, const fs::path& to)
{
    std::error_code ec;
    fs::create_directories(to, ec);
    for (auto it = fs::recursive_directory_iterator(from, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::path dst = to / fs::relative(it->path(), from, ec);
        if (it->is_directory(ec)) fs::create_directories(dst, ec);
        else fs::copy_file(it->path(), dst, fs::copy_options::overwrite_existing, ec);
        ec.clear();
    }
}

// The icon as a file that stays where it is: a package folder can be moved or deleted while Windows still holds
// on to the icon path it was given. Rewritten when it differs from this build's own.
std::wstring stable_icon(HINSTANCE instance, const fs::path& state)
{
    HRSRC found = FindResourceW(instance, MAKEINTRESOURCEW(2), MAKEINTRESOURCEW(10)); // RT_RCDATA
    HGLOBAL loaded = found ? LoadResource(instance, found) : nullptr;
    const char* bytes = loaded ? static_cast<const char*>(LockResource(loaded)) : nullptr;
    if (!bytes) return {};
    const std::string data(bytes, SizeofResource(instance, found));
    const fs::path file = state / "NeuralAlias.ico";
    if (read_file(file, 1u << 22) != data) write_file(file, data);
    return read_file(file, 1u << 22) == data ? file.wstring() : std::wstring();
}

void set_taskbar_identity(HWND hwnd, const std::wstring& exe, const std::wstring& icon)
{
    IPropertyStore* properties = nullptr;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&properties)))) return;
    auto set = [&](REFPROPERTYKEY key, const std::wstring& text) {
        PROPVARIANT value{};
        HRESULT hr = InitPropVariantFromString(text.c_str(), &value);
        if (SUCCEEDED(hr)) hr = properties->SetValue(key, value);
        PropVariantClear(&value);
        return hr;
    };
    if (FAILED(set(PKEY_AppUserModel_RelaunchCommand, L"\"" + exe + L"\"")) ||
        FAILED(set(PKEY_AppUserModel_RelaunchDisplayNameResource, L"@" + exe + L",-100")) ||
        FAILED(set(PKEY_AppUserModel_RelaunchIconResource, icon.empty() ? exe + L",-1" : icon + L",0")) ||
        FAILED(set(PKEY_AppUserModel_ID, kAppId)) || FAILED(properties->Commit()))
        note("Windows could not register the installer's taskbar identity");
    properties->Release();
}

bool take_over_package(HANDLE once, const fs::path& self)
{
    HWND other = FindWindowW(kClass, nullptr);
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    wchar_t path[32768];
    DWORD length = ARRAYSIZE(path);
    HANDLE process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
    const bool known = process && QueryFullProcessImageNameW(process, 0, path, &length);
    if (process) CloseHandle(process);
    std::error_code ec;
    if (known && fs::equivalent(self, path, ec)) {
        ShowWindow(other, SW_RESTORE);
        SetForegroundWindow(other);
        return false;
    }
    // Previous releases share this mutex. Their WM_CLOSE handler refuses an active install.
    if (known) {
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW(other, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &ignored);
    }
    DWORD wait = WaitForSingleObject(once, 2000);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) return true;
    MessageBoxW(nullptr, L"Another NeuralAlias installer is open. Let any installation finish, close that window, then open this package again.",
                L"NeuralAlias", MB_OK | MB_ICONINFORMATION);
    return false;
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    wchar_t self[MAX_PATH * 4] = {};
    GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
    HANDLE once = CreateMutexW(nullptr, TRUE, L"NeuralAliasInstallerOneAtATime");
    if (!once) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS && !take_over_package(once, self)) {
        CloseHandle(once);
        return 0;
    }
    SetUnhandledExceptionFilter(on_crash);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    SetCurrentProcessExplicitAppUserModelID(kAppId);
    g_exe_dir = fs::path(self).parent_path();
    g_data = known_folder(FOLDERID_LocalAppData) / "NeuralAlias";
    g_state = g_data / "installer";
    g_web = g_state / "web";
    std::error_code ec;
    fs::create_directories(g_state, ec);
    g_window_log = g_state / "window-log.txt";
    note("started from " + narrow(g_exe_dir.wstring()));
    if (!fs::exists(g_exe_dir / "ui" / "index.html", ec)) {
        MessageBoxW(nullptr, L"The installer's own files are missing (the \"ui\" folder beside NeuralAliasInstaller.exe).\n\nUnpack the whole download into one folder and start it from there.", L"NeuralAlias", MB_OK | MB_ICONINFORMATION);
        return 1;
    }
    copy_tree(g_exe_dir / "ui", g_web);
    load_catalog(read_file(g_exe_dir / "catalog.json"), g_catalog);
    g_build = read_build(read_file(g_exe_dir / "store" / "package.json"));
    read_gpu();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // Icon 1 is app/installer.rc. The small one is asked for at its own size so the title bar and taskbar get the
    // drawing made for that size, not the large one shrunk.
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!wc.hIconSm) wc.hIconSm = wc.hIcon;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    // The window is the size the design was drawn for, scaled for the screen, and smaller only when the screen is.
    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(monitor, &mi);
    UINT dpi_x = 96, dpi_y = 96;
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        typedef HRESULT(WINAPI * GetDpi)(HMONITOR, int, UINT*, UINT*);
        if (const auto get = (GetDpi)(void*)GetProcAddress(shcore, "GetDpiForMonitor")) get(monitor, 0, &dpi_x, &dpi_y);
    }
    const int work_w = mi.rcWork.right - mi.rcWork.left, work_h = mi.rcWork.bottom - mi.rcWork.top;
    double scale = dpi_x / 96.0;
    scale = std::min(scale, std::min((work_w - 40) / (double)kBaseW, (work_h - 40) / (double)kBaseH));
    const int w = (int)(kBaseW * scale), h = (int)(kBaseH * scale);
    g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, kClass, L"NeuralAlias", WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_CLIPCHILDREN,
                             mi.rcWork.left + (work_w - w) / 2, mi.rcWork.top + (work_h - h) / 2, w, h, nullptr, nullptr, instance, nullptr);
    if (!g_hwnd) return 1;
    SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
    set_taskbar_identity(g_hwnd, self, stable_icon(instance, g_state));
    const DWORD round = 2; // rounded corners and the system shadow on a frameless window (Windows 11)
    DwmSetWindowAttribute(g_hwnd, 33, &round, sizeof round);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20, &dark, sizeof dark);
    const MARGINS frame{ 0, 0, 0, 1 };
    DwmExtendFrameIntoClientArea(g_hwnd, &frame);
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);
    start_webview();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    if (once) CloseHandle(once);
    return 0;
}
