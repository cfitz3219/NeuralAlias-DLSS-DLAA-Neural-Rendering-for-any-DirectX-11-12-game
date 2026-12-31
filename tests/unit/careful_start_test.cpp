// After a crash or a freeze NeuralAlias starts switched off, and the player's choices come back when it is switched on.
// Windows only: runs the program's own session files, in a folder of their own that goes away afterwards.
#include "test_support.hpp"
#include "host_dx12/settings.hpp"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <string>
using namespace na::settings;
namespace fs = std::filesystem;

namespace {
fs::path Marker(const char* pid) { return fs::path(std::wstring(UserIniPath()) + L".session." + fs::path(pid).wstring()); }
void LeftBehind(const char* pid, const char* why) { std::ofstream(Marker(pid), std::ios::binary) << "primary=1\n" << why << "\n"; }
unsigned Markers()
{
    unsigned n = 0;
    for (const auto& e : fs::directory_iterator(fs::path(UserIniPath()).parent_path())) n += e.path().filename().wstring().find(L".session") != std::wstring::npos;
    return n;
}
UINT Saved(const wchar_t* section, const wchar_t* key)
{
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, UserIniPath());
    return GetPrivateProfileIntW(section, key, 999, UserIniPath());
}
// The start of a game, as far as the settings are concerned. Everything is on in the file.
void StartGame()
{
    std::ofstream(UserIniPath(), std::ios::binary) << "[dlss]\r\nenabled=1\r\n[nr]\r\nenabled=1\r\nintensity=80\r\nscale=3\r\n[motion]\r\nenabled=1\r\n[latency]\r\nreflex=1\r\n"
                                                      "[j2]\r\nmip_bias=-1.0\r\nsharpen_v2=60\r\nsee_through=1\r\n[fg]\r\nenabled=1\r\nmultiplier=2\r\n";
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, UserIniPath());
    Load();
    CHECK(Get().enabled == 1 && Get().nr_enabled == 1 && Get().fg_enabled == 1);
    CHECK(BeginRendererSession(true));
}
bool AllOff() { const Settings& s = Get(); return !s.enabled && !s.nr_enabled && !s.fg_enabled && !s.reflex_mode && s.j2_mip_bias_x100 == 0; }
} // namespace

