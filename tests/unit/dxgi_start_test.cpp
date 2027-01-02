// A program with our dxgi.dll beside it starts, whatever compatibility settings Windows has for it.
// Windows only. The program starts itself once per setting, as Windows starts a game, and asks for a DXGI factory.
// "Disable fullscreen optimizations" (and Windows' own list of old games) makes Windows call dxgi.dll before the program
// runs; what failed that early once failed for good, and the game ended with "CreateDXGIFactory failed ... 0x8007007F".
#include "test_support.hpp"
#include <windows.h>
#include <dxgi.h>
#include <cwchar>

namespace {
constexpr int kNotOurs = 101, kNoSystemFile = 102;

int Game()
{
    wchar_t mine[MAX_PATH]{}, loaded[MAX_PATH]{};
    GetModuleFileNameW(nullptr, mine, MAX_PATH);
    *(std::wcsrchr(mine, L'\\') + 1) = 0;
    if (!GetModuleFileNameW(GetModuleHandleW(L"dxgi.dll"), loaded, MAX_PATH) || _wcsnicmp(mine, loaded, std::wcslen(mine)) != 0) return kNotOurs;
    void* factory = nullptr;
    const HRESULT hr = CreateDXGIFactory(__uuidof(IDXGIFactory), &factory);
    if (FAILED(hr)) return static_cast<int>(hr);
    static_cast<IUnknown*>(factory)->Release();
    wchar_t system[MAX_PATH + 16]{};
    GetSystemDirectoryW(system, MAX_PATH);
    wcscat_s(system, L"\\dxgi.dll");
    return GetModuleHandleW(system) ? 0 : kNoSystemFile;
}

int Start(const wchar_t* setting)
{
    wchar_t exe[MAX_PATH]{}, line[] = L"game --game";
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SetEnvironmentVariableW(L"__COMPAT_LAYER", setting);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    SetEnvironmentVariableW(L"__COMPAT_LAYER", nullptr);
    CHECK(ok);
    DWORD code = STILL_ACTIVE;
    if (WaitForSingleObject(pi.hProcess, 20000) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::printf("  %ls: 0x%08lx\n", setting ? setting : L"no setting", code);
    return static_cast<int>(code);
}
} // namespace

int main(int argc, char**)
{
    if (argc > 1) return Game();
    return test::run({
        {"without a compatibility setting", [] { CHECK(Start(nullptr) == 0); }},
        {"fullscreen optimizations disabled", [] { CHECK(Start(L"DISABLEDXMAXIMIZEDWINDOWEDMODE") == 0); }},
        {"the same with the game's own scaling", [] { CHECK(Start(L"HIGHDPIAWARE DISABLEDXMAXIMIZEDWINDOWEDMODE") == 0); }},
    });
}
