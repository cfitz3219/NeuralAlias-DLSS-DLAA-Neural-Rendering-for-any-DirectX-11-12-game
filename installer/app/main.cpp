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
#include <propkey.h>
#include <propvarutil.h>

#include "WebView2.h"

#include "json.hpp"
#include "library.hpp"
#include "pe.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
struct Entry {
    LauncherGame game;
    Facts facts;
    std::string cover_url;
};

HWND g_hwnd = nullptr;
ICoreWebView2Controller* g_controller = nullptr;
ICoreWebView2* g_webview = nullptr;
fs::path g_exe_dir, g_data, g_state, g_web;
Catalog g_catalog;
Build g_build;
std::mutex g_lock;
std::vector<Entry> g_games;
std::atomic<bool> g_busy{ false }, g_scanning{ false };
std::string g_gpu_json = "{\"dlss\":[1,1,1],\"fsr\":[1,1]}", g_gpu_text;

void post(std::string json)
{
    if (!g_hwnd) return;
    auto* heap = new std::string(std::move(json));
    if (!PostMessageW(g_hwnd, WM_APP_JSON, 0, (LPARAM)heap)) delete heap;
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

void find_steam(Found& out)
{
    std::wstring root = reg_string(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (root.empty()) root = reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", KEY_WOW64_32KEY);
    if (root.empty()) return;
    std::replace(root.begin(), root.end(), L'/', L'\\');
    const fs::path steam(root);
    std::vector<fs::path> libraries{ steam };
    for (const fs::path& p : steam_library_folders(read_file(steam / "steamapps" / "libraryfolders.vdf"))) libraries.push_back(p);
    std::vector<std::wstring> seen;
    std::error_code ec;
    for (const fs::path& lib : libraries) {
        std::wstring key = lib.wstring();
        for (wchar_t& c : key) c = (wchar_t)towlower(c);
        while (!key.empty() && key.back() == L'\\') key.pop_back();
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
void find_epic(Found& out)
{
    const fs::path dir = known_folder(FOLDERID_ProgramData) / "Epic" / "EpicGamesLauncher" / "Data" / "Manifests";
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
        if (e.path().extension() != L".item") continue;
        json::Value v;
        if (!json::parse(read_file(e.path(), 1u << 20), v)) continue;
        const std::string name = v.str("DisplayName"), where = v.str("InstallLocation"), app = v.str("AppName");
        if (name.empty() || where.empty() || v.boolean("bIsIncompleteInstall")) continue;
        LauncherGame g;
        g.id = "epic:" + (app.empty() ? name : app);
        g.name = name;
        g.root = fs::path(widen(where));
        g.exe_hint = v.str("LaunchExecutable");
        out.push_back(std::move(g));
    }
}
void find_gog(Found& out)
{
    const wchar_t* base = L"SOFTWARE\\GOG.com\\Games";
    for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, base, KEY_WOW64_32KEY)) {
        const std::wstring key = std::wstring(base) + L"\\" + id;
        const std::wstring name = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"gameName", KEY_WOW64_32KEY);
        const std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"path", KEY_WOW64_32KEY);
        if (name.empty() || where.empty() || !reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"dependsOn", KEY_WOW64_32KEY).empty()) continue;
        LauncherGame g;
        g.id = "gog:" + narrow(id);
        g.name = narrow(name);
        g.root = where;
        g.exe_hint = narrow(reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"exeFile", KEY_WOW64_32KEY));
        out.push_back(std::move(g));
    }
}
void find_ea(Found& out)
{
    for (const wchar_t* base : { L"SOFTWARE\\EA Games", L"SOFTWARE\\Electronic Arts" }) {
        for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, base, KEY_WOW64_32KEY)) {
            const std::wstring key = std::wstring(base) + L"\\" + id;
            const std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"Install Dir", KEY_WOW64_32KEY);
            if (where.empty()) continue;
            std::wstring name = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"DisplayName", KEY_WOW64_32KEY);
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
    for (const std::wstring& id : reg_subkeys(HKEY_LOCAL_MACHINE, base, KEY_WOW64_32KEY)) {
        const std::wstring key = std::wstring(base) + L"\\" + id;
        std::wstring where = reg_string(HKEY_LOCAL_MACHINE, key.c_str(), L"InstallDir", KEY_WOW64_32KEY);
        if (where.empty()) continue;
        std::replace(where.begin(), where.end(), L'/', L'\\');
        while (!where.empty() && where.back() == L'\\') where.pop_back();
        LauncherGame g;
        g.id = "ubisoft:" + narrow(id);
        g.root = where;
        g.name = narrow(g.root.filename().wstring());
        out.push_back(std::move(g));
    }
}
void find_xbox(Found& out)
{
    wchar_t drives[512] = {};
    GetLogicalDriveStringsW(511, drives);
    std::error_code ec;
    for (const wchar_t* d = drives; *d; d += wcslen(d) + 1) {
        if (GetDriveTypeW(d) != DRIVE_FIXED) continue;
        const fs::path root = fs::path(d) / "XboxGames";
        for (const auto& e : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
            if (!e.is_directory(ec) || !fs::is_directory(e.path() / "Content", ec)) continue;
            LauncherGame g;
            g.id = "xbox:" + narrow(e.path().filename().wstring());
            g.name = narrow(e.path().filename().wstring());
            g.root = e.path() / "Content";
            g.xbox = true;
            out.push_back(std::move(g));
        }
    }
}
void find_added_folders(Found& out)
{
    const std::string text = read_file(g_state / "folders.txt", 1u << 20);
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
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

void scan()
{
    if (g_scanning.exchange(true)) return;
    struct Source { const char* name; void (*find)(Found&); };
    const Source sources[] = { { "Steam", find_steam }, { "Epic Games", find_epic }, { "GOG", find_gog }, { "EA app", find_ea }, { "Ubisoft Connect", find_ubisoft }, { "Xbox app", find_xbox } };
    std::vector<Entry> all;
    std::vector<std::wstring> dirs;
    const auto add = [&](Found& found) {
        int count = 0;
        for (LauncherGame& g : found) {
            Entry e;
            e.facts = inspect(g, g_catalog);
            if (!e.facts.found) continue;
            std::wstring key = e.facts.dir.wstring();
            for (wchar_t& c : key) c = (wchar_t)towlower(c);
            if (std::find(dirs.begin(), dirs.end(), key) != dirs.end()) continue; // the same game known to two launchers
            dirs.push_back(std::move(key));
            e.cover_url = place_cover(g);
            e.game = std::move(g);
            all.push_back(std::move(e));
            ++count;
        }
        return count;
    };
    for (const Source& s : sources) {
        post(std::string("{\"ev\":\"scan\",\"launcher\":") + json::quote(s.name) + ",\"state\":\"now\"}");
        Found found;
        try { s.find(found); } catch (...) { }
        int count = 0;
        try { count = add(found); } catch (...) { }
        post(std::string("{\"ev\":\"scan\",\"launcher\":") + json::quote(s.name) + ",\"state\":\"done\",\"count\":" + std::to_string(count) + "}");
    }
    Found extra;
    find_added_folders(extra);
    try { add(extra); } catch (...) { }

    std::string list = "[";
    for (size_t i = 0; i < all.size(); ++i) list += (i ? "," : "") + entry_json(all[i]);
    list += "]";
    {
        std::lock_guard<std::mutex> hold(g_lock);
        g_games = std::move(all);
    }
    write_file(g_state / "library.json", list);
    post("{\"ev\":\"library\",\"games\":" + list + "}");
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
    if (h == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_ACCESS_DENIED;
    CloseHandle(h);
    return true;
}

void job(std::string id, std::string parts, bool install)
{
    Entry e;
    bool have = false;
    for (int waited = 0; g_scanning && waited < 600; ++waited) Sleep(100); // the library is being read: wait for the real state
    {
        std::lock_guard<std::mutex> hold(g_lock);
        for (const Entry& g : g_games) if (g.game.id == id) { e = g; have = true; break; }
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
    }
    const std::string game = fresh.facts.found ? ",\"game\":" + entry_json(fresh) : "";
    if (parsed && v.boolean("ok"))
        post("{\"ev\":\"done\",\"id\":" + qid + ",\"ok\":true" + game + "}");
    else
        post("{\"ev\":\"done\",\"id\":" + qid + ",\"ok\":false,\"why\":" + json::quote(parsed ? v.str("why", "The step could not finish.") : "The install step stopped without an answer.") +
             ",\"todo\":" + json::quote(parsed ? v.str("todo") : "Nothing was left half done. Use Save a report.") + game + "}");
    g_busy = false;
}

fs::path reports_folder()
{
    const auto docs = known_folder(FOLDERID_Documents);
    return docs.empty() ? fs::path{} : docs / L"NeuralAlias Reports";
}

bool report_id(const std::string& id)
{
    return id.size() == 11 && id.compare(0, 3, "NA-") == 0 &&
           id.find_first_not_of("0123456789ABCDEF", 3) == std::string::npos;
}

void prepare_bug(std::string message)
{
    const auto folder = reports_folder();
    const auto prefix = "report-" + std::to_string(GetCurrentProcessId()) + "-";
    const auto words = g_state / (prefix + "words.txt"), result = g_state / (prefix + "result.json");
    std::error_code ec;
    fs::remove(result, ec);
    json::Value v;
    bool saved = false;
    if (!ec && !folder.empty() && !message.empty() && message.size() <= 16000) {
        write_file(words, message);
        if (read_file(words, 16000) == message) {
            const std::wstring args = L"-MessageFile " + arg(words.wstring()) + L" -OutputDir " + arg(folder.wstring()) +
                L" -ResultFile " + arg(result.wstring()) + L" -Build " + arg(widen(g_build.hash)) +
                L" -Gpu " + arg(widen(g_gpu_text)) + L" -DataRoot " + arg(g_data.wstring());
            const Run run = run_script(g_exe_dir / "engine" / "na-bug-report.ps1", args, false, nullptr);
            saved = run.started && json::parse(read_file(result, 1u << 16), v) && run.code == 0 &&
                v.boolean("ok") && report_id(v.str("id")) && fs::is_regular_file(folder / (v.str("id") + ".zip"), ec);
        }
    }
    fs::remove(words, ec);
    fs::remove(result, ec);
    g_busy = false;
    if (!saved) {
        const auto why = v.str("why");
        post("{\"ev\":\"bugdone\",\"ok\":false,\"why\":" + json::quote(why.empty() ?
             "Could not save the report. Check write access to Documents and try again." : why) + "}");
        return;
    }
    auto count = [&](const char* name) {
        const auto* value = v.get(name);
        return std::to_string(value && value->type == json::Value::Num && value->n >= 0 && value->n <= 1000000 ?
                              static_cast<int>(value->n) : 0);
    };
    post("{\"ev\":\"bugdone\",\"ok\":true,\"id\":" + json::quote(v.str("id")) +
         ",\"summary\":" + json::quote(v.str("summary")) + ",\"logs\":" + count("logs") +
         ",\"shortened\":" + count("shortened") + ",\"skipped\":" + count("skipped") + "}");
}

bool show_bug(const std::string& id)
{
    const auto dir = reports_folder();
    if (dir.empty() || !report_id(id)) return false;
    const auto file = dir / (id + ".zip");
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return false;
    const auto args = L"/select," + arg(file.wstring());
    return reinterpret_cast<INT_PTR>(ShellExecuteW(g_hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL)) > 32;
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

void add_folder()
{
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void**)&dialog)) || !dialog) return;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(L"Choose the game's folder");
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
    std::string text = read_file(g_state / "folders.txt", 1u << 20);
    const std::string line = narrow(chosen);
    if (text.find(line) == std::string::npos) write_file(g_state / "folders.txt", text + line + "\r\n");
    std::thread(scan).detach();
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
        // What the last scan found shows at once; the fresh scan then replaces it quietly.
        const std::string cached = read_file(g_state / "library.json");
        json::Value check;
        if (!cached.empty() && json::parse(cached, check) && check.type == json::Value::Arr && !check.a.empty()) post("{\"ev\":\"library\",\"games\":" + cached + "}");
        std::thread(scan).detach();
    } else if (cmd == "sync") {
        if (!g_busy) std::thread(scan).detach();
    } else if (cmd == "install" || cmd == "uninstall") {
        if (g_busy.exchange(true)) return;
        std::string parts;
        if (const json::Value* p = m.get("parts"); p && p->type == json::Value::Arr)
            for (const auto& e : p->a) if (e.s == "dlss" || e.s == "fsr") parts += (parts.empty() ? "" : ",") + e.s;
        std::thread(job, m.str("id"), parts, cmd == "install").detach();
    } else if (cmd == "bug") {
        if (g_busy.exchange(true))
            post("{\"ev\":\"bugdone\",\"ok\":false,\"why\":\"Wait for the current operation to finish and try again.\"}");
        else
            std::thread(prepare_bug, m.str("msg")).detach();
    } else if (cmd == "showbug") {
        if (!show_bug(m.str("id"))) post("{\"ev\":\"bugmissing\"}");
    } else if (cmd == "bugissue") {
        // Never put player text or diagnostic data into a URL.
        const auto url = L"https://github.com/cfitz3219/NeuralAlias-DLSS-DLAA-Neural-Rendering-for-any-DirectX-11-12-game/issues/new";
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
            post("{\"ev\":\"issueerror\"}");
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
    // The page is drawn for a 1440 x 884 window. A smaller or larger window scales the whole page, never crops it.
    const double scale = GetDpiForWindow(g_hwnd) / 96.0;
    const double zoom = std::min((rc.right - rc.left) / (kBaseW * scale), (rc.bottom - rc.top) / (kBaseH * scale));
    g_controller->put_ZoomFactor(std::max(0.4, std::min(2.5, zoom)));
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
    case WM_APP_JSON: {
        std::string* text = (std::string*)lp;
        if (g_webview && text) g_webview->PostWebMessageAsJson(widen(*text).c_str());
        delete text;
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