int main()
{
    const std::wstring scope = L"unit-test-careful-" + std::to_wstring(GetCurrentProcessId());
    const fs::path defaults = fs::temp_directory_path() / (scope + L".ini");
    std::ofstream(defaults, std::ios::binary) << "[settings]\r\nscope=" << fs::path(scope).string() << "\r\n";
    SetIniPath(defaults.c_str());
    const fs::path folder = fs::path(UserIniPath()).parent_path();
    if (folder.filename() != scope) { std::printf("FAIL the test would touch the player's own settings\n"); return 1; }
    for (const auto& e : fs::directory_iterator(folder)) fs::remove(e.path()); // a run that was cut short, same number
    DeferForRenderer(nullptr); // as in a game: the session begins once the game draws

    const int failed = test::run({
        {"a game that closed normally starts as the player left it", [] {
            StartGame();
            CHECK(!SafeStart() && !AllOff() && Markers() == 1);
            EndSession(0);
            CHECK(Markers() == 0);
            StartGame();
            CHECK(!SafeStart() && Get().enabled == 1 && Get().nr_enabled == 1);
            EndSession(0);
        }},
        {"after a crash, a freeze or a sudden end everything is off, and it says why", [] {
            for (const char* why : {"crash", "freeze", "unclean"}) {
                LeftBehind("4242", why);
                StartGame();
                CHECK(SafeStart() && AllOff() && std::string(SafeStartReason()) == why);
                CHECK(Markers() == 1); // only this session's own: the next start is normal again
                EndSession(0);
                StartGame();
                CHECK(!SafeStart() && Get().enabled == 1);
                EndSession(0);
            }
        }},
        {"a game that ends without a goodbye and without a fault starts as the player left it", [] {
            SetPreviousSessionCrashed(false);
            LeftBehind("4242", "unclean");
            StartGame();
            CHECK(!SafeStart() && Get().enabled == 1 && Markers() == 1);
            EndSession(0);
            LeftBehind("4242", "unclean"); // written before Windows started: the PC went down with it
            HANDLE f = CreateFileW(Marker("4242").c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            const FILETIME old{0, 0x01d00000};
            CHECK(SetFileTime(f, nullptr, nullptr, &old));
            CloseHandle(f);
            StartGame();
            CHECK(SafeStart() && AllOff());
            EndSession(0);
            LeftBehind("4242", "freeze");
            StartGame();
            CHECK(SafeStart());
            EndSession(0);
            SetPreviousSessionCrashed(true);
        }},
        {"being switched off that way is never saved as the player's choice", [] {
            LeftBehind("4242", "crash");
            StartGame();
            Get().j2_sharpness.store(33); // the player changes something else, which saves the file
            CHECK(SaveFromWorker());
            CHECK(Saved(L"j2", L"sharpen_v3") == 33);
            CHECK(Saved(L"dlss", L"enabled") == 1 && Saved(L"nr", L"enabled") == 1 && Saved(L"fg", L"enabled") == 1);
            CHECK(Saved(L"latency", L"reflex") == 1 && Saved(L"nr", L"intensity") == 80);
            Get().enabled.store(1); // back on by hand, and then off by hand: that one is a choice
            CHECK(SaveFromWorker() && Saved(L"dlss", L"enabled") == 1);
            Get().enabled.store(0);
            CHECK(SaveFromWorker() && Saved(L"dlss", L"enabled") == 0);
            EndSession(0);
        }},
        {"an end with an error, or a failure noticed while playing, counts for the next start", [] {
            StartGame();
            EndSession(3);
            StartGame();
            CHECK(SafeStart() && AllOff());
            MarkSessionFailed("freeze");
            EndSession(0);
            StartGame();
            CHECK(SafeStart() && std::string(SafeStartReason()) == "freeze");
            EndSession(0);
        }},
        {"a long pause is no freeze once the game goes on or closes; a game that never came back is one", [] {
            SetPreviousSessionCrashed(false);
            StartGame();
            MarkSessionStalled(true); // loading
            FlushSessionFailure();
            MarkSessionStalled(false);
            FlushSessionFailure();
            { std::ifstream f(Marker(std::to_string(GetCurrentProcessId()).c_str())); std::string all((std::istreambuf_iterator<char>(f)), {}); CHECK(all.find("freeze") == std::string::npos); }
            MarkSessionStalled(true); // closing takes long too
            FlushSessionFailure();
            { std::ifstream f(Marker(std::to_string(GetCurrentProcessId()).c_str())); std::string all((std::istreambuf_iterator<char>(f)), {}); CHECK(all.find("freeze") != std::string::npos); }
            EndSession(0);
            CHECK(Markers() == 0);
            StartGame();
            CHECK(!SafeStart() && Get().enabled == 1 && Get().fg_enabled == 1);
            MarkSessionFailed("crash");
            MarkSessionStalled(false); // never takes a crash back
            EndSession(0);
            StartGame();
            CHECK(SafeStart() && std::string(SafeStartReason()) == "crash");
            EndSession(0);
            SetPreviousSessionCrashed(true);
        }},
        {"a second game that is still running is not taken for a crash", [] {
            HANDLE other = CreateFileW(Marker("777").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
            CHECK(other != INVALID_HANDLE_VALUE);
            DWORD n = 0;
            WriteFile(other, "primary=1\n", 10, &n, nullptr);
            Load();
            CHECK(!BeginRendererSession(true)); // the first game keeps the settings file
            CHECK(!SafeStart() && !SaveFromWorker());
            EndSession(0);
            CloseHandle(other);
            DeleteFileW(Marker("777").c_str());
        }},
    });
    std::error_code ignored;
    for (const auto& e : fs::directory_iterator(folder, ignored)) fs::remove(e.path(), ignored);
    fs::remove(folder, ignored);
    fs::remove(defaults, ignored);
    return failed;
}
