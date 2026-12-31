// Vulkan host layer.
//
// How a frame flows:
//  1. Recording (any thread, per command buffer): every draw, depth clear and
//     read of an image is turned into a frame-model Event and kept with its
//     command buffer, with the camera candidates bound for that draw (vertex
//     uniform buffers and push constants). A "read" is what Vulkan makes the
//     game say before it reads a colour attachment: a barrier that makes
//     colour-attachment writes visible to reads, a render pass that ends with
//     the image in a read layout, or a copy/blit/resolve from it.
//  2. When a read of the selected scene colour carries the tag the model
//     learned last frame (its place in its command buffer), DLSS is recorded
//     right there, before the game's own command: copy the colour out, build
//     camera motion from depth, DLSS (or the copy test), write the result back,
//     restore the layouts and the game's compute bindings.
//  3. vkQueueSubmit: the submitted command buffers' events are replayed into
//     the model in GPU order (like DX11 command lists). The camera's bytes are
//     read from the game's mapped memory then, jitter (optional) is written
//     into them before the GPU can see them, and the DLSS slot's camera motion
//     matrix is filled in.
//  4. vkQueuePresentKHR: the frame ends; the model re-learns selection, camera
//     candidates and the DLSS point.
#include "host_vk/vk_layer.hpp"

// Vulkan structs are filled the usual way, `T x{VK_STRUCTURE_TYPE_...}`, which
// value-initialises the rest; GCC would warn about every one of them.
#if !defined(_MSC_VER)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

#include "host_vk/frame_record.hpp"
#include "core/temporal_jitter.hpp"
#include "core/fold_shading.hpp"
#include "host_dx12/native11/sampler_policy.hpp"
#include "host_dx12/native11/viewport_jitter.hpp"
#include "host_dx12/native11/camera_pick.hpp"
#include "host_dx12/native11/frame_model.hpp"
#include "host_dx12/overlay/glass/glass_model.hpp"
#include "host_vk/menu/vk_menu.hpp"
#include "host_vk/vk_capture_writer.hpp"
#include "host_vk/vk_model_policy.hpp"
#include "host_vk/vk_dlss.hpp"
#include "providers/camera/camera_tracker.hpp"

#include <chrono>
#include <cstdint>
#include <ctime>
#include "host_vk/shaders/camera_motion_spv.h"
#include "host_vk/shaders/copy_test_spv.h"
#include "host_vk/shaders/fold_spv.h"
#include "host_vk/shaders/sharpen_spv.h"
#include "host_dx12/settings.hpp" // the sharpening slider's strength mapping, shared with DX11/DX12

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <type_traits>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#include <share.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

using na::native11::CameraPick;
using na::native11::Event;
using na::native11::FrameModel;
using na::native11::Id;
using na::native11::Kind;
using na::native11::ResourceInfo;
using na::native11::Selection;

namespace {

// ================================================================ platform bits
std::string Env(const char* name)
{
#if defined(_WIN32)
    char buf[1024] = {};
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n && n < sizeof(buf) ? std::string(buf, n) : std::string();
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

uint32_t Pid()
{
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return static_cast<uint32_t>(getpid());
#endif
}

std::filesystem::path ExeDir()
{
#if defined(_WIN32)
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

std::filesystem::path ModuleDir()
{
#if defined(_WIN32)
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModuleDir), &m);
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(m, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&ModuleDir), &info) && info.dli_fname) return std::filesystem::path(info.dli_fname).parent_path();
    return {};
#endif
}

std::filesystem::path StateDir()
{
#if defined(_WIN32)
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n && n < MAX_PATH) return std::filesystem::path(buf) / L"NeuralAlias" / L"vulkan";
    return std::filesystem::temp_directory_path() / "NeuralAlias" / "vulkan";
#else
    if (const std::string x = Env("XDG_STATE_HOME"); !x.empty()) return std::filesystem::path(x) / "NeuralAlias" / "vulkan";
    if (const std::string h = Env("HOME"); !h.empty()) return std::filesystem::path(h) / ".local" / "state" / "NeuralAlias" / "vulkan";
    return std::filesystem::temp_directory_path() / "NeuralAlias" / "vulkan";
#endif
}

// ================================================================ config
struct Config {
    bool enabled = false;
    bool jitter = false;        // inject sub-pixel camera jitter (and mip bias)
    float mip_bias = -1.f;      // DLAA baseline for automatic mip bias, or zero to keep the game's samplers
    uint32_t jitter_phases = 16; // DLAA: a 16-sample cycle
    uint32_t preset = 255;      // Automatic uses the qualified K preset.
    uint32_t copy_test = 0;     // 1: copy instead of DLSS; tests: 2 swaps red and blue, 3 shows the motion vectors
    bool fold_without_rate = false; // tests only: the shaders method runs on a driver that cannot shade in blocks (nothing is saved)
    std::filesystem::path log_path;
    std::filesystem::path ini_path;
};

std::string Trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

std::filesystem::path ExePath();
Config LoadConfig()
{
    Config c;
    if (const std::string e = Env("NEURALALIAS_VK_INI"); !e.empty()) c.ini_path = std::filesystem::u8path(e);
    else {
        c.ini_path = ExePath();
        c.ini_path += ".NeuralAliasVulkan.ini";
        std::error_code ec;
        if (!std::filesystem::exists(c.ini_path, ec)) c.ini_path = ExeDir() / "NeuralAliasHost.ini"; // previous Vulkan packages
    }
    std::ifstream in(c.ini_path);
    if (!in) return c;
    std::string line, section;
    while (std::getline(in, line)) {
        if (const size_t sc = line.find(';'); sc != std::string::npos) line.resize(sc);
        line = Trim(line);
        if (line.empty()) continue;
        if (line.front() == '[') {
            section = Trim(line.substr(1, line.find(']') - 1));
            for (char& ch : section) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            continue;
        }
        if (section != "vulkan") continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = Trim(line.substr(0, eq)), v = Trim(line.substr(eq + 1));
        const auto num = [&](double def) { char* end = nullptr; const double d = std::strtod(v.c_str(), &end); return end != v.c_str() && std::isfinite(d) && !*end ? d : def; };
        if (k == "enabled") c.enabled = num(0) != 0;
        else if (k == "jitter") c.jitter = num(0) != 0;
        else if (k == "mip_bias") c.mip_bias = static_cast<float>(std::clamp(num(-1), -3.0, 0.0));
        else if (k == "jitter_phases") c.jitter_phases = static_cast<uint32_t>(std::clamp(num(16), 2.0, 64.0));
        else if (k == "preset") { const double m = num(255); c.preset = m >= 10 && m <= 13 ? static_cast<uint32_t>(m) : 255u; }
        else if (k == "copy_test") c.copy_test = static_cast<uint32_t>(std::clamp(num(0), 0.0, 4.0));
        else if (k == "fold_without_rate") c.fold_without_rate = num(0) != 0;
        else if (k == "log" && !v.empty()) c.log_path = std::filesystem::u8path(v);
    }
    return c;
}

Config g_cfg;
std::once_flag g_cfg_once;
const Config& Cfg()
{
    std::call_once(g_cfg_once, [] { g_cfg = LoadConfig(); });
    return g_cfg;
}

// ================================================================ log
std::mutex g_log_mu;
FILE* g_log = nullptr;
std::string g_log_path_utf8;

void OpenLog()
{
    std::lock_guard<std::mutex> l(g_log_mu);
    if (g_log) return;
    std::filesystem::path p = Cfg().log_path;
    if (p.empty()) p = StateDir() / ("NeuralAliasVulkan-" + std::to_string(Pid()) + ".log");
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
#if defined(_WIN32)
    g_log = _wfsopen(p.wstring().c_str(), L"w", _SH_DENYWR); // readable while the game runs
#else
    g_log = std::fopen(p.string().c_str(), "w");
#endif
    g_log_path_utf8 = p.u8string();
}

void Log(const char* fmt, ...)
{
    std::lock_guard<std::mutex> l(g_log_mu);
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(g_log, fmt, ap);
    va_end(ap);
    std::fputc('\n', g_log);
    std::fflush(g_log);
}

// ================================================================ the person's choices
// What the Home menu changes. Every one is read where it is used, every frame: no restart for any
// of them. They are kept per game program in a small file of the layer's own (never the ini the
// installer wrote), and read back when the game starts.
std::atomic<bool> g_user_on{true};       // the menu's power switch. Live; not kept between runs.
std::atomic<int> g_paper_white{200}; // shared Glass setting, Vulkan-local persistence
std::atomic<uint32_t> g_sharpness{67};   // NeuralAlias Sharpening, 0..100. 67 is the DX11/DX12 default.
std::atomic<uint32_t> g_dlss_model{255}; // 255 Automatic, 11 K, 10 J. Older L/M choices are normalized on load.
std::atomic<uint32_t> g_sharpen_stock{0}; // the Debug menu's AMD RCAS in place of NeuralAlias Sharpening. Live; not kept between runs.
std::atomic<uint32_t> g_jitter_r2{1};    // jitter pattern: 1 R2 (default, as DX), 0 Halton
std::atomic<int> g_reflex{1};            // NVIDIA Reflex: 0 Off, 1 On (default, as DX), 2 On + Boost
std::atomic<int> g_lod_total_x100{0};    // LOD Bias in force, as a total, in hundredths below zero (158 = -1.58)
std::atomic<int> g_lod_pick_x100{0};     // a total picked by hand in the menu; 0: it sets itself from the level (as DX)
std::atomic<uint64_t> g_lod_gen{0};      // moves whenever the total in force changes
// The level asked for in the menu and the level on the screen, numbered as on DX (settings.hpp
// j2_fold_mode): 0 DLAA, 1 Quality, 2 Performance, 3 Balanced. Live; kept per game. The menu offers
// DLAA, Quality and Performance only (owner's decision, 2026-12-09), and a Balanced kept by an earlier
// build is read as Quality (LoadChoices), so 3 is never the level asked for any more.
std::atomic<uint32_t> g_level{0}, g_level_planned{0}, g_level_accepted{0};
// How the level on the screen is made: 0 full size (DLAA), 1 the world drawn small, 2 the shaders.
std::atomic<uint32_t> g_method_shown{0};
// The shaders method (core/fold_shading.hpp) for the frame being drawn: 0 off, 1 Quality (2x1 blocks), 2 Performance (2x2).
// Published with the frame's jitter sample; the scene's draws are shaded in these blocks and DLSS is given one pixel of each.
std::atomic<uint32_t> g_fold_pub{0};
std::atomic<uint64_t> g_fold_draws{0}, g_fold_rate_sets{0};
std::atomic<int> g_level_word{0}; // the menu's word beside the level: 0 nothing, 1 Preparing, 2 Upscaled, 3 Upscaled Shaders, 4 it cannot be done here
// Jitter the DX way (native11/viewport_jitter.hpp): the frame's sample moves the game's viewports on
// draws into the scene depth with the depth test on, and DLSS is told exactly that value. Nothing
// is written into the game's camera. Published at each present for the frame recorded next; read
// on whichever thread records the scene.
std::atomic<bool> g_vpj_on{false};
std::atomic<uint64_t> g_vpj_sample{0};             // both float axes as one value: render pixels, +x right, +y down
std::atomic<uint64_t> g_vpj_frame{0};              // the frame being recorded
std::atomic<uint64_t> g_vpj_applied_frame{~0ull};  // the last frame some scene draw carried the sample
std::atomic<uint64_t> g_vpj_draws{0}, g_vpj_still{0}, g_vpj_sets{0}, g_vpj_restores{0};
constexpr uint32_t kRestartRamp = 8; // DX: [j2] restart_ramp (core/temporal_jitter.hpp RestartJitterScale)
inline uint64_t PackSample(float x, float y)
{
    const float v[2] = {x, y};
    uint64_t u = 0;
    std::memcpy(&u, v, sizeof u);
    return u;
}
inline void UnpackSample(uint64_t u, float* x, float* y)
{
    float v[2];
    std::memcpy(v, &u, sizeof u);
    *x = v[0];
    *y = v[1];
}
constexpr float LevelScale(uint32_t level) { return level == 1 ? 0.66666667f : level == 3 ? 0.58f : level == 2 ? 0.5f : 1.f; }
constexpr const char* LevelName(uint32_t level) { return level == 1 ? "Quality" : level == 3 ? "Balanced" : level == 2 ? "Performance" : "DLAA"; }
// LOD Bias sets itself from the level on screen (DLAA -1, Quality -1.58, Balanced -2, Performance
// -2.25: settings.hpp LevelLodBiasX100) until a number is picked in the menu; a new level takes it back.
void LodRefresh(bool settle = false);

// Vulkan deliberately differs from DX for L and M. See VULKAN-PR255-AUDIT.md.
uint32_t DlssPresetNow()
{
    const uint32_t m = g_dlss_model.load(std::memory_order_relaxed);
    return na::vk::EffectiveModel(m);
}
// `settle` (once per shown picture): a new total takes force once it has held for 8 pictures, so a
// slider being dragged does not remake the game's samplers at every step.
void LodRefresh(bool settle)
{
    const int pick = g_lod_pick_x100.load(std::memory_order_relaxed);
    const int level_total = -na::settings::LevelLodBiasX100(g_level_accepted.load(std::memory_order_relaxed));
    const int baseline = static_cast<int>(std::lround(-100.f * Cfg().mip_bias));
    const int total = !g_user_on.load(std::memory_order_relaxed) || !Cfg().jitter || !baseline ? 0 : pick > 0 ? pick : std::clamp(level_total + baseline - 100, 0, 300);
    static std::atomic<int> waiting{-1}, held{0};
    if (settle && total != g_lod_total_x100.load(std::memory_order_relaxed)) {
        if (waiting.exchange(total) != total) held.store(0);
        if (held.fetch_add(1) + 1 < 8) return;
    }
    waiting.store(-1);
    if (g_lod_total_x100.exchange(total) != total) g_lod_gen.fetch_add(1, std::memory_order_release);
}

std::filesystem::path ExePath()
{
#if defined(_WIN32)
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p);
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec);
#endif
}
std::filesystem::path ChoicesPath()
{
    if (const std::string e = Env("NEURALALIAS_VK_CHOICES"); !e.empty()) return std::filesystem::u8path(e);
    return StateDir() / "settings" / (ExePath().stem().u8string() + ".ini");
}
void LoadChoices()
{
    g_dlss_model.store(na::vk::SavedModel(Cfg().preset));
    const std::filesystem::path path = ChoicesPath();
    std::ifstream in(path);
    if (!in) {
        Log("choices: none saved yet for this game (%s); the menu starts from the defaults", path.u8string().c_str());
        LodRefresh();
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = Trim(line.substr(0, eq));
        const int v = std::atoi(line.c_str() + eq + 1);
        if (k == "sharpness") g_sharpness.store(static_cast<uint32_t>(std::clamp(v, 0, 100)));
        else if (k == "paper_white") g_paper_white.store(std::clamp(v,80,1000));
        else if (k == "dlss_model") g_dlss_model.store(na::vk::SavedModel(v));
        else if (k == "jitter_r2") g_jitter_r2.store(v ? 1u : 0u);
        else if (k == "reflex") g_reflex.store(std::clamp(v, 0, 2));
        else if (k == "lod_pick_x100") g_lod_pick_x100.store(std::clamp(v, 0, 300));
        // Balanced (3) is no longer in the menu: one kept by an earlier build is read as Quality, so the menu
        // never has to show a level it does not list.
        else if (k == "level") g_level.store(v == 3 ? 1u : v >= 0 && v <= 2 ? static_cast<uint32_t>(v) : 0u);
    }
    LodRefresh();
    Log("choices: read from %s: level %s, sharpening %u, DLSS model %u, jitter %s, Reflex %d, LOD total -%.2f (%s)", path.u8string().c_str(),
        LevelName(g_level.load()), g_sharpness.load(), g_dlss_model.load(), g_jitter_r2.load() ? "R2" : "Halton", g_reflex.load(),
        g_lod_total_x100.load() / 100.0, g_lod_pick_x100.load() ? "picked by hand" : "set by the level");
}
// The menu's "commit": written whole to a new file, then put in place of the old one.
void SaveChoices()
{
    static std::mutex save_mutex;
    std::lock_guard<std::mutex> saving(save_mutex);
    const std::filesystem::path path = ChoicesPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path fresh = path;
    fresh += ".new";
    {
        std::ofstream out(fresh, std::ios::trunc);
        out << "; NeuralAlias on Vulkan: what was chosen in the Home menu for this game. Delete the file to go back to the defaults.\n"
            << "sharpness=" << g_sharpness.load() << "\ndlss_model=" << g_dlss_model.load() << "\njitter_r2=" << g_jitter_r2.load() << "\nreflex="
            << g_reflex.load() << "\npaper_white=" << g_paper_white.load() << "\nlod_pick_x100=" << g_lod_pick_x100.load() << "\nlevel=" << g_level.load() << "\n";
        if (!out) {
            Log("choices: could not write %s; the choice holds for this run only", fresh.u8string().c_str());
            return;
        }
    }
    std::filesystem::rename(fresh, path, ec);
    if (ec) Log("choices: could not put %s in place (%s); the choice holds for this run only", path.u8string().c_str(), ec.message().c_str());
}

// ================================================================ the Debug menu's captures
// The DX menu's three capture buttons. Pictures go under LocalAppData\NeuralAlias\captures, one
// folder per capture; the five newest Vulkan folders are kept and older ones removed.
constexpr uint32_t kCaptureDlaaFrames = 8;
double NowSeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct CaptureShared {
    std::mutex mu;
    std::filesystem::path dir;
    uint32_t dlaa_left = 0, dlaa_asked = 0, dlaa_recorded = 0, dlaa_pending = 0;
    double dlaa_at = 0;
    std::string refused; // why the last capture could not run
    bool any = false;
};
CaptureShared g_capture;
struct CaptureState { bool dlaa_busy = false, shown_busy = false; std::string note; };

CaptureState CaptureNow()
{
    CaptureState out;
    const na::vkmenu::ShownState shown = na::vkmenu::CaptureShownState();
    const auto& writer = na::vkcapture::Writer::Get();
    std::lock_guard<std::mutex> l(g_capture.mu);
    const auto saved=writer.ForFolder(g_capture.dir);
    out.dlaa_busy = g_capture.dlaa_left != 0 || g_capture.dlaa_pending != 0;
    out.shown_busy = shown.left != 0;
    char text[220];
    if (!g_capture.refused.empty()) std::snprintf(text, sizeof text, "%s", g_capture.refused.c_str());
    else if (shown.wait_ms) std::snprintf(text, sizeof text, "Capturing in %u s.", (shown.wait_ms + 999) / 1000);
    else if (shown.asked && (shown.left || !g_capture.dlaa_asked))
        std::snprintf(text, sizeof text, "Shown frames: %u of %u taken, %u images saved, %u errors.", shown.taken, shown.asked, saved.written, shown.dropped + saved.errors);
    else if (g_capture.dlaa_asked)
        std::snprintf(text, sizeof text, "DLAA frames: %u of %u recorded, %u images saved, %u errors.", g_capture.dlaa_recorded, g_capture.dlaa_asked, saved.written, saved.errors);
    else std::snprintf(text, sizeof text, "Saved under LocalAppData\\NeuralAlias\\captures.");
    out.note = text;
    return out;
}

// kind 1: DLAA frames in and out; 2: 40 frames as shown; 3: a folder for a report (3 of each, the log, a note).
bool CaptureStart(int kind)
{
    const std::filesystem::path root = StateDir().parent_path() / "captures";
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    // Older Vulkan capture folders make room: the five newest stay.
    {
        std::vector<std::filesystem::path> mine;
        for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
            if (!e.is_directory(ec) || e.is_symlink(ec) || e.path().filename().u8string().find("-vulkan-") == std::string::npos) continue;
#if defined(_WIN32)
            if (GetFileAttributesW(e.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) continue;
#endif
            if (std::filesystem::is_regular_file(e.path() / ".neuralalias-vulkan-capture", ec)) mine.push_back(e.path());
        }
        std::sort(mine.begin(), mine.end()); // the names begin with the date and time
        for (size_t i = 0; i + 4 < mine.size(); ++i) {
            std::filesystem::remove_all(mine[i], ec);
            Log("capture: removed the old capture folder %s", mine[i].u8string().c_str());
        }
    }
    char stamp[64];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    const std::string name = std::string(stamp) + "-vulkan-" + (kind == 1 ? "dlaa" : kind == 2 ? "shown" : "report");
    std::filesystem::path dir = root / name;
    ec.clear();
    for (unsigned suffix = 1; !std::filesystem::create_directory(dir, ec) && !ec; ++suffix) dir = root / (name + "-" + std::to_string(suffix));
    if (ec) {
        std::lock_guard<std::mutex> l(g_capture.mu);
        g_capture.refused = "The capture folder could not be made.";
        Log("capture: could not make %s (%s)", dir.u8string().c_str(), ec.message().c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> l(g_capture.mu);
        std::ofstream(dir / ".neuralalias-vulkan-capture") << "NeuralAlias Vulkan capture\n";
        g_capture.dir = dir;
        g_capture.refused.clear();
        g_capture.dlaa_asked = g_capture.dlaa_recorded = 0;
        if (kind == 1 || kind == 3) {
            g_capture.dlaa_left = g_capture.dlaa_asked = kind == 1 ? kCaptureDlaaFrames : 3;
            g_capture.dlaa_at = NowSeconds() + (kind == 1 ? 1.5 : 0.0); // starts once the menu has gone
        }
    }
    if (kind == 2) na::vkmenu::CaptureShown(40, 3000, dir.u8string().c_str(), "shown");
    if (kind == 3) {
        na::vkmenu::CaptureShown(3, 0, dir.u8string().c_str(), "shown");
        std::filesystem::copy_file(std::filesystem::u8path(g_log_path_utf8), dir / "status-log.txt", std::filesystem::copy_options::overwrite_existing, ec);
        if (FILE* f = na::vkcapture::Open(dir / "debug-note.txt", "wb")) {
            std::fprintf(f, "NeuralAlias on Vulkan, report folder.\nSharpening %u, DLSS model %u, jitter %s, Reflex %d, DLAA switch %s.\n"
                            "shown-00N: the next 3 pictures as shown. dlaa-00N-in / -out: what DLAA was given and what it made, next 3 frames.\n"
                            "status-log.txt: the layer's log up to the moment Record was pressed.\n",
                         g_sharpness.load(), g_dlss_model.load(), g_jitter_r2.load() ? "R2" : "Halton", g_reflex.load(), g_user_on.load() ? "on" : "off");
            std::fclose(f);
        }
    }
    Log("capture: %s started, folder %s", kind == 1 ? "DLAA frames in and out" : kind == 2 ? "40 frames as shown" : "report folder", dir.u8string().c_str());
    return true;
}

// ================================================================ ids
uint64_t Mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h ^= h >> 31;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 29;
    return h;
}
template <class T> uint64_t H(T handle) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle)); }
#if !defined(VK_USE_64_BIT_PTR_DEFINES) || VK_USE_64_BIT_PTR_DEFINES == 0
// 32-bit builds: non-dispatchable handles are uint64_t.
inline uint64_t H(uint64_t handle) { return handle; }
#endif
inline Id NonZero(uint64_t v) { return v ? v : 1; }

void* Key(const void* dispatchable) { return *reinterpret_cast<void* const*>(dispatchable); }

bool IsDepthFormat(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return true;
    default: return false;
    }
}
bool HasStencil(VkFormat f) { return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT; }
bool IsFloatFormat(VkFormat f)
{
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
           f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16_SFLOAT;
}

// ================================================================ dispatch tables
#define NA_VK_DEVICE_FNS(X)                                                                                          \
    X(DestroyDevice) X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) X(CreateBuffer)           \
    X(DestroyBuffer) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) X(BindBufferMemory)                 \
    X(BindImageMemory) X(GetImageMemoryRequirements) X(GetBufferMemoryRequirements) X(FlushMappedMemoryRanges)       \
    X(CreateSampler) X(DestroySampler) X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer)                 \
    X(DestroyFramebuffer) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(DestroyPipeline)                    \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout)      \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets)                \
    X(FreeDescriptorSets) X(UpdateDescriptorSets) X(CreateShaderModule) X(DestroyShaderModule)                       \
    X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer)                        \
    X(ResetCommandBuffer) X(ResetCommandPool) X(DestroyCommandPool) X(CmdBeginRenderPass) X(CmdNextSubpass)          \
    X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdSetViewport)            \
    X(CmdSetScissor) X(CmdClearAttachments)                                                                          \
    X(CmdDraw) X(CmdDrawIndexed) X(CmdDrawIndirect) X(CmdDrawIndexedIndirect) X(CmdPipelineBarrier) X(CmdCopyImage)  \
    X(CmdBlitImage) X(CmdResolveImage) X(CmdCopyImageToBuffer) X(CmdClearDepthStencilImage) X(CmdCopyBuffer)         \
    X(CreateEvent) X(DestroyEvent) X(CmdSetEvent) X(GetEventStatus) X(CmdUpdateBuffer) X(CmdExecuteCommands) X(CmdDispatch) X(CmdDispatchIndirect) X(QueueSubmit) X(DeviceWaitIdle) X(GetDeviceQueue)

// Newer core functions, each with the extension name that also provides it.
#define NA_VK_DEVICE_FNS_ALIASED(X)                                                                                  \
    X(BindBufferMemory2, "vkBindBufferMemory2KHR") X(CreateRenderPass2, "vkCreateRenderPass2KHR")                    \
    X(CmdBeginRenderPass2, "vkCmdBeginRenderPass2KHR") X(CmdNextSubpass2, "vkCmdNextSubpass2KHR")                    \
    X(CmdEndRenderPass2, "vkCmdEndRenderPass2KHR") X(CmdBeginRendering, "vkCmdBeginRenderingKHR")                    \
    X(CmdEndRendering, "vkCmdEndRenderingKHR") X(CmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR")                    \
    X(CmdCopyImage2, "vkCmdCopyImage2KHR") X(CmdBlitImage2, "vkCmdBlitImage2KHR")                                    \
    X(CmdResolveImage2, "vkCmdResolveImage2KHR") X(CmdCopyImageToBuffer2, "vkCmdCopyImageToBuffer2KHR")              \
    X(CmdCopyBuffer2, "vkCmdCopyBuffer2KHR") X(QueueSubmit2, "vkQueueSubmit2KHR")                                    \
    X(CmdDrawIndirectCount, "vkCmdDrawIndirectCountKHR") X(CmdDrawIndexedIndirectCount, "vkCmdDrawIndexedIndirectCountKHR") \
    X(CreateDescriptorUpdateTemplate, "vkCreateDescriptorUpdateTemplateKHR")                                         \
    X(DestroyDescriptorUpdateTemplate, "vkDestroyDescriptorUpdateTemplateKHR")                                       \
    X(UpdateDescriptorSetWithTemplate, "vkUpdateDescriptorSetWithTemplateKHR")                                       \
    X(CmdSetViewportWithCount, "vkCmdSetViewportWithCountEXT") X(CmdSetScissorWithCount, "vkCmdSetScissorWithCountEXT")

#define NA_VK_DEVICE_FNS_KHR(X) X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(QueuePresentKHR) X(CmdPushDescriptorSetKHR) X(CmdPushDescriptorSetWithTemplateKHR) X(CmdSetFragmentShadingRateKHR)

struct DeviceDispatch {
#define NA_DECL(n) PFN_vk##n n = nullptr;
#define NA_DECL2(n, alt) PFN_vk##n n = nullptr;
    NA_VK_DEVICE_FNS(NA_DECL)
    NA_VK_DEVICE_FNS_ALIASED(NA_DECL2)
    NA_VK_DEVICE_FNS_KHR(NA_DECL)
#undef NA_DECL
#undef NA_DECL2
};

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr; // next layer's
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr; // null without the surface extension
    bool active = false;
};

struct Host;
// NVIDIA Reflex on Vulkan (VK_NV_low_latency2), as on DX11/DX12 (src/host_dx12/latency/present_timed.hpp):
// a game with its own Reflex keeps its timing and NeuralAlias only sets its mode; every other game
// is timed at its Present: markers around the Present, the driver's sleep right after it, where
// the game's next frame begins. Under `mu`, except the two flags.
struct Reflex {
    std::mutex mu;
#ifdef VK_NV_low_latency2
    PFN_vkSetLatencySleepModeNV set_mode = nullptr;
    PFN_vkLatencySleepNV sleep = nullptr;
    PFN_vkSetLatencyMarkerNV marker = nullptr;
    PFN_vkGetLatencyTimingsNV timings = nullptr;
    VkLatencySleepModeInfoNV game_mode{};
#endif
    PFN_vkWaitSemaphores wait = nullptr;
    bool extension = false;       // VK_NV_low_latency2 is enabled on the device
    bool by_game = false;         // ... because the game asked for it itself
    bool timeline = false;        // timeline semaphores are enabled (the driver's sleep signals one)
    std::atomic<bool> game_calls{false}; // the game called the driver's sleep or set a mode itself: its own Reflex
    bool have_game_mode = false;
    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t value = 0;
    std::unordered_map<uint64_t, bool> chains; // swap chains made for low latency -> made so by the game
    VkSwapchainKHR chain = VK_NULL_HANDLE;     // the one being timed
    int applied = -1;             // the mode last given to the driver for `chain`
    uint64_t frame = 0;           // the newest frame started (ids only ever increase)
    bool open = false;            // its start markers were sent
    uint64_t presents = 0, sleeps = 0, sleep_errors = 0, late = 0, last_report = 0;
    uint32_t late_in_a_row = 0;
    bool wait_broken = false;     // the driver's wait kept running out: Reflex timing stopped for this run
    uint64_t mode_frames[3] = {0, 0, 0};
    double mode_sum_ms[3] = {0, 0, 0};
    int timing = 0;               // 0 none, 1 the game's own, 2 NeuralAlias at Present
    std::string why = "Waiting for the game's first picture.";
    std::string logged;
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    Reflex reflex;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    InstanceData* inst = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr; // next layer's
    DeviceDispatch d;
    VkPhysicalDeviceMemoryProperties mem{};
    VkPhysicalDeviceProperties props{};
    // Shading in blocks (VK_KHR_fragment_shading_rate, the rate set per pipeline): on for this device, or why not.
    bool ngx_features = false;
    bool fsr = false;
    const char* fsr_why = "this graphics card's driver cannot shade in blocks";
    std::unique_ptr<Host> host;
    // For the menu, which draws on the queue the game presents on: which family each queue is of,
    // and whether that family can draw.
    PFN_vkGetDeviceQueue2 GetDeviceQueue2 = nullptr;
    std::mutex queues_mu;
    std::unordered_map<void*, uint32_t> queue_family;
    std::vector<VkQueueFamilyProperties> families;
};

// What the menu's status word says: 0 nothing yet, 1 preparing, 2 DLAA is on the picture, 3 failed to start.
std::atomic<int> g_menu_picture{0};
// The window behind each surface (Windows: a HWND), so the menu can take the mouse and keys.
std::mutex g_surfaces_mu;
std::unordered_map<uint64_t, void*> g_surface_window;

// Looked up on every device call, from every thread: a per-thread one-entry
// cache (checked against an epoch that changes whenever a table changes) so the
// common case takes no lock at all; a shared lock otherwise.
std::shared_mutex g_tables_mu;
std::atomic<uint64_t> g_tables_epoch{1};
std::unordered_map<void*, std::unique_ptr<InstanceData>> g_instances;
std::unordered_map<void*, std::unique_ptr<DeviceData>> g_devices;

InstanceData* InstanceOf(const void* dispatchable)
{
    thread_local struct { void* key; InstanceData* v; uint64_t epoch; } c{nullptr, nullptr, 0};
    void* const key = Key(dispatchable);
    const uint64_t epoch = g_tables_epoch.load(std::memory_order_acquire);
    if (c.key == key && c.epoch == epoch) return c.v;
    std::shared_lock<std::shared_mutex> l(g_tables_mu);
    auto it = g_instances.find(key);
    InstanceData* v = it == g_instances.end() ? nullptr : it->second.get();
    c = {key, v, epoch};
    return v;
}
DeviceData* DeviceOf(const void* dispatchable)
{
    thread_local struct { void* key; DeviceData* v; uint64_t epoch; } c{nullptr, nullptr, 0};
    void* const key = Key(dispatchable);
    const uint64_t epoch = g_tables_epoch.load(std::memory_order_acquire);
    if (c.key == key && c.epoch == epoch) return c.v;
    std::shared_lock<std::shared_mutex> l(g_tables_mu);
    auto it = g_devices.find(key);
    DeviceData* v = it == g_devices.end() ? nullptr : it->second.get();
    c = {key, v, epoch};
    return v;
}

// ================================================================ object registries (per process)
struct ImageInfo {
    Id cls = 0;          // the image's "kind" (format, size, samples, mips, layers, attachment use)
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, mips = 1, layers = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageUsageFlags usage = 0; // as created (with what we added)
    VkImageCreateFlags flags = 0;
    bool depth = false, stencil = false;
    std::atomic<int32_t> layout{VK_IMAGE_LAYOUT_UNDEFINED}; // last layout as recorded (record order)
};
struct ViewInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    VkComponentMapping components{};
    VkImageSubresourceRange range{};
};
struct RenderPassInfo {
    struct Att { VkFormat format; VkAttachmentLoadOp load; VkImageLayout final_layout; VkAttachmentLoadOp stencil_load; VkImageLayout initial_layout; };
    struct Sub { uint32_t color0 = VK_ATTACHMENT_UNUSED, depth = VK_ATTACHMENT_UNUSED; };
    std::vector<Att> atts;
    std::vector<Sub> subs;
};
struct FramebufferInfo { std::vector<VkImageView> views; bool imageless = false; uint32_t w = 0, h = 0, layers = 1; };
struct PipelineInfo { bool dynamic_viewport = false, dynamic_scissor = false, depth_test = true, block_rate = false; float viewport_h = 1.f; };
struct SetLayoutInfo {
    struct B { uint32_t binding, count; VkDescriptorType type; VkShaderStageFlags stages; bool immutable = false; };
    std::vector<B> bindings;
    std::vector<B> dynamic; // dynamic-offset bindings only, in binding order (worked out once, not per bind)
    bool vertex_ubo = false; // has a vertex-visible uniform buffer binding
    uint8_t no_copy = 0;     // LOD Bias: why a set of this layout cannot be bound through a copy (kLodLeft...), 0: it can
};
// LOD Bias, live: what a set holds that carries one of the game's texture samplers, and the layer's
// copy of the set that is bound in its place while some of that was written for an older total.
struct SetLod {
    struct Tex { VkSampler sampler; VkImageView view; VkImageLayout layout; VkDescriptorType type; uint64_t gen; };
    std::map<uint64_t, Tex> tex;               // (binding << 32 | element); under the set's shard lock
    std::atomic<uint64_t> clean_gen{~0ull};    // every entry was written for this total
    std::atomic<uint64_t> copy_gen{~0ull};     // the copy was made for this total
    std::atomic<uint64_t> left_gen{~0ull};     // counted as left behind for this total
    std::atomic<VkDescriptorSet> copy{VK_NULL_HANDLE};
    std::atomic<bool> copy_dirty{false};       // the game copied descriptors into the set: the copy is made again
    VkDescriptorPool copy_pool = VK_NULL_HANDLE;
};
struct SetInfo {
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    uint8_t no_copy = 0;
    std::unique_ptr<SetLod> lod;
    std::vector<SetLayoutInfo::B> bindings;
    std::vector<SetLayoutInfo::B> dynamic;
    struct Ubo { VkBuffer buffer = VK_NULL_HANDLE; VkDeviceSize offset = 0, range = 0; bool dynamic = false; };
    std::map<uint64_t, Ubo> ubos; // (binding << 32 | element) -> buffer range (vertex-visible uniform buffers only)
};
struct TemplateInfo {
    std::vector<VkDescriptorUpdateTemplateEntry> entries;
    bool for_sets = true;
    bool has_ubo = false; // writes a uniform buffer (the only kind we note)
    std::vector<uint8_t> bears; // per entry: writes samplers the layer may swap (LOD Bias)
    bool has_tex = false;
    size_t span = 0;            // bytes of the caller's data the entries read; 0: not known (nothing is swapped)
};
struct MemoryInfo { VkDeviceSize size = 0; bool coherent = false; uint8_t* mapped = nullptr; VkDeviceSize map_offset = 0, map_size = 0; };
struct BufferInfo { VkDeviceSize size = 0; VkDeviceMemory mem = VK_NULL_HANDLE; VkDeviceSize mem_offset = 0; };
struct UboRef { VkBuffer buffer = VK_NULL_HANDLE; VkDeviceSize offset = 0, range = 0; };

std::shared_mutex g_obj_mu;
std::unordered_map<uint64_t, std::unique_ptr<ImageInfo>> g_images;
std::unordered_map<uint64_t, ViewInfo> g_views;
std::unordered_map<uint64_t, RenderPassInfo> g_passes;
std::unordered_map<uint64_t, FramebufferInfo> g_fbs;
std::unordered_map<uint64_t, PipelineInfo> g_pipes;
// Descriptor sets are updated and bound thousands of times a frame from many
// threads, so they do not share g_obj_mu: they live in 64 shards, each with its
// own lock, and a bind or update locks only the one shard its set is in. Layouts
// and templates (rarely created) have their own lock; pool lists theirs.
// Lock order: a set shard, then g_obj_mu (shared) for a buffer's size. Never the other way.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // padded on purpose: one cache line per shard
#endif
struct alignas(64) SetShard {
    std::shared_mutex mu;
    std::unordered_map<uint64_t, SetInfo> sets;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
constexpr uint32_t kSetShards = 64;
SetShard g_set_shards[kSetShards];
inline uint32_t SetShardIndex(uint64_t h) { return static_cast<uint32_t>((h * 0x9E3779B97F4A7C15ull) >> 58); }
inline SetShard& SetShardOf(uint64_t h) { return g_set_shards[SetShardIndex(h)]; }
std::shared_mutex g_layout_mu; // g_set_layouts, g_templates
std::unordered_map<uint64_t, SetLayoutInfo> g_set_layouts;
std::unordered_map<uint64_t, TemplateInfo> g_templates;
std::mutex g_pool_mu;
std::unordered_map<uint64_t, std::vector<uint64_t>> g_pool_sets;
std::unordered_map<uint64_t, MemoryInfo> g_mems;
std::unordered_map<uint64_t, BufferInfo> g_buffers;
std::unordered_map<Id, UboRef> g_ubo_ids;                 // camera candidate id -> buffer range
std::unordered_map<Id, uint32_t> g_class_refs;            // image class -> live images

constexpr VkShaderStageFlags kVertexStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT |
                                             VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;

// ================================================================ command buffer recording state
constexpr Id kInherit = ~0ull; // secondary draw inside the primary's render pass
constexpr int kMaxSets = 8;
constexpr uint64_t kSecondaryTag = 1ull << 63;

struct RecEvent {
    enum T : uint8_t { Model, Insert, BufCopy, BufUpdate, Exec, Push, Read, Jitter } t = Model; // Jitter: so = the sample, a = viewport widened
    bool y_down = false;          // Model Draw: positive viewport height
    Event ev;                     // Model
    uint32_t a = 0, b = 0;        // Insert: slot; BufUpdate/Push: blob offset, size; Read: index into read_notes
    VkBuffer src = VK_NULL_HANDLE, dst = VK_NULL_HANDLE;
    VkDeviceSize so = 0, dof = 0, size = 0;
    VkCommandBuffer sec = VK_NULL_HANDLE; // Exec
    Id rt = 0, depth = 0;         // Exec: the primary's attachments at that point
};

struct SetBind {
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::vector<uint32_t> dyn;
};

// One read of the selected scene colour as it was recorded, kept so a frame that got no DLSS can
// say what differed from the frame the point was learned in (the log says why, not just that).
//
// The DLSS point is one of these reads. A command buffer is recorded before anyone knows where
// it will sit in the frame, so the read has to be recognised from what is around it. Several
// ways of recognising it ("keys") are computed for every read; the host watches which of them
// names the point, and only the point, frame after frame, and uses that one (PointChooser).
constexpr int kKeyTypes = 6;
constexpr const char* kKeyNames[kKeyTypes] = {
    "its position in its command list",             // counts of reads and passes before it: breaks when list cuts move
    "the exact thing that uses the picture next",   // next pass (render pass + framebuffer), copy target, or compute pipeline
    "the kind of thing that uses the picture next", // the same, by the target's size/format instead of its handle
    "the pass before it and the exact thing after it",
    "the last pipeline drawn before it and the kind of thing after it",
    "the pass and the last pipeline before it and the exact thing after it",
};
// Keys 2 to 5 also carry "the first read since the scene was last drawn in this list", which
// tells the point from a later, otherwise identical use of the picture.
struct ReadNote {
    uint64_t keys[kKeyTypes] = {};
    uint64_t image = 0, user_id = 0;
    Id cls = 0;
    uint32_t reads = 0, passes = 0, cb = 0;
    uint8_t kind = 0; // 1 barrier, 2 end of render pass, 3 copy/blit/resolve
    uint8_t user = 0; // what used the picture next: see kUser*
    bool after_scene = false, same_image = false, first_since_scene = false, secondary = false, had_insert = false, inserted = false;
};
enum : uint8_t { kUserPass = 1, kUserCopy = 2, kUserCompute = 3, kUserSecondary = 4, kUserListEnd = 5 };

// ================================================================ the world drawn small: what it keeps
// DX: native11/provider.cpp "The world drawn small" and native11/world_raster.hpp. The game's own
// world passes are sent to smaller pictures of the layer's (a "twin" of each picture such a pass draws
// into) with the game's viewports and scissors scaled. DLSS brings the scene colour back to full size
// at the DLSS point; every other full-size picture is brought up to date from its twin (a stretch)
// before anything of the game's can read it. Nothing is ever read back to the CPU.
enum WorldHold : uint8_t {
    kHoldNone, kHoldRecordedLists, kHoldSubpasses, kHoldDynamicRendering, kHoldImageless, kHoldOtherSize, kHoldPictureKind, kHoldViewports,
    kHoldMemory, kHoldInterleaved, kHoldNoWorld, kHoldNoCopy, kHoldDepthStretch, kHoldCount
};
constexpr const char* kWorldHoldWhy[kHoldCount] = {
    "nothing holds it",
    "a world pass is recorded through secondary command lists",
    "a world pass has more than one subpass",
    "the world is drawn with dynamic rendering (not carried over to Vulkan's small pictures yet)",
    "a world pass names its pictures only when it begins (imageless framebuffer)",
    "a world pass draws into a picture of another size than the scene",
    "a world pass draws into a picture that cannot be made small (multisampled, layered, with mip levels, or a format this card cannot stretch)",
    "a world draw uses a pipeline with fixed viewports or scissors",
    "the small pictures could not be made (out of memory)",
    "too many other passes sit between the world's passes",
    "no world pass was seen",
    "a world picture has no copy access (it was made before the layer could ask for it)",
    "this card cannot stretch the scene's depth format (no blit to depth)",
};
constexpr uint32_t kWorldRestores = 8; // DX: more full-size catch-ups in a frame than this and drawing small costs what it saves
struct Twin { // the layer's small copy of one of the game's pictures
    VkImage game = VK_NULL_HANDLE, image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool depth = false, stencil = false;
    uint32_t w = 0, h = 0, full_w = 0, full_h = 0, level = 0;
    VkFilter filter = VK_FILTER_NEAREST;
    std::unordered_map<uint64_t, VkImageView> views;  // by the game's view (under World::mu)
    std::atomic<int32_t> layout{VK_IMAGE_LAYOUT_UNDEFINED}; // as last recorded
    std::atomic<uint64_t> live_frame{~0ull};          // the last frame a pass drew into it
    VkImageAspectFlags Aspect() const
    {
        if (!depth) return VK_IMAGE_ASPECT_COLOR_BIT;
        return stencil ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT);
    }
};
struct World {
    std::shared_mutex mu; // twins, fbs, old
    std::unordered_map<uint64_t, std::unique_ptr<Twin>> twins; // by the game's image
    std::unordered_map<uint64_t, VkFramebuffer> fbs;           // by the game's framebuffer
    struct Old { uint64_t free_at = 0; std::unique_ptr<Twin> twin; VkFramebuffer fb = VK_NULL_HANDLE; };
    std::vector<Old> old;
    // The plan for the frame being recorded, read on any recording thread.
    std::atomic<uint32_t> live{0};    // the level the world's passes are drawn small for (0: none)
    std::atomic<uint32_t> prepare{0}; // the level being rehearsed: twins are made and passes judged, nothing is redirected
    std::atomic<uint64_t> frame{0};
    // This frame's count, from the recording threads.
    std::atomic<uint32_t> t_passes{0}, t_small{0}, t_would{0}, t_restores{0}, t_seeds{0}, t_hold{0};
    // The plan's own books (under Host::mu).
    uint32_t level = 0, good = 0, bad = 0;
    bool is_live = false;
    uint64_t rest_until = 0, rest = 0, small_frames = 0, held_frames = 0;
    uint8_t why = 0, said_why = 0xff;
    uint32_t said_level = ~0u;
    bool said_live = false;
};

// An executable recording can be held or replayed long after any number of Presents.
std::atomic<uint64_t> g_resource_epoch{1};
uint64_t RetireEpoch() { return g_resource_epoch.fetch_add(1); }
struct CbState {
    std::atomic<uint64_t> resource_epoch{UINT64_MAX};
    std::shared_ptr<int> insertion_owner;
    std::vector<std::shared_ptr<void>> features;
    bool simultaneous = false;
    void UsesResources() {
        if (resource_epoch.load(std::memory_order_relaxed) == UINT64_MAX) resource_epoch.store(g_resource_epoch.load());
    }
    DeviceData* dev = nullptr;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    bool secondary = false, continue_pass = false;
    // snapshot of the host's decisions at vkBeginCommandBuffer
    Id sel_color = 0, sel_depth = 0;
    uint64_t learned_tag = 0;
    // recording
    std::vector<RecEvent> ev;
    std::vector<ReadNote> read_notes;
    std::vector<uint8_t> blob;
    bool in_pass = false;
    uint32_t passes = 0, color_reads = 0, scene_draws = 0, inserts = 0;
    uint32_t reads_since_scene = 0; // reads of the scene colour since the last scene draw in this command buffer
    VkRenderPass rp = VK_NULL_HANDLE;
    uint32_t subpass = 0;
    // Reads of the scene colour waiting for the thing that uses the picture (it completes their keys).
    struct PendingRead { VkImage img = VK_NULL_HANDLE; VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; ReadNote note; };
    std::vector<PendingRead> pending_reads;
    uint64_t prev_pass = 0;                     // the last pass that ended in this command buffer
    VkPipeline last_draw_pipe = VK_NULL_HANDLE; // the pipeline of the last draw in this command buffer
    VkFramebuffer fb = VK_NULL_HANDLE;
    std::vector<VkImageView> fb_views;
    Id rt_cls = 0, depth_cls = 0;
    VkImage rt_img = VK_NULL_HANDLE, depth_img = VK_NULL_HANDLE;
    std::vector<std::pair<VkImage, VkImageLayout>> pass_finals; // colour attachments' final layouts (render pass end)
    VkImage last_scene_color = VK_NULL_HANDLE, last_scene_depth = VK_NULL_HANDLE;
    // bindings
    VkPipeline gfx_pipe = VK_NULL_HANDLE, comp_pipe = VK_NULL_HANDLE;
    bool pipe_dynamic_viewport = true;
    float pipe_viewport_h = 1.f, dyn_viewport_h = 1.f;
    // The game's own viewports and scissors as it last set them, and whether the driver currently
    // holds ours instead (the frame's jitter, and the scale of a pass drawn small).
    static constexpr uint32_t kViewports = 8;
    VkViewport vps[kViewports] = {};
    VkRect2D scs[kViewports] = {};
    uint32_t vp_n = 0, sc_n = 0;
    bool vp_count_call = false, sc_count_call = false; // set with the ...WithCount call
    bool vp_ours = false, vp_stale = false, vp_jit = false, vp_small = false;
    bool sc_ours = false, sc_stale = false;
    uint64_t vp_sample = 0;
    bool pipe_depth_test = true, pipe_dynamic_scissor = true;
    bool pipe_block_rate = false;       // the bound pipeline takes its shading rate from the command list (the layer made it so)
    uint8_t block_rate = 0xFF;          // the rate this list last set: 0 per pixel, 1 2x1 blocks, 2 2x2; 0xFF none yet
    uint32_t pass_w = 0, pass_h = 0;    // the size of this pass's pictures
    uint64_t jitter_noted_frame = ~0ull; // the frame this list last noted its sample for the submit
    // A pass whose pictures are the layer's small ones (the world drawn small).
    bool small_pass = false;
    float small_sx = 1.f, small_sy = 1.f;
    uint32_t small_w = 0, small_h = 0;
    uint8_t world_pass = 0; // this pass: 0 not the world's, 1 the world's at full size, 2 the world's and small
    struct SmallAtt { VkImage game = VK_NULL_HANDLE; Twin* twin = nullptr; VkImageLayout initial = VK_IMAGE_LAYOUT_UNDEFINED, final = VK_IMAGE_LAYOUT_UNDEFINED; };
    std::vector<SmallAtt> small_atts; // this small pass's pictures
    struct Dirty { VkImage game = VK_NULL_HANDLE; Twin* twin = nullptr; };
    std::vector<Dirty> world_dirty;   // full-size pictures of the game's that are behind their twins
    bool world_would_dirty = false;   // rehearsal: they would be
    uint32_t vpj_draws = 0, vpj_still = 0;
    SetBind gfx_sets[kMaxSets], comp_sets[kMaxSets];
    std::vector<Id> gfx_ubo_ids[kMaxSets];
    struct PushRange { VkPipelineLayout layout; VkShaderStageFlags stages; uint32_t offset; std::vector<uint8_t> bytes; };
    std::vector<PushRange> pushes;
    Id push_id = 0;
    std::vector<uint8_t> last_push;

    void Reset()
    {
        resource_epoch.store(UINT64_MAX);
        insertion_owner.reset();
        features.clear();
        ev.clear();
        read_notes.clear();
        blob.clear();
        in_pass = false;
        passes = color_reads = scene_draws = inserts = reads_since_scene = 0;
        pending_reads.clear();
        prev_pass = 0;
        last_draw_pipe = VK_NULL_HANDLE;
        fb = VK_NULL_HANDLE;
        rp = VK_NULL_HANDLE;
        subpass = 0;
        fb_views.clear();
        rt_cls = depth_cls = 0;
        rt_img = depth_img = VK_NULL_HANDLE;
        pass_finals.clear();
        last_scene_color = last_scene_depth = VK_NULL_HANDLE;
        gfx_pipe = comp_pipe = VK_NULL_HANDLE;
        pipe_dynamic_viewport = true;
        pipe_viewport_h = dyn_viewport_h = 1.f;
        vp_n = sc_n = 0;
        vp_count_call = sc_count_call = false;
        vp_ours = vp_stale = vp_jit = vp_small = sc_ours = sc_stale = false;
        vp_sample = 0;
        pipe_depth_test = pipe_dynamic_scissor = true;
        pipe_block_rate = false;
        block_rate = 0xFF;
        pass_w = pass_h = 0;
        jitter_noted_frame = ~0ull;
        small_pass = false;
        small_sx = small_sy = 1.f;
        small_w = small_h = 0;
        world_pass = 0;
        small_atts.clear();
        world_dirty.clear();
        world_would_dirty = false;
        vpj_draws = vpj_still = 0;
        for (auto& s : gfx_sets) s = SetBind{};
        for (auto& s : comp_sets) s = SetBind{};
        for (auto& v : gfx_ubo_ids) v.clear();
        pushes.clear();
        push_id = 0;
        last_push.clear();
        continue_pass = false;
    }
    bool YDown() const { return (pipe_dynamic_viewport ? dyn_viewport_h : pipe_viewport_h) > 0.f; }
};

std::mutex g_cb_mu;
std::unordered_map<uint64_t, std::unique_ptr<CbState>> g_cbs;
std::unordered_map<uint64_t, std::vector<uint64_t>> g_pool_cbs;
std::atomic<uint64_t> g_cb_epoch{1};
uint64_t OldestRecording(DeviceData& dev)
{
    uint64_t oldest = UINT64_MAX;
    std::lock_guard<std::mutex> lock(g_cb_mu);
    for (const auto& item : g_cbs)
        if (item.second->dev == &dev) oldest = (std::min)(oldest, item.second->resource_epoch.load());
    return oldest;
}
struct CbCache { VkCommandBuffer cb = VK_NULL_HANDLE; CbState* st = nullptr; uint64_t epoch = 0; };
thread_local CbCache t_cb;

CbState* Cb(VkCommandBuffer cb)
{
    const uint64_t epoch = g_cb_epoch.load(std::memory_order_acquire);
    if (t_cb.cb == cb && t_cb.epoch == epoch) return t_cb.st;
    std::lock_guard<std::mutex> l(g_cb_mu);
    auto it = g_cbs.find(H(cb));
    CbState* st = it == g_cbs.end() ? nullptr : it->second.get();
    if (st) t_cb = {cb, st, epoch}; // only hits are cached, so allocating command buffers never invalidates the caches
    return st;
}

ImageInfo* ImageOf(VkImage img) // under g_obj_mu (shared)
{
    auto it = g_images.find(H(img));
    return it == g_images.end() ? nullptr : it->second.get();
}
VkImage ImageOfView(VkImageView v) // under g_obj_mu (shared)
{
    auto it = g_views.find(H(v));
    return it == g_views.end() ? VK_NULL_HANDLE : it->second.image;
}

// ================================================================ the host (one per device that presents)
constexpr uint32_t kSlots = 64;       // DLSS insertions in flight (camera-motion parameters ring)
constexpr uint32_t kSlotStride = 256; // >= minUniformBufferOffsetAlignment everywhere
constexpr size_t kMaxCandidates = 6;
constexpr size_t kMaxCamBytes = 4096;

struct SlotParams { // std140, matches camera_motion.comp
    float reproject[16];
    float jitter[2];
    float depth_clear;
    uint32_t flags;
    uint32_t size[2];
    uint32_t pad[2];
};
static_assert(sizeof(SlotParams) == 96, "camera motion parameter block");

struct Slot {
    std::weak_ptr<int> owner;
    bool evaluated = false;
    uint32_t level = 0, method = 0;
    uint64_t frame = 0;
    double jx = 0, jy = 0; // injected jitter, render pixels (+Y down); 0 when not injected
    // The shaders method: the draws carried jx, jy on the full-size grid raster_w x raster_h, and DLSS is told
    // djx, djy on the kept-pixel picture (fold_shading.hpp DeclaredJitter). Otherwise the same as jx, jy and w, h.
    double djx = 0, djy = 0;
    uint32_t raster_w = 0, raster_h = 0;
    bool jittered = false, y_down = true;
    bool off = false; // the person switched DLAA off: the spot was found, nothing was recorded there
    uint32_t w = 0, h = 0;
};

struct OwnImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

// Chooses how the DLSS point is recognised. Every frame the model says which read was the point
// (the first read of the scene colour after the last scene draw); for each key type the chooser
// checks whether last frame's key would have named exactly that read, and keeps the type that
// keeps being right. Under h.mu.
struct PointChooser {
    // Per type: the point's key from the last frame. 0 = unusable (the point was not the first read with that key).
    uint64_t learned[kKeyTypes] = {};
    uint64_t point[kKeyTypes] = {};
    bool first[kKeyTypes] = {}; // the point was the first read of the frame with that key
    bool point_set = false, point_ok = false;
    std::unordered_map<uint64_t, uint32_t> counts;
    float score[kKeyTypes] = {};
    bool hit[kKeyTypes] = {};
    uint64_t frames = 0, switches = 0;
    int chosen = 1;

    uint64_t Published() const { return learned[chosen]; }
    void Forget()
    {
        for (int t = 0; t < kKeyTypes; ++t) { learned[t] = 0; score[t] = 0.f; }
        frames = 0;
    }
    void Read(const ReadNote& n, bool is_point)
    {
        for (int t = 0; t < kKeyTypes; ++t) {
            const uint32_t c = ++counts[n.keys[t]];
            if (is_point) first[t] = c == 1;
        }
        if (!is_point) return;
        std::memcpy(point, n.keys, sizeof(point));
        point_set = true;
        point_ok = !n.secondary && n.same_image;
    }
    // `have_point`: the frame ended with a read after its last scene draw. Returns true when the type changed.
    //
    // A key is right in a frame when last frame's key names this frame's point and no earlier
    // read: DLSS is recorded at the first match and only once per frame, so a look-alike later
    // in the frame does no harm. A key that names the point alone counts for more (a look-alike
    // could be recorded first by another thread).
    bool EndFrame(bool have_point)
    {
        const bool have = have_point && point_set;
        uint64_t next[kKeyTypes] = {};
        for (int t = 0; t < kKeyTypes; ++t) {
            const bool usable = have && point_ok && first[t];
            hit[t] = usable && learned[t] == point[t];
            const float worth = !hit[t] ? 0.f : counts[point[t]] == 1 ? 1.f : 0.6f;
            if (have) score[t] = score[t] * 0.9f + worth * 0.1f;
            next[t] = usable ? point[t] : 0;
        }
        const int before = chosen;
        if (have) {
            ++frames;
            // Keys by handle first: they cannot be confused with a look-alike; position last.
            static const int order[kKeyTypes] = {1, 2, 3, 4, 5, 0};
            int best = -1;
            for (int t : order)
                if (next[t] && (best < 0 || score[t] > score[best] + 1e-4f)) best = t;
            const bool chosen_failed = !next[chosen] || (frames > 1 && !hit[chosen]);
            if (best >= 0 && best != chosen && (chosen_failed ? score[best] >= score[chosen] || !next[chosen] : score[best] > score[chosen] + 0.2f))
                chosen = best;
            std::memcpy(learned, next, sizeof(learned));
        }
        counts.clear();
        point_set = false;
        if (chosen != before) ++switches;
        return chosen != before;
    }
};

struct Host {
    DeviceData* dev = nullptr;
    std::mutex mu;
    FrameModel model;
    NaVkStats stats{};
    uint64_t frame = 0;
    uint32_t swap_w = 0, swap_h = 0;
    // camera
    CameraPick camera;
    bool camera_known = false;
    na::camera::CameraTracker tracker;
    bool tracker_reset = true, reset_pending = true;
    std::unordered_map<Id, std::vector<uint8_t>> push_bytes;   // latest push-constant bytes per id (replayed)
    std::unordered_map<Id, std::vector<uint8_t>> update_bytes; // vkCmdUpdateBuffer bytes per candidate id this frame
    struct CopySrc { VkBuffer src; VkDeviceSize src_off, dst_off, size; };
    std::unordered_map<uint64_t, std::vector<CopySrc>> copies; // dst buffer -> copies into it (this and last frame)
    std::unordered_map<Id, std::vector<uint8_t>> written;      // camera bytes as we last wrote them (jitter)
    std::unordered_map<Id, std::vector<uint8_t>> unjittered;   // ... and as the game had them
    bool jitter_written_this_frame = false;
    float inj_border = 0.f; // the border the scene viewport was widened by on each side, in pixels (0: none)
    uint32_t jitter_phase = 0, since_restart = 0, said_positions = 0;
    bool said_r2 = false;
    uint32_t said_method = 0;
    bool scene_y_down = true;
    // DLSS slots
    Slot slots[kSlots];
    uint32_t next_slot = 0;
    uint64_t insert_counter = 0;
    std::deque<uint32_t> pending; // recorded insertions not yet submitted (oldest first)
    double inj_jx = 0, inj_jy = 0; // the jitter the scene's draws really carried this frame (their viewports)
    std::atomic<VkImage> last_scene_color{VK_NULL_HANDLE}, last_scene_depth{VK_NULL_HANDLE};
    World world;
    uint32_t res_rw = 0, res_rh = 0; // the size DLSS is given (the small picture's; the full size for DLAA)
    uint32_t last_rw = 0;
    // The selection, readable without h.mu (vkBeginCommandBuffer runs on every recording thread).
    std::atomic<Id> pub_color{0}, pub_depth{0};
    std::atomic<uint64_t> pub_tag{0};
    PointChooser point;
    uint64_t insert_frame = ~0ull;   // the frame DLSS was last recorded in (never twice in one frame)
    uint64_t extra_points = 0;       // recordings refused because the frame already had one
    // Why-log: this frame's and the previous frame's reads of the scene colour, in GPU order.
    std::vector<ReadNote> frame_reads, prev_reads;
    uint32_t frame_cbs = 0;
    uint64_t logged_inserts = 0, why_misses = 0, why_multi = 0;
    std::vector<uint64_t> miss_frames; // frame numbers of misses since the last summary line
    // resources
    bool init_tried = false, init_ok = false;
    VkShaderModule motion_sm = VK_NULL_HANDLE, copy_sm = VK_NULL_HANDLE;
    VkDescriptorSetLayout motion_dsl = VK_NULL_HANDLE, copy_dsl = VK_NULL_HANDLE;
    VkPipelineLayout motion_pl = VK_NULL_HANDLE, copy_pl = VK_NULL_HANDLE;
    VkPipeline motion_pipe = VK_NULL_HANDLE, copy_pipe = VK_NULL_HANDLE;
    // The shaders method: its pass (one pixel of each block kept), the kept depth, and why it cannot run here (null: it can).
    VkShaderModule fold_sm = VK_NULL_HANDLE;
    VkDescriptorSetLayout fold_dsl = VK_NULL_HANDLE;
    VkPipelineLayout fold_pl = VK_NULL_HANDLE;
    VkPipeline fold_pipe = VK_NULL_HANDLE;
    bool fold_ok = false, res_fold = false;
    const char* fold_why = nullptr;
    const char* fold_said = nullptr;
    OwnImage fold_depth;
    struct FoldSet { VkImage color_image = VK_NULL_HANDLE, depth_image = VK_NULL_HANDLE; VkImageView color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE; };
    std::unordered_map<uint64_t, FoldSet> fold_sets; // by the game's colour and depth pictures
    uint64_t fold_frames = 0;
    uint32_t balanced_held = 0;
    // NeuralAlias Sharpening. Its own switch: if it cannot be made, DLAA goes on without it and the log says why.
    VkShaderModule sharp_sm = VK_NULL_HANDLE;
    VkDescriptorSetLayout sharp_dsl = VK_NULL_HANDLE;
    VkPipelineLayout sharp_pl = VK_NULL_HANDLE;
    VkPipeline sharp_pipe = VK_NULL_HANDLE;
    bool sharp_ok = false;
    uint32_t sharp_logged = ~0u;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkBuffer ring = VK_NULL_HANDLE;
    VkDeviceMemory ring_mem = VK_NULL_HANDLE;
    uint8_t* ring_ptr = nullptr;
    bool ring_coherent = true;
    // per size/format
    uint32_t res_w = 0, res_h = 0;
    VkFormat res_color_format = VK_FORMAT_UNDEFINED;
    OwnImage input, motion, output, sharp;
    VkDescriptorSet copy_set = VK_NULL_HANDLE;
    struct DepthSet { VkImageView view = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE, sharp_set = VK_NULL_HANDLE; };
    std::unordered_map<uint64_t, DepthSet> depth_sets;
    bool resources_ok = false;
    // Resources of an old size: command buffers recorded (or still running) with
    // them may exist, so they are freed some frames later, never in place.
    struct Retired { OwnImage input, motion, output, sharp, fold_depth; VkDescriptorSet copy_set = VK_NULL_HANDLE; std::vector<DepthSet> depth; uint64_t free_at = 0; };
    std::vector<Retired> retired;
    // DLSS
    na::vk::VkDlss dlss;
    bool dlss_tried = false, dlss_ok = false;
    uint32_t preset_used = 0;
    // Debug menu: DLAA frames being captured, copied out of the game's command buffer; saved once
    // that command buffer has certainly run (the same wait as for retired pictures).
    struct Captured { VkBuffer in = VK_NULL_HANDLE, out = VK_NULL_HANDLE; VkDeviceMemory in_mem = VK_NULL_HANDLE, out_mem = VK_NULL_HANDLE;
                      uint32_t w = 0, h = 0, in_w = 0, in_h = 0; VkFormat in_format = VK_FORMAT_UNDEFINED; VkEvent done = VK_NULL_HANDLE; std::weak_ptr<int> owner; std::filesystem::path stem; std::string meta; };
    std::vector<Captured> captured;
    struct Submission {
        uint64_t frame = UINT64_MAX;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t level = 0, method = 0, width = 0, height = 0;
    } submitted;
    VkSwapchainKHR primary_chain = VK_NULL_HANDLE;
    // log
    char last_logged_reason[192] = {};
    Selection logged_sel;
    bool logged_camera = false;

    void SetReason(const char* r)
    {
        std::snprintf(stats.reason, sizeof(stats.reason), "%s", r);
        if (std::strcmp(last_logged_reason, r) != 0) {
            std::snprintf(last_logged_reason, sizeof(last_logged_reason), "%s", r);
            Log("skip: %s", r);
        }
    }
};

Host* HostOf(DeviceData* dd) { return dd ? dd->host.get() : nullptr; }

// Under h.mu: makes the current selection visible to vkBeginCommandBuffer.
void Publish(Host& h)
{
    const Selection& s = h.model.Current();
    h.pub_color.store(s.color, std::memory_order_relaxed);
    h.pub_depth.store(s.depth, std::memory_order_relaxed);
    h.pub_tag.store(s.valid() ? h.point.Published() : 0, std::memory_order_release);
}

// ---------------------------------------------------------------- memory helpers
uint32_t FindMemoryType(const DeviceData& dd, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < dd.mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (dd.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
}

bool FormatHas(const DeviceData& dd, VkFormat f, VkFormatFeatureFlags want)
{
    if (!dd.inst || !dd.inst->GetPhysicalDeviceFormatProperties) return false;
    VkFormatProperties p{};
    dd.inst->GetPhysicalDeviceFormatProperties(dd.phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

bool MakeImage(DeviceData& dd, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage, OwnImage* out)
{
    const DeviceDispatch& d = dd.d;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d.CreateImage(dd.device, &ci, nullptr, &out->image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    d.GetImageMemoryRequirements(dd.device, out->image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == ~0u) ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, 0);
    if (ai.memoryTypeIndex == ~0u || d.AllocateMemory(dd.device, &ai, nullptr, &out->mem) != VK_SUCCESS) return false;
    if (d.BindImageMemory(dd.device, out->image, out->mem, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (d.CreateImageView(dd.device, &vi, nullptr, &out->view) != VK_SUCCESS) return false;
    out->format = f;
    return true;
}
void FreeImage(DeviceData& dd, OwnImage* i)
{
    if (i->view) dd.d.DestroyImageView(dd.device, i->view, nullptr);
    if (i->image) dd.d.DestroyImage(dd.device, i->image, nullptr);
    if (i->mem) dd.d.FreeMemory(dd.device, i->mem, nullptr);
    *i = OwnImage{};
}

// Pipelines, sampler, descriptor pool and the parameter ring (once per device).
bool InitResources(Host& h)
{
    if (h.init_tried) return h.init_ok;
    h.init_tried = true;
    DeviceData& dd = *h.dev;
    const DeviceDispatch& d = dd.d;
    VkDevice dev = dd.device;
    auto module = [&](const uint32_t* code, size_t bytes, VkShaderModule* out) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = bytes;
        ci.pCode = code;
        return d.CreateShaderModule(dev, &ci, nullptr, out) == VK_SUCCESS;
    };
    if (!module(kCameraMotionSpv, sizeof(kCameraMotionSpv), &h.motion_sm) || !module(kCopyTestSpv, sizeof(kCopyTestSpv), &h.copy_sm)) {
        h.SetReason("Could not create the layer's shaders.");
        return false;
    }
    {
        VkDescriptorSetLayoutBinding b[3] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = 3;
        ci.pBindings = b;
        if (d.CreateDescriptorSetLayout(dev, &ci, nullptr, &h.motion_dsl) != VK_SUCCESS) return false;
        b[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; // copy test: input, output, motion (mode 3)
        if (d.CreateDescriptorSetLayout(dev, &ci, nullptr, &h.copy_dsl) != VK_SUCCESS) return false;
    }
    {
        VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        ci.setLayoutCount = 1;
        ci.pSetLayouts = &h.motion_dsl;
        if (d.CreatePipelineLayout(dev, &ci, nullptr, &h.motion_pl) != VK_SUCCESS) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
        ci.pSetLayouts = &h.copy_dsl;
        ci.pushConstantRangeCount = 1;
        ci.pPushConstantRanges = &pc;
        if (d.CreatePipelineLayout(dev, &ci, nullptr, &h.copy_pl) != VK_SUCCESS) return false;
    }
    auto pipeline = [&](VkShaderModule sm, VkPipelineLayout pl, VkPipeline* out) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr};
        ci.layout = pl;
        return d.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, out) == VK_SUCCESS;
    };
    if (!pipeline(h.motion_sm, h.motion_pl, &h.motion_pipe) || !pipeline(h.copy_sm, h.copy_pl, &h.copy_pipe)) {
        h.SetReason("Could not create the layer's compute pipelines.");
        return false;
    }
    {
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.magFilter = ci.minFilter = VK_FILTER_NEAREST;
        ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ci.maxLod = 0.f;
        if (d.CreateSampler(dev, &ci, nullptr, &h.sampler) != VK_SUCCESS) return false;
    }
    {
        VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128},
                                         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 64}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        ci.maxSets = 128;
        ci.poolSizeCount = 3;
        ci.pPoolSizes = sizes;
        if (d.CreateDescriptorPool(dev, &ci, nullptr, &h.pool) != VK_SUCCESS) return false;
    }
    {
        // NeuralAlias Sharpening: the picture after DLSS, the scene depth, and the sharpened picture.
        VkDescriptorSetLayoutBinding b[3] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 3;
        li.pBindings = b;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 48};
        VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pi.setLayoutCount = 1;
        pi.pSetLayouts = &h.sharp_dsl;
        pi.pushConstantRangeCount = 1;
        pi.pPushConstantRanges = &pc;
        const char* why = nullptr;
        if (dd.props.limits.maxPushConstantsSize < 48) why = "this GPU takes fewer than 48 bytes of push constants";
        else if (!module(kSharpenSpv, sizeof(kSharpenSpv), &h.sharp_sm)) why = "its shader was refused";
        else if (d.CreateDescriptorSetLayout(dev, &li, nullptr, &h.sharp_dsl) != VK_SUCCESS || d.CreatePipelineLayout(dev, &pi, nullptr, &h.sharp_pl) != VK_SUCCESS)
            why = "its layouts could not be made";
        else if (!pipeline(h.sharp_sm, h.sharp_pl, &h.sharp_pipe)) why = "its compute pipeline could not be made";
        h.sharp_ok = !why;
        if (why) Log("sharpening: off for this run, %s. DLAA is not affected.", why);
    }
    {
        // The shaders method's pass: the scene colour and depth in, the kept pixels out. Its own switch, like sharpening.
        VkDescriptorSetLayoutBinding b[4] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 4;
        li.pBindings = b;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
        VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pi.setLayoutCount = 1;
        pi.pSetLayouts = &h.fold_dsl;
        pi.pushConstantRangeCount = 1;
        pi.pPushConstantRanges = &pc;
        const char* why = nullptr;
        if (!FormatHas(dd, VK_FORMAT_R32_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) why = "this graphics card cannot write a one-number picture for the kept depth";
        else if (!module(kFoldSpv, sizeof(kFoldSpv), &h.fold_sm)) why = "its shader was refused";
        else if (d.CreateDescriptorSetLayout(dev, &li, nullptr, &h.fold_dsl) != VK_SUCCESS || d.CreatePipelineLayout(dev, &pi, nullptr, &h.fold_pl) != VK_SUCCESS)
            why = "its layouts could not be made";
        else if (!pipeline(h.fold_sm, h.fold_pl, &h.fold_pipe)) why = "its compute pipeline could not be made";
        h.fold_ok = !why;
        if (why) h.fold_why = why;
    }
    {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = kSlots * kSlotStride;
        ci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        if (d.CreateBuffer(dev, &ci, nullptr, &h.ring) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        d.GetBufferMemoryRequirements(dev, h.ring, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (ai.memoryTypeIndex == ~0u) {
            ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            h.ring_coherent = false;
        }
        if (ai.memoryTypeIndex == ~0u || d.AllocateMemory(dev, &ai, nullptr, &h.ring_mem) != VK_SUCCESS) return false;
        if (d.BindBufferMemory(dev, h.ring, h.ring_mem, 0) != VK_SUCCESS) return false;
        void* p = nullptr;
        if (d.MapMemory(dev, h.ring_mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) return false;
        h.ring_ptr = static_cast<uint8_t*>(p);
        std::memset(h.ring_ptr, 0, kSlots * kSlotStride);
    }
    h.init_ok = true;
    return true;
}



void FreeRetired(Host& h, Host::Retired& r)
{
    DeviceData& dd = *h.dev;
    for (auto& ds : r.depth) {
        if (ds.set) dd.d.FreeDescriptorSets(dd.device, h.pool, 1, &ds.set);
        if (ds.sharp_set) dd.d.FreeDescriptorSets(dd.device, h.pool, 1, &ds.sharp_set);
        if (ds.view) dd.d.DestroyImageView(dd.device, ds.view, nullptr);
    }
    if (r.copy_set) dd.d.FreeDescriptorSets(dd.device, h.pool, 1, &r.copy_set);
    FreeImage(dd, &r.input);
    FreeImage(dd, &r.motion);
    FreeImage(dd, &r.output);
    FreeImage(dd, &r.sharp);
    FreeImage(dd, &r.fold_depth);
}

// Frees retired resources whose time has come (all of them when `all`, only once the device is idle).
void ReleaseRetired(Host& h, bool all)
{
    if (h.retired.empty()) return;
    const uint64_t oldest = all ? UINT64_MAX : OldestRecording(*h.dev);
    for (auto it = h.retired.begin(); it != h.retired.end();) {
        if (all || oldest > it->free_at) {
            FreeRetired(h, *it);
            it = h.retired.erase(it);
        } else ++it;
    }
}

// Retires the per-size resources. No device wait here: this runs inside the
// game's command recording, and vkDeviceWaitIdle is not allowed while another
// game thread may be submitting (and would stall the game).
void FreeSizedResources(Host& h)
{
    Host::Retired r;
    r.input = h.input;
    r.motion = h.motion;
    r.output = h.output;
    r.sharp = h.sharp;
    r.copy_set = h.copy_set;
    for (auto& kv : h.depth_sets) r.depth.push_back(kv.second);
    for (auto& kv : h.fold_sets) { // the shaders method's views and sets go the same way
        r.depth.push_back(Host::DepthSet{kv.second.color, kv.second.set, VK_NULL_HANDLE});
        r.depth.push_back(Host::DepthSet{kv.second.depth, VK_NULL_HANDLE, VK_NULL_HANDLE});
    }
    h.fold_sets.clear();
    r.fold_depth = h.fold_depth;
    h.fold_depth = OwnImage{};
    r.free_at = RetireEpoch();
    if (r.input.image || r.motion.image || r.output.image || r.copy_set || !r.depth.empty()) h.retired.push_back(std::move(r));
    h.depth_sets.clear();
    h.copy_set = VK_NULL_HANDLE;
    h.input = h.motion = h.output = h.sharp = OwnImage{};
    h.resources_ok = false;
    h.res_w = h.res_h = h.res_rw = h.res_rh = 0;
    h.res_color_format = VK_FORMAT_UNDEFINED;
}

// `rw` x `rh`: the picture DLSS is given (the small one; the full size for DLAA). `w` x `hgt`: the picture it makes.
// `fold`: the shaders method: the picture DLSS is given is written by the layer's pass (so it can be), and the kept depth goes with it.
bool EnsureSizedResources(Host& h, uint32_t rw, uint32_t rh, uint32_t w, uint32_t hgt, VkFormat color_format, bool fold)
{
    if (h.resources_ok && h.res_w == w && h.res_h == hgt && h.res_rw == rw && h.res_rh == rh && h.res_color_format == color_format && h.res_fold == fold) return true;
    FreeSizedResources(h);
    DeviceData& dd = *h.dev;
    if (!FormatHas(dd, color_format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
        h.SetReason("The scene colour's format cannot be copied and sampled on this GPU.");
        return false;
    }
    if (!FormatHas(dd, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        !FormatHas(dd, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        h.SetReason("This GPU cannot write the layer's motion or output images.");
        return false;
    }
    if (color_format != VK_FORMAT_R16G16B16A16_SFLOAT && !FormatHas(dd, color_format, VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        h.SetReason("The scene colour's format cannot be written back by a blit on this GPU.");
        return false;
    }
    const VkImageUsageFlags made = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (fold && !MakeImage(dd, rw, rh, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, &h.fold_depth)) {
        FreeSizedResources(h);
        h.SetReason("Could not create the kept-depth picture for this size.");
        return false;
    }
    if (!MakeImage(dd, rw, rh, color_format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (fold ? VK_IMAGE_USAGE_STORAGE_BIT : 0), &h.input) ||
        !MakeImage(dd, rw, rh, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, &h.motion) ||
        !MakeImage(dd, w, hgt, VK_FORMAT_R16G16B16A16_SFLOAT, made, &h.output)) {
        FreeSizedResources(h);
        h.SetReason("Could not create the layer's images for this size.");
        return false;
    }
    if (h.sharp_ok && !MakeImage(dd, w, hgt, VK_FORMAT_R16G16B16A16_SFLOAT, made, &h.sharp)) {
        h.sharp = OwnImage{};
        Log("sharpening: no room for its picture at %ux%u; this size goes unsharpened. DLAA is not affected.", w, hgt);
    }
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = h.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &h.copy_dsl;
    if (dd.d.AllocateDescriptorSets(dd.device, &ai, &h.copy_set) != VK_SUCCESS) { FreeSizedResources(h); return false; }
    VkDescriptorImageInfo in{h.sampler, h.input.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo out{VK_NULL_HANDLE, h.output.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mot{h.sampler, h.motion.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w2[3] = {};
    w2[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, h.copy_set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in, nullptr, nullptr};
    w2[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, h.copy_set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &out, nullptr, nullptr};
    w2[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, h.copy_set, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mot, nullptr, nullptr};
    dd.d.UpdateDescriptorSets(dd.device, 3, w2, 0, nullptr);
    h.res_w = w;
    h.res_h = hgt;
    h.res_rw = rw;
    h.res_rh = rh;
    h.res_color_format = color_format;
    h.res_fold = fold;
    h.resources_ok = true;
    Log("resources: DLSS is given %ux%u and makes %ux%u, colour format %d, motion RG32F, output RGBA16F (image handles in/motion/out %llx/%llx/%llx)", rw, rh, w, hgt, static_cast<int>(color_format), (unsigned long long)H(h.input.image), (unsigned long long)H(h.motion.image), (unsigned long long)H(h.output.image));
    return true;
}

// The camera-motion descriptor set for one depth image (made once, never changed while in use).
VkDescriptorSet DepthSetFor(Host& h, VkImage depth, VkFormat fmt)
{
    auto it = h.depth_sets.find(H(depth));
    if (it != h.depth_sets.end()) return it->second.set;
    if (h.depth_sets.size() >= 16) return VK_NULL_HANDLE; // the pool is small: a game rotating more depth buffers than this is refused
    DeviceData& dd = *h.dev;
    Host::DepthSet ds;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = depth;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {static_cast<VkImageAspectFlags>(fmt == VK_FORMAT_R32_SFLOAT ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT), 0, 1, 0, 1}; // R32F: the shaders method's kept depth
    if (dd.d.CreateImageView(dd.device, &vi, nullptr, &ds.view) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = h.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &h.motion_dsl;
    if (dd.d.AllocateDescriptorSets(dd.device, &ai, &ds.set) != VK_SUCCESS) {
        dd.d.DestroyImageView(dd.device, ds.view, nullptr);
        return VK_NULL_HANDLE;
    }
    VkDescriptorImageInfo din{h.sampler, ds.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo mout{VK_NULL_HANDLE, h.motion.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo ub{h.ring, 0, sizeof(SlotParams)};
    VkWriteDescriptorSet w[3] = {};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds.set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &din, nullptr, nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds.set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &mout, nullptr, nullptr};
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds.set, 2, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &ub, nullptr};
    dd.d.UpdateDescriptorSets(dd.device, 3, w, 0, nullptr);
    if (h.sharp_ok && h.sharp.image) {
        ai.pSetLayouts = &h.sharp_dsl;
        if (dd.d.AllocateDescriptorSets(dd.device, &ai, &ds.sharp_set) == VK_SUCCESS) {
            VkDescriptorImageInfo cin{h.sampler, h.output.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo sout{VK_NULL_HANDLE, h.sharp.view, VK_IMAGE_LAYOUT_GENERAL};
            w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds.sharp_set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cin, nullptr, nullptr};
            w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds.sharp_set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &din, nullptr, nullptr};
            w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds.sharp_set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sout, nullptr, nullptr};
            dd.d.UpdateDescriptorSets(dd.device, 3, w, 0, nullptr);
        } else ds.sharp_set = VK_NULL_HANDLE;
    }
    h.depth_sets[H(depth)] = ds;
    return ds.set;
}

// The shaders method's descriptor set for one pair of the game's scene colour and depth: both read pixel by
// pixel, the kept colour (h.input) and kept depth written. Made again whenever the sized pictures are. Under h.mu.
VkDescriptorSet FoldSetFor(Host& h, VkImage color, VkFormat cfmt, VkImage depth, VkFormat dfmt)
{
    const uint64_t key = Mix(H(color), H(depth));
    auto it = h.fold_sets.find(key);
    if (it != h.fold_sets.end()) return it->second.set;
    if (h.fold_sets.size() >= 16) return VK_NULL_HANDLE;
    DeviceData& dd = *h.dev;
    Host::FoldSet fs;
    fs.color_image = color;
    fs.depth_image = depth;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.image = color;
    vi.format = cfmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (dd.d.CreateImageView(dd.device, &vi, nullptr, &fs.color) != VK_SUCCESS) return VK_NULL_HANDLE;
    vi.image = depth;
    vi.format = dfmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = h.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &h.fold_dsl;
    if (dd.d.CreateImageView(dd.device, &vi, nullptr, &fs.depth) != VK_SUCCESS || dd.d.AllocateDescriptorSets(dd.device, &ai, &fs.set) != VK_SUCCESS) {
        dd.d.DestroyImageView(dd.device, fs.color, nullptr);
        if (fs.depth) dd.d.DestroyImageView(dd.device, fs.depth, nullptr);
        return VK_NULL_HANDLE;
    }
    const VkDescriptorImageInfo cin{h.sampler, fs.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, din{h.sampler, fs.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo cout{VK_NULL_HANDLE, h.input.view, VK_IMAGE_LAYOUT_GENERAL}, dout{VK_NULL_HANDLE, h.fold_depth.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[4] = {};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, fs.set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cin, nullptr, nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, fs.set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &din, nullptr, nullptr};
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, fs.set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cout, nullptr, nullptr};
    w[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, fs.set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dout, nullptr, nullptr};
    dd.d.UpdateDescriptorSets(dd.device, 4, w, 0, nullptr);
    h.fold_sets[key] = fs;
    return fs.set;
}

// ---------------------------------------------------------------- Debug menu: DLAA frames, in and out
void Stretch(const DeviceDispatch& d, VkCommandBuffer cb, VkImage src, uint32_t sw, uint32_t sh, VkImage dst, uint32_t dw, uint32_t dh,
             VkImageAspectFlags aspect, VkFilter filter);
void WorldRestoreOne(CbState& cs, VkImage game);
void Barrier(const DeviceDispatch& d, VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
             std::vector<VkImageMemoryBarrier>* out);
void Flush(const DeviceDispatch& d, VkCommandBuffer cb, std::vector<VkImageMemoryBarrier>* bs);
bool MakeHostBuffer(DeviceData& dd, VkDeviceSize size, VkBuffer* buf, VkDeviceMemory* mem)
{
    const DeviceDispatch& d = dd.d;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (d.CreateBuffer(dd.device, &ci, nullptr, buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    d.GetBufferMemoryRequirements(dd.device, *buf, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == ~0u || d.AllocateMemory(dd.device, &ai, nullptr, mem) != VK_SUCCESS || d.BindBufferMemory(dd.device, *buf, *mem, 0) != VK_SUCCESS) {
        d.DestroyBuffer(dd.device, *buf, nullptr);
        if (*mem) d.FreeMemory(dd.device, *mem, nullptr);
        *buf = VK_NULL_HANDLE;
        *mem = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

// Inside the insertion, after DLSS and sharpening: `input` holds what DLAA was given, `result`
// (in transfer-source layout) what goes back to the game. Under h.mu.
void CaptureDlaa(Host& h, CbState& cs, uint32_t rw, uint32_t rh, uint32_t w, uint32_t hh, VkFormat cfmt, VkImage result, double jx, double jy,
                 uint32_t sharpness, uint32_t level)
{
    std::lock_guard<std::mutex> l(g_capture.mu);
    if (!g_capture.dlaa_left || NowSeconds() < g_capture.dlaa_at) return;
    DeviceData& dd = *h.dev;
    const DeviceDispatch& d = dd.d;
    const auto cb = cs.cb;
    const uint32_t in_bpp = na::vkcapture::BytesPerPixel(cfmt);
    Host::Captured c;
    if (!in_bpp || !MakeHostBuffer(dd, VkDeviceSize(rw) * rh * in_bpp, &c.in, &c.in_mem) || !MakeHostBuffer(dd, VkDeviceSize(w) * hh * 8, &c.out, &c.out_mem)) {
        if (c.in) { d.DestroyBuffer(dd.device, c.in, nullptr); d.FreeMemory(dd.device, c.in_mem, nullptr); }
        g_capture.refused = in_bpp ? "Not enough memory for the capture." : "The scene's picture format is not one the capture can save.";
        g_capture.dlaa_left = 0;
        Log("capture: DLAA frames stopped: %s (format %d, %ux%u)", g_capture.refused.c_str(), static_cast<int>(cfmt), w, hh);
        return;
    }
    VkEventCreateInfo info{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if (d.CreateEvent(dd.device, &info, nullptr, &c.done) != VK_SUCCESS) {
        d.DestroyBuffer(dd.device, c.in, nullptr); d.FreeMemory(dd.device, c.in_mem, nullptr);
        d.DestroyBuffer(dd.device, c.out, nullptr); d.FreeMemory(dd.device, c.out_mem, nullptr);
        g_capture.refused = "The capture could not obtain a GPU completion event."; g_capture.dlaa_left = 0; return;
    }
    std::vector<VkImageMemoryBarrier> bs;
    Barrier(d, cb, h.input.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
    Flush(d, cb, &bs);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {rw, rh, 1};
    d.CmdCopyImageToBuffer(cb, h.input.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.in, 1, &region);
    region.imageExtent = {w, hh, 1};
    d.CmdCopyImageToBuffer(cb, result, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.out, 1, &region);
    Barrier(d, cb, h.input.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
    Flush(d, cb, &bs);
    c.w = w;
    c.h = hh;
    c.in_w = rw;
    c.in_h = rh;
    c.in_format = cfmt;
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
    d.CmdSetEvent(cb, c.done, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    c.owner = cs.insertion_owner;
    char name[48], meta[200];
    std::snprintf(name, sizeof name, "dlaa-%03u", ++g_capture.dlaa_recorded);
    c.stem = g_capture.dir / name;
    std::snprintf(meta, sizeof meta, "frame %llu, level %s (%ux%u to %ux%u), jitter %.4f %.4f pixels, sharpening %u, DLSS preset %u",
                  static_cast<unsigned long long>(h.frame + 1), LevelName(level), rw, rh, w, hh, jx, jy, sharpness, DlssPresetNow());
    c.meta = meta;
    h.captured.push_back(std::move(c));
    --g_capture.dlaa_left;
    ++g_capture.dlaa_pending;
}

// Captured frames whose command buffer has certainly run go to the background writer. Under h.mu.
void SaveCaptured(Host& h, bool all)
{
    DeviceData& dd = *h.dev;
    const DeviceDispatch& d = dd.d;
    for (auto it = h.captured.begin(); it != h.captured.end();) {
        if (!all && !it->owner.expired()) { ++it; continue; }
        const bool completed = d.GetEventStatus(dd.device, it->done) == VK_EVENT_SET;
        if (!completed) Log("capture: discarded an unexecuted recording, no files written for it");
        const struct { VkDeviceMemory mem; VkFormat format; const char* tail; const char* what; } parts[2] = {
            {it->in_mem, it->in_format, "-in", "What DLAA was given"}, {it->out_mem, VK_FORMAT_R16G16B16A16_SFLOAT, "-out", "What went back to the game (after sharpening)"}};
        if (completed) for (const auto& part : parts) {
            const bool in = part.mem == it->in_mem;
            void* mapped = nullptr;
            if (d.MapMemory(dd.device, part.mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) continue;
            na::vkcapture::Job job;
            job.stem = it->stem;
            job.stem += part.tail;
            job.w = in ? it->in_w : it->w;
            job.h = in ? it->in_h : it->h;
            job.format = part.format;
            job.meta = std::string(part.what) + "; " + it->meta;
            const size_t bytes = static_cast<size_t>(job.w) * job.h * na::vkcapture::BytesPerPixel(part.format);
            job.bytes.assign(static_cast<const uint8_t*>(mapped), static_cast<const uint8_t*>(mapped) + bytes);
            d.UnmapMemory(dd.device, part.mem);
            na::vkcapture::Writer::Get().Add(std::move(job));
        }
        d.DestroyEvent(dd.device, it->done, nullptr);
        d.DestroyBuffer(dd.device, it->in, nullptr);
        d.FreeMemory(dd.device, it->in_mem, nullptr);
        d.DestroyBuffer(dd.device, it->out, nullptr);
        d.FreeMemory(dd.device, it->out_mem, nullptr);
        it = h.captured.erase(it);
        std::lock_guard<std::mutex> l(g_capture.mu);
        if (g_capture.dlaa_pending) --g_capture.dlaa_pending;
        if (!g_capture.dlaa_pending && !g_capture.dlaa_left) Log("capture: DLAA frames handed to the writer, folder %s", g_capture.dir.u8string().c_str());
    }
}

// ---------------------------------------------------------------- camera bytes
// Host pointer of a buffer range, if the game can write it from the CPU (mapped
// directly, or the source of a buffer copy into it this frame). Under g_obj_mu (shared).
uint8_t* HostBytes(Host& h, VkBuffer buf, VkDeviceSize off, VkDeviceSize size, VkDeviceMemory* mem_out, VkDeviceSize* mem_off_out)
{
    for (int hop = 0; hop < 2; ++hop) {
        auto bt = g_buffers.find(H(buf));
        if (bt == g_buffers.end()) return nullptr;
        auto mt = g_mems.find(H(bt->second.mem));
        if (mt != g_mems.end() && mt->second.mapped) {
            const VkDeviceSize at = bt->second.mem_offset + off;
            if (at >= mt->second.map_offset && at + size <= mt->second.map_offset + mt->second.map_size) {
                *mem_out = bt->second.mem;
                *mem_off_out = at;
                return mt->second.mapped + (at - mt->second.map_offset);
            }
        }
        // Device-local: follow the latest copy that covers the range.
        auto ct = h.copies.find(H(buf));
        if (ct == h.copies.end()) return nullptr;
        bool moved = false;
        for (auto c = ct->second.rbegin(); c != ct->second.rend(); ++c) {
            if (off >= c->dst_off && off + size <= c->dst_off + c->size) {
                off = c->src_off + (off - c->dst_off);
                buf = c->src;
                moved = true;
                break;
            }
        }
        if (!moved) return nullptr;
    }
    return nullptr;
}

bool CandidateBytes(Host& h, Id id, std::vector<uint8_t>* out) // under h.mu
{
    if (auto pt = h.push_bytes.find(id); pt != h.push_bytes.end()) { *out = pt->second; return true; }
    if (auto ut = h.update_bytes.find(id); ut != h.update_bytes.end()) { *out = ut->second; return true; }
    std::shared_lock<std::shared_mutex> l(g_obj_mu);
    auto it = g_ubo_ids.find(id);
    if (it == g_ubo_ids.end()) return false;
    const VkDeviceSize n = std::min<VkDeviceSize>(it->second.range, kMaxCamBytes);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize mo = 0;
    const uint8_t* p = HostBytes(h, it->second.buffer, it->second.offset, n, &mem, &mo);
    if (!p) return false;
    out->assign(p, p + n);
    return true;
}

// The camera for this frame (under h.mu). Re-reads the learned block, else searches the candidates.
bool CameraNow(Host& h, CameraPick* out)
{
    const Selection& s = h.model.Current();
    std::vector<uint8_t> bytes;
    if (s.camera_cb && h.camera.found) {
        if (CandidateBytes(h, s.camera_cb, &bytes)) {
            if (na::native11::CheckLearned(bytes, h.camera, out)) return true;
            const CameraPick p = na::native11::FindCamera(bytes, h.frame + 1);
            if (p.found) { h.camera = p; *out = p; return true; }
        }
        Log("camera: the learned camera block no longer holds a camera; searching again");
        h.camera = CameraPick{};
        h.model.SetCamera(0, -1);
    }
    for (const auto& c : h.model.CameraCandidates(kMaxCandidates)) {
        if (!CandidateBytes(h, c.first, &bytes)) continue;
        const CameraPick p = na::native11::FindCamera(bytes, h.frame + 1);
        if (!p.found) continue;
        h.camera = p;
        h.model.SetCamera(c.first, c.second);
        h.tracker_reset = true;
        Log("camera: found in %s (slot %d) at byte %llu (%s, inverse %+lld bytes, %s depth)",
            c.second == 0 ? "push constants" : "a vertex uniform buffer", c.second, static_cast<unsigned long long>(p.offset),
            p.layout == na::camera::Layout::RowMajor ? "row-major" : "column-major", static_cast<long long>(p.inverse_delta),
            p.reversed ? "reversed" : "standard");
        *out = p;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- recording DLSS into the game's command buffer
void Barrier(const DeviceDispatch& d, VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
             std::vector<VkImageMemoryBarrier>* out)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    out->push_back(b);
    (void)d;
    (void)cb;
}
void Flush(const DeviceDispatch& d, VkCommandBuffer cb, std::vector<VkImageMemoryBarrier>* bs)
{
    if (bs->empty()) return;
    d.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                         static_cast<uint32_t>(bs->size()), bs->data());
    bs->clear();
}

// NGX Vulkan, once per device. Under h.mu. Tried when the swap chain is made
// (outside any frame), so the first DLSS frame does not pay for it.
void TryInitDlss(Host& h)
{
    if (h.dlss_tried || Cfg().copy_test) return;
    h.dlss_tried = true;
    DeviceData& dd = *h.dev;
    if (!dd.ngx_features) { h.SetReason("DLSS needs buffer device addresses and shader storage writes on this device."); Log("dlss: %s", h.stats.reason); return; }
    const std::filesystem::path data = StateDir() / "ngx";
    std::error_code ec;
    std::filesystem::create_directories(data, ec);
    const std::wstring data_w = data.wstring(), dll_w = ModuleDir().wstring();
    if (const char* why = h.dlss.Init(dd.inst->instance, dd.phys, dd.device, dd.inst->gipa, dd.gdpa, data_w.c_str(), dll_w.c_str())) {
        Log("dlss: %s", why);
        h.SetReason(why);
    } else {
        h.dlss_ok = true;
        Log("dlss: NGX Vulkan ready");
    }
}

// Records DLSS (or the copy test) right before the game's read of `color`.
// `color_layout` is the colour's exact layout at this point. Returns true if recorded.
bool RecordInsert(CbState& cs, VkImage color, VkImageLayout color_layout)
{
    DeviceData& dd = *cs.dev;
    Host* hp = HostOf(&dd);
    if (!hp) return false;
    Host& h = *hp;
    const DeviceDispatch& d = dd.d;
    std::lock_guard<std::mutex> l(h.mu);
    if (cs.simultaneous) { h.SetReason("Simultaneous command-buffer reuse cannot own one camera-motion slot."); return false; }
    cs.UsesResources();
    if (h.insert_frame == h.frame) { // a second command list matched in the same frame: DLSS runs once per frame
        if (++h.extra_points <= 5 || h.extra_points % 600 == 0)
            Log("point: a second place in frame %llu matched the DLSS point and was left alone (%llu times)", static_cast<unsigned long long>(h.frame + 1),
                static_cast<unsigned long long>(h.extra_points));
        return false;
    }
    ++h.stats.recorded_inserts;
    const Selection sel = h.model.Current();
    VkImage depth = cs.last_scene_depth ? cs.last_scene_depth : h.last_scene_depth.load();
    VkFormat cfmt = VK_FORMAT_UNDEFINED, dfmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, hh = 0;
    VkImageLayout depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool color_ok = false, color_sampled = false, depth_ok = false, depth_stencil = false;
    {
        std::shared_lock<std::shared_mutex> ol(g_obj_mu);
        const ImageInfo* ci = ImageOf(color);
        const ImageInfo* di = depth ? ImageOf(depth) : nullptr;
        if (ci && ci->samples == VK_SAMPLE_COUNT_1_BIT && (ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && (ci->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            color_ok = true;
            color_sampled = (ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
            cfmt = ci->format;
            w = ci->w;
            hh = ci->h;
        }
        if (di && di->samples == VK_SAMPLE_COUNT_1_BIT && (di->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && di->w == w && di->h == hh) {
            depth_ok = true;
            dfmt = di->format;
            depth_stencil = di->stencil;
            depth_layout = static_cast<VkImageLayout>(di->layout.load());
        }
    }
    if (!color_ok) { ++h.stats.refused; h.SetReason("The scene colour is multisampled or could not be given copy access (it was made before the layer saw it)."); return false; }
    if (!depth_ok) { ++h.stats.refused; h.SetReason("The scene depth is not known here, is multisampled, or cannot be sampled."); return false; }
    if (color_layout == VK_IMAGE_LAYOUT_UNDEFINED || depth_layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        ++h.stats.refused;
        h.SetReason("The layout of the scene colour or depth is not known at the DLSS point.");
        return false;
    }
    if (!h.camera_known) { ++h.stats.no_camera; h.SetReason("No camera matrix (with its inverse) was found in the scene's uniform buffers or push constants yet."); return false; }
    // The world drawn small this frame: DLSS is given the layer's small colour and depth and makes the
    // full-size picture, which goes into the game's own colour as before.
    Twin* tc = nullptr;
    Twin* td = nullptr;
    {
        std::shared_lock<std::shared_mutex> wl(h.world.mu);
        const uint64_t now = h.world.frame.load(std::memory_order_relaxed);
        auto ct = h.world.twins.find(H(color));
        auto dt = h.world.twins.find(H(depth));
        if (ct != h.world.twins.end() && ct->second->live_frame.load(std::memory_order_relaxed) == now) tc = ct->second.get();
        if (dt != h.world.twins.end() && dt->second->live_frame.load(std::memory_order_relaxed) == now) td = dt->second.get();
    }
    if (tc && !td) { // the colour is small but the depth is not: the picture is first brought to full size, then treated as ever
        WorldRestoreOne(cs, color);
        tc = nullptr;
    }
    const bool smaller = tc && td;
    if (!InitResources(h)) { ++h.stats.failed; return false; }
    // The shaders method this frame (published with the jitter the draws carried): one pixel of each block is
    // kept from the full-size colour and depth; DLSS is given those and makes the full-size picture.
    uint32_t fold = smaller || !g_user_on.load(std::memory_order_relaxed) ? 0u : g_fold_pub.load(std::memory_order_relaxed);
    const na::fold::Block blk = na::fold::BlockFor(fold == 2 ? na::fold::Mode::Performance : fold ? na::fold::Mode::Quality : na::fold::Mode::Off);
    if (fold) {
        const char* why = nullptr;
        if (!h.fold_ok) why = h.fold_why ? h.fold_why : "its pass could not be made";
        else if (!color_sampled) why = "the scene's colour picture cannot be read pixel by pixel (made before the layer could ask, or its format cannot be)";
        else if (w / blk.x < 16 || hh / blk.y < 16) why = "the picture is too small";
        if (why) { // it cannot run on this picture: this frame is DLAA, and the plan stops asking for it (the log says why)
            h.fold_why = why;
            fold = 0;
        }
    }
    const uint32_t rw = smaller ? tc->w : fold ? na::fold::Folded(w, blk.x) : w, rh = smaller ? tc->h : fold ? na::fold::Folded(hh, blk.y) : hh;
    const uint32_t level = smaller ? tc->level : fold;
    const VkFormat ifmt = fold ? VK_FORMAT_R16G16B16A16_SFLOAT : cfmt; // the picture DLSS is given: the game's format, or the kept pixels'
    if (!EnsureSizedResources(h, rw, rh, w, hh, ifmt, fold != 0)) { ++h.stats.failed; return false; }
    const VkDescriptorSet fold_set = fold ? FoldSetFor(h, color, cfmt, depth, dfmt) : VK_NULL_HANDLE;
    if (fold && !fold_set) { ++h.stats.refused; h.SetReason("Could not bind the scene's pictures for the shaders method."); return false; }
    const VkImage dimg = smaller ? td->image : fold ? h.fold_depth.image : depth;
    const VkImageLayout dlayout = smaller ? static_cast<VkImageLayout>(td->layout.load()) : depth_layout;
    const VkFormat gdfmt = dfmt; // the game's depth format
    if (fold) dfmt = VK_FORMAT_R32_SFLOAT;
    const VkDescriptorSet dset = DepthSetFor(h, dimg, dfmt);
    if (!dset) { ++h.stats.refused; h.SetReason("Could not bind the scene depth for camera motion."); return false; }
    const bool copy_test = Cfg().copy_test != 0;
    if (!copy_test && !h.dlss_ok) {
        TryInitDlss(h); // normally done already when the swap chain was made
        if (!h.dlss_ok) { ++h.stats.failed; return false; }
    }

    // The slot: this insertion's jitter and size; its camera motion is filled at submit.
    uint32_t si = h.next_slot % kSlots;
    for (uint32_t n = 0; !h.slots[si].owner.expired(); ++n) {
        if (n + 1 == kSlots) { ++h.stats.refused; h.SetReason("All camera-motion slots belong to executable command buffers."); return false; }
        si = (si + 1) % kSlots;
    }
    h.next_slot = si + 1;
    if (!cs.insertion_owner) cs.insertion_owner = std::make_shared<int>(0);
    Slot& slot = h.slots[si];
    slot = Slot{};
    slot.owner = cs.insertion_owner;
    slot.frame = h.frame;
    slot.w = rw;
    slot.h = rh;
    slot.y_down = h.scene_y_down;
    // Jitter only when it can really be written into the scene's camera: DLSS must
    // never be told a jitter the picture does not have.
    // Switched off in the menu: the spot is still found and counted the same way (so switching
    // back on is immediate), but no jitter goes into the camera and nothing is recorded here: the
    // game's picture is its own, bit for bit.
    const bool off = !g_user_on.load(std::memory_order_relaxed);
    slot.off = off;
    // The sample is the one this frame's scene draws carried through their viewports (SyncViewports).
    slot.raster_w = fold ? w : rw;
    slot.raster_h = fold ? hh : rh;
    if (!off && g_vpj_applied_frame.load(std::memory_order_acquire) == g_vpj_frame.load(std::memory_order_relaxed)) {
        float jx = 0, jy = 0;
        UnpackSample(g_vpj_sample.load(std::memory_order_relaxed), &jx, &jy);
        slot.jx = jx;
        slot.jy = jy;
        slot.jittered = true;
    }
    // What DLSS is told: the sample itself, or under the shaders method the kept pixel's own (DX: fold_pass DeclaredJitter).
    slot.djx = fold ? na::fold::DeclaredJitter(blk.x, blk.x - 1, static_cast<float>(slot.jx)) : slot.jx;
    slot.djy = fold ? na::fold::DeclaredJitter(blk.y, blk.y - 1, static_cast<float>(slot.jy)) : slot.jy;
    if (fold && !slot.jittered) slot.djx = slot.djy = 0;
    ++h.insert_counter;
    {
        SlotParams p{};
        const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        std::memcpy(p.reproject, id, sizeof(id));
        p.size[0] = rw;
        p.size[1] = rh;
        std::memcpy(h.ring_ptr + si * kSlotStride, &p, sizeof(p)); // zero motion until the submit fills it
    }
    h.pending.push_back(si);
    if (h.pending.size() > kSlots / 2) h.pending.pop_front();

    if (off) {
        h.reset_pending = true; // DLSS's history is stale when it comes back on
        RecEvent e;
        e.t = RecEvent::Insert;
        e.a = si;
        cs.ev.push_back(e);
        ++cs.inserts;
        h.insert_frame = h.frame;
        return true;
    }

    // ---- commands
    const VkImageAspectFlags daspect = VK_IMAGE_ASPECT_DEPTH_BIT | (depth_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    std::vector<VkImageMemoryBarrier> bs;
    const VkImageLayout tclayout = smaller ? static_cast<VkImageLayout>(tc->layout.load()) : VK_IMAGE_LAYOUT_UNDEFINED;
    // Where the game's colour is while it is read: copied from, or under the shaders method read pixel by pixel.
    const VkImageLayout cread = fold ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    // The game's own depth is read only by the shaders method's pass; otherwise the depth DLSS gets is read (the game's, or the small twin).
    const VkImage dread = fold ? depth : dimg;
    VkImageCopy cp{};
    cp.srcSubresource = cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    Barrier(d, cs.cb, color, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, cread, &bs);
    if (smaller) Barrier(d, cs.cb, tc->image, VK_IMAGE_ASPECT_COLOR_BIT, tclayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
    if (dlayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        Barrier(d, cs.cb, dread, daspect, dlayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
    Barrier(d, cs.cb, h.input.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, fold ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bs);
    if (fold) Barrier(d, cs.cb, h.fold_depth.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, &bs);
    Barrier(d, cs.cb, h.motion.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, &bs);
    Barrier(d, cs.cb, h.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, &bs);
    Flush(d, cs.cb, &bs);
    if (fold) {
        d.CmdBindPipeline(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.fold_pipe);
        d.CmdBindDescriptorSets(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.fold_pl, 0, 1, &fold_set, 0, nullptr);
        const uint32_t pc[6] = {rw, rh, blk.x, blk.y, blk.x - 1, blk.y - 1}; // the kept pixel is the last of each block (fold_shading.hpp Pick)
        d.CmdPushConstants(cs.cb, h.fold_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
        d.CmdDispatch(cs.cb, (rw + 7) / 8, (rh + 7) / 8, 1);
        Barrier(d, cs.cb, h.input.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
        Barrier(d, cs.cb, h.fold_depth.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
    } else {
        cp.extent = {rw, rh, 1};
        d.CmdCopyImage(cs.cb, smaller ? tc->image : color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, h.input.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        Barrier(d, cs.cb, h.input.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
    }
    cp.extent = {w, hh, 1};
    if (smaller && tclayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
        Barrier(d, cs.cb, tc->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tclayout, &bs);
    Flush(d, cs.cb, &bs);

    // Camera motion.
    d.CmdBindPipeline(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.motion_pipe);
    const uint32_t dyn = si * kSlotStride;
    d.CmdBindDescriptorSets(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.motion_pl, 0, 1, &dset, 1, &dyn);
    d.CmdDispatch(cs.cb, (rw + 7) / 8, (rh + 7) / 8, 1);
    ++h.stats.motion_dispatches;
    Barrier(d, cs.cb, h.motion.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
    Flush(d, cs.cb, &bs);

    bool ok = Cfg().copy_test != 4; // deterministic evaluator rejection in the off-game fixture
    if (!ok) { ++h.stats.failed; h.SetReason("The fixture evaluator rejected this frame."); }
    if (copy_test) {
        d.CmdBindPipeline(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.copy_pipe);
        d.CmdBindDescriptorSets(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.copy_pl, 0, 1, &h.copy_set, 0, nullptr);
        const uint32_t pc[3] = {w, hh, Cfg().copy_test}; // the stand-in reads the picture it is given by position 0..1, so a small one is stretched
        d.CmdPushConstants(cs.cb, h.copy_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
        d.CmdDispatch(cs.cb, (w + 7) / 8, (hh + 7) / 8, 1);
    } else {
        na::bridge::FrameRecord rec;
        rec.source_frame = h.frame;
        rec.render_w = rw;
        rec.render_h = rh;
        rec.output_w = w;
        rec.output_h = hh;
        rec.mode = static_cast<uint32_t>(level == 1 ? na::bridge::Mode::Quality : level == 3 ? na::bridge::Mode::Balanced
                                         : level == 2 ? na::bridge::Mode::Performance : na::bridge::Mode::DLAA);
        rec.preset = DlssPresetNow();
        if (h.last_rw != rw) { // another size: DLSS starts over (DX: a level change begins a new history)
            if (h.last_rw) Log("dlss: the picture it is given is now %ux%u (%s); a new history starts on this frame", rw, rh, LevelName(level));
            h.last_rw = rw;
            h.reset_pending = true;
        }
        if (h.preset_used != rec.preset) { // a new model starts without the old one's history
            Log("dlss: effective Vulkan model %u (%s)", rec.preset, h.preset_used ? "model change" : "first evaluation");
            h.preset_used = rec.preset;
            h.reset_pending = true;
        }
        rec.jitter_x = static_cast<float>(slot.djx);
        rec.jitter_y = static_cast<float>(slot.djy);
        rec.flags = na::bridge::kCameraMotion | na::bridge::kAutoExposure;
        if (IsFloatFormat(cfmt)) rec.flags |= na::bridge::kHdr;
        if (h.camera.reversed) rec.flags |= na::bridge::kDepthInverted;
        if (h.reset_pending) rec.flags |= na::bridge::kReset;
        na::vk::DlssResources r;
        r.color = {h.input.image, h.input.view, ifmt, rw, rh, VK_IMAGE_ASPECT_COLOR_BIT};
        r.depth = {dimg, h.depth_sets[H(dimg)].view, dfmt, rw, rh, static_cast<VkImageAspectFlags>(fold ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT)};
        r.motion = {h.motion.image, h.motion.view, VK_FORMAT_R32G32_SFLOAT, rw, rh, VK_IMAGE_ASPECT_COLOR_BIT};
        r.output = {h.output.image, h.output.view, VK_FORMAT_R16G16B16A16_SFLOAT, w, hh, VK_IMAGE_ASPECT_COLOR_BIT};
        if (const char* why = h.dlss.Evaluate(cs.cb, r, rec, na::bridge::SessionLimits{rw, rh, w, hh}, cs.features)) {
            ++h.stats.failed;
            h.SetReason(why);
            ok = false;
        }
    }
    h.since_restart = h.reset_pending || !ok ? 0u : h.since_restart + 1u;
    h.reset_pending = !ok;

    // NeuralAlias Sharpening, on the picture DLSS made: the DX11/DX12 pass with the same numbers
    // (live_dlaa.cpp, sharpen_dispatch). The slider is read here, every frame: no restart.
    VkImage result = h.output.image;
    const uint32_t percent = (std::min)(g_sharpness.load(std::memory_order_relaxed), 100u);
    const uint32_t strength = na::settings::SharpenStrength(percent);
    const VkDescriptorSet sharp_set = h.depth_sets[H(dimg)].sharp_set;
    const bool sharpen = ok && strength && h.sharp_ok && h.sharp.image && sharp_set && Cfg().copy_test != 3; // 3: a test reads raw motion values
    if (h.sharp_logged != percent) {
        h.sharp_logged = percent;
        Log("sharpening: slider %u (strength %u of %u)%s", percent, strength, na::settings::kMaxSharpenStrength,
            sharpen ? "" : !strength ? ": nothing is sharpened at 0" : !ok ? ": waits for DLSS" : ": cannot run here (see the earlier sharpening line)");
    }
    if (sharpen) {
        const uint32_t pcnt = (std::min)(strength, na::settings::kMaxSharpenStrength);
        // The DX11/DX12 numbers (sharpen_pipeline.cpp, Record): RCAS's own strength at 100 of 150, doubling every 50, the
        // last third with 30 % more and the halo limits opening. Stock RCAS (Debug menu) has AMD's own scale instead.
        const bool stock = g_sharpen_stock.load(std::memory_order_relaxed) != 0;
        const float upper = pcnt > 100 ? static_cast<float>(pcnt - 100) / 50.0f : 0.0f;
        const float detail_gain = stock ? std::exp2(-2.0f * static_cast<float>(na::settings::kMaxSharpenStrength - pcnt) / na::settings::kMaxSharpenStrength)
                                        : std::exp2((static_cast<float>(pcnt) - 100.0f) / 50.0f) * (1.0f + 0.30f * upper * upper);
        const float halo_open = 0.5f * upper;
        const float color_strength = stock ? 0.0f : static_cast<float>(pcnt) / na::settings::kMaxSharpenStrength; // stock: none of our colour
        // The picture goes back into the game's own format: a format that holds 0..1 keeps the pass inside it.
        const bool unorm = !IsFloatFormat(cfmt);
        float max_output = 65504.0f; // the sharpened picture is RGBA16F
        if (cfmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32) max_output = 64512.0f;
        uint32_t constants[12] = {0, w, hh, 0, 1u, h.camera.reversed ? 1u : 0u, rw, rh, 0, unorm ? 1u : 0u, 0, stock ? 1u : 0u};
        std::memcpy(&constants[0], &max_output, sizeof(max_output));
        std::memcpy(&constants[3], &halo_open, sizeof(halo_open));
        std::memcpy(&constants[8], &color_strength, sizeof(color_strength));
        std::memcpy(&constants[10], &detail_gain, sizeof(detail_gain));
        Barrier(d, cs.cb, h.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &bs);
        Barrier(d, cs.cb, h.sharp.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, &bs);
        Flush(d, cs.cb, &bs);
        d.CmdBindPipeline(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.sharp_pipe);
        d.CmdBindDescriptorSets(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, h.sharp_pl, 0, 1, &sharp_set, 0, nullptr);
        d.CmdPushConstants(cs.cb, h.sharp_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), constants);
        d.CmdDispatch(cs.cb, (w + 15) / 16, (hh + 15) / 16, 1);
        result = h.sharp.image;
        ++h.stats.sharpened;
    }
    h.stats.sharpness = percent;

    // Write back (only when DLSS recorded), then restore the game's layouts.
    if (!sharpen) Barrier(d, cs.cb, h.output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
    else Barrier(d, cs.cb, h.sharp.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
    Barrier(d, cs.cb, color, VK_IMAGE_ASPECT_COLOR_BIT, cread, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bs);
    Flush(d, cs.cb, &bs);
    if (ok) CaptureDlaa(h, cs, rw, rh, w, hh, ifmt, result, slot.djx, slot.djy, sharpen ? percent : 0, level);
    if (ok) {
        if (cfmt == VK_FORMAT_R16G16B16A16_SFLOAT) {
            d.CmdCopyImage(cs.cb, result, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        } else {
            VkImageBlit bl{};
            bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = bl.dstOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(hh), 1};
            d.CmdBlitImage(cs.cb, result, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                           VK_FILTER_NEAREST);
        }
    } else if (fold) {
        // Nothing from DLSS: the game's full-size colour was only read, so it still holds this frame.
    } else if (!smaller) {
        // The original full-size colour was only read. Preserve it on evaluator failure.
    } else {
        // Nothing from DLSS: the small picture is stretched to full size, so the game still shows this frame.
        Barrier(d, cs.cb, h.input.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
        Flush(d, cs.cb, &bs);
        Stretch(d, cs.cb, h.input.image, rw, rh, color, w, hh, VK_IMAGE_ASPECT_COLOR_BIT, tc->filter);
    }
    Barrier(d, cs.cb, color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, color_layout, &bs);
    if (dlayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        Barrier(d, cs.cb, dread, daspect, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dlayout, &bs);
    Flush(d, cs.cb, &bs);
    slot.evaluated = ok;
    slot.level = level;
    slot.method = smaller ? 1 : fold ? 2 : 0;
    (void)gdfmt;
    if (smaller) { // the game's full-size colour now holds this frame: it no longer waits for its twin
        for (auto it = cs.world_dirty.begin(); it != cs.world_dirty.end(); ++it)
            if (it->game == color) { cs.world_dirty.erase(it); break; }
    }

    // The game's compute bindings and push constants, as they were.
    if (cs.comp_pipe) d.CmdBindPipeline(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, cs.comp_pipe);
    for (uint32_t i = 0; i < kMaxSets; ++i) {
        const SetBind& b = cs.comp_sets[i];
        if (b.set) d.CmdBindDescriptorSets(cs.cb, VK_PIPELINE_BIND_POINT_COMPUTE, b.layout, i, 1, &b.set, static_cast<uint32_t>(b.dyn.size()), b.dyn.data());
    }
    for (const auto& p : cs.pushes)
        d.CmdPushConstants(cs.cb, p.layout, p.stages, p.offset, static_cast<uint32_t>(p.bytes.size()), p.bytes.data());

    RecEvent e;
    e.t = RecEvent::Insert;
    e.a = si;
    cs.ev.push_back(e);
    ++cs.inserts;
    h.insert_frame = h.frame;
    (void)sel;
    return true;
}

// ---------------------------------------------------------------- recording: events
void AddModel(CbState& cs, const Event& e, bool y_down = false)
{
    RecEvent r;
    r.t = RecEvent::Model;
    r.ev = e;
    r.y_down = y_down;
    cs.ev.push_back(r);
}

// The game made `img` readable (a barrier, or the end of a render pass) or reads it now (a copy).
// `layout`: its layout from here until it is used. The read waits in the command buffer for the
// thing that uses the picture (ResolveReads): that is what tells one read from another when
// the command lists are cut in different places every frame, and DLSS is recorded there.
void OnRead(CbState& cs, VkImage img, VkImageLayout layout, uint32_t kind)
{
    Id cls = 0;
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        if (const ImageInfo* ii = ImageOf(img)) cls = ii->cls;
    }
    if (!cls || cls != cs.sel_color) return; // only the selected scene colour's reads matter
    for (auto& p : cs.pending_reads)
        if (p.img == img) { p.layout = layout; return; } // still the same read: nothing has used the picture yet
    Host* h = HostOf(cs.dev);
    const VkImage scene = cs.last_scene_color ? cs.last_scene_color : (h ? h->last_scene_color.load() : VK_NULL_HANDLE);
    CbState::PendingRead p;
    p.img = img;
    p.layout = layout;
    p.note.image = H(img);
    p.note.cls = cls;
    p.note.reads = cs.color_reads;
    p.note.passes = cs.passes;
    p.note.kind = static_cast<uint8_t>(kind);
    p.note.after_scene = cs.scene_draws != 0;
    p.note.same_image = img == scene;
    p.note.secondary = cs.secondary;
    p.note.first_since_scene = cs.reads_since_scene == 0;
    ++cs.reads_since_scene;
    ++cs.color_reads;
    cs.pending_reads.push_back(p);
}

// The picture's layout changed while a read of it waits (no use in between).
void OnLayoutChange(CbState& cs, VkImage img, VkImageLayout layout)
{
    for (auto& p : cs.pending_reads)
        if (p.img == img) p.layout = layout;
}

// Something uses what was made readable: a pass begins, a copy, a compute dispatch, secondary
// command buffers, or the command buffer ends. Called BEFORE the game's command goes down, so
// DLSS recorded here runs before the use. `exact`: the user by handle; `sort`: the user by kind.
void ResolveReads(CbState& cs, uint8_t user, uint64_t exact, uint64_t sort)
{
    if (cs.pending_reads.empty()) return;
    std::vector<CbState::PendingRead> reads;
    reads.swap(cs.pending_reads);
    Host* h = HostOf(cs.dev);
    for (auto& p : reads) {
        ReadNote& n = p.note;
        n.user = user;
        n.user_id = exact;
        const uint64_t base = Mix(Mix(n.kind, n.same_image ? 1 : 0), n.secondary ? 1 : 0);
        const uint64_t next_exact = Mix(user, exact), next_sort = Mix(user, sort), first = n.first_since_scene ? 1 : 0;
        const uint64_t body[kKeyTypes] = {
            Mix(Mix(n.reads, n.passes), n.after_scene ? 1 : 0),
            next_exact,
            Mix(next_sort, first),
            Mix(Mix(next_exact, cs.prev_pass), first),
            Mix(Mix(next_sort, H(cs.last_draw_pipe)), first),
            Mix(Mix(Mix(next_exact, cs.prev_pass), H(cs.last_draw_pipe)), first),
        };
        for (int t = 0; t < kKeyTypes; ++t) n.keys[t] = NonZero(Mix(Mix(0x51ab + t, base), body[t]));
        n.had_insert = cs.inserts != 0;
        bool match = false;
        for (int t = 0; t < kKeyTypes && cs.learned_tag; ++t) match = match || n.keys[t] == cs.learned_tag;
        if (match && !cs.secondary && !cs.inserts && n.same_image && h) n.inserted = RecordInsert(cs, p.img, p.layout);
        RecEvent e;
        e.t = RecEvent::Read;
        e.a = static_cast<uint32_t>(cs.read_notes.size());
        cs.read_notes.push_back(n);
        cs.ev.push_back(e);
    }
}

// A copy, blit or resolve out of `img` into `dst`: the use of a waiting read, or a read of its own.
void OnCopyRead(CbState& cs, VkImage img, VkImageLayout layout, uint64_t dst, bool dst_is_image)
{
    if (cs.pending_reads.empty() && !cs.sel_color) return;
    Id dst_cls = 0;
    if (dst_is_image) {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        auto it = g_images.find(dst);
        if (it != g_images.end()) dst_cls = it->second->cls;
    }
    bool waiting = false;
    for (const auto& p : cs.pending_reads) waiting = waiting || p.img == img;
    if (!waiting) OnRead(cs, img, layout, 3);
    ResolveReads(cs, kUserCopy, dst, dst_is_image ? dst_cls : 1);
}
void WorldInterrupt(CbState& cs);
void WorldFullWrite(Host& h, VkImage game);
// Any copy, blit, resolve or clear of the game's outside a pass: its pictures are brought up to date
// first, and a picture written at full size is no longer the one its twin holds.
void WorldOnTransfer(CbState& cs, VkImage written)
{
    if (!cs.world_dirty.empty() || cs.world_would_dirty) WorldInterrupt(cs);
    if (written)
        if (Host* h = HostOf(cs.dev)) WorldFullWrite(*h, written);
}

bool IsReadLayout(VkImageLayout l)
{
    return l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
           l == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
}
bool IsWriteLayout(VkImageLayout l)
{
    return l == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_GENERAL;
}
constexpr VkAccessFlags2 kReadAccess = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                       VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT;

// One image barrier: is it "colour writes become visible to a read"?
bool BarrierIsRead(VkImageLayout from, VkImageLayout to, VkAccessFlags2 src, VkAccessFlags2 dst)
{
    if (from == VK_IMAGE_LAYOUT_UNDEFINED || from == VK_IMAGE_LAYOUT_PREINITIALIZED) return false;
    if (from != to) return IsWriteLayout(from) && (IsReadLayout(to) || to == VK_IMAGE_LAYOUT_GENERAL);
    return (src & (VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT)) && (dst & kReadAccess);
}

void SetLayout(VkImage img, VkImageLayout l)
{
    std::shared_lock<std::shared_mutex> lk(g_obj_mu);
    if (ImageInfo* ii = ImageOf(img)) ii->layout.store(l);
}

// Current subpass attachments from the render pass + framebuffer views.
void LoadSubpass(CbState& cs)
{
    cs.rt_cls = cs.depth_cls = 0;
    cs.rt_img = cs.depth_img = VK_NULL_HANDLE;
    std::shared_lock<std::shared_mutex> l(g_obj_mu);
    auto pt = g_passes.find(H(cs.rp));
    if (pt == g_passes.end() || cs.subpass >= pt->second.subs.size()) return;
    const auto& sub = pt->second.subs[cs.subpass];
    auto img_of = [&](uint32_t att) -> VkImage {
        if (att == VK_ATTACHMENT_UNUSED || att >= cs.fb_views.size()) return VK_NULL_HANDLE;
        return ImageOfView(cs.fb_views[att]);
    };
    cs.rt_img = img_of(sub.color0);
    cs.depth_img = img_of(sub.depth);
    if (const ImageInfo* i = cs.rt_img ? ImageOf(cs.rt_img) : nullptr) { cs.rt_cls = i->cls; cs.pass_w = i->w; cs.pass_h = i->h; }
    if (const ImageInfo* i = cs.depth_img ? ImageOf(cs.depth_img) : nullptr) { cs.depth_cls = i->cls; cs.pass_w = i->w; cs.pass_h = i->h; }
}

void BeginPassCommon(CbState& cs, VkRenderPass rp, VkFramebuffer fb, const void* pnext)
{
    cs.in_pass = true;
    ++cs.passes;
    cs.rp = rp;
    cs.fb = fb;
    cs.subpass = 0;
    cs.fb_views.clear();
    cs.pass_finals.clear();
    std::vector<std::pair<VkImage, VkAttachmentLoadOp>> clears;
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        auto ft = g_fbs.find(H(fb));
        if (ft != g_fbs.end()) {
            if (ft->second.imageless) {
                for (auto* p = static_cast<const VkBaseInStructure*>(pnext); p; p = p->pNext)
                    if (p->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
                        const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(p);
                        cs.fb_views.assign(ab->pAttachments, ab->pAttachments + ab->attachmentCount);
                    }
            } else cs.fb_views = ft->second.views;
        }
        auto pt = g_passes.find(H(rp));
        if (pt != g_passes.end()) {
            for (size_t i = 0; i < pt->second.atts.size() && i < cs.fb_views.size(); ++i) {
                const VkImage img = ImageOfView(cs.fb_views[i]);
                const ImageInfo* ii = img ? ImageOf(img) : nullptr;
                if (!ii) continue;
                if (ii->depth) clears.push_back({img, pt->second.atts[i].load});
                else cs.pass_finals.push_back({img, pt->second.atts[i].final_layout});
            }
        }
    }
    LoadSubpass(cs);
    ResolveReads(cs, kUserPass, Mix(H(rp), H(fb)), Mix(H(rp), cs.rt_cls ? cs.rt_cls : cs.depth_cls));
    for (const auto& c : clears) {
        if (c.second != VK_ATTACHMENT_LOAD_OP_CLEAR) continue;
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        const ImageInfo* ii = ImageOf(c.first);
        if (!ii) continue;
        Event e;
        e.kind = Kind::ClearDepth;
        e.resource = ii->cls;
        AddModel(cs, e);
    }
}

void EndPassCommon(CbState& cs)
{
    cs.in_pass = false;
    std::vector<std::pair<VkImage, VkImageLayout>> finals;
    finals.swap(cs.pass_finals);
    // Final layouts of every attachment (depth too, for the depth's layout at the DLSS point).
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        auto pt = g_passes.find(H(cs.rp));
        if (pt != g_passes.end())
            for (size_t i = 0; i < pt->second.atts.size() && i < cs.fb_views.size(); ++i) {
                const VkImage img = ImageOfView(cs.fb_views[i]);
                if (ImageInfo* ii = img ? ImageOf(img) : nullptr) ii->layout.store(pt->second.atts[i].final_layout);
            }
    }
    cs.prev_pass = NonZero(Mix(H(cs.rp), H(cs.fb)));
    cs.rp = VK_NULL_HANDLE;
    cs.fb = VK_NULL_HANDLE;
    cs.rt_cls = cs.depth_cls = 0;
    cs.rt_img = cs.depth_img = VK_NULL_HANDLE;
    for (const auto& f : finals)
        if (IsReadLayout(f.second)) OnRead(cs, f.first, f.second, 2);
}

// ================================================================ the world drawn small: recording
void WorldNoteHold(World& w, uint8_t why)
{
    uint32_t none = 0;
    w.t_hold.compare_exchange_strong(none, why, std::memory_order_relaxed);
}

// One picture stretched (or made small) onto another: source in TRANSFER_SRC, destination in TRANSFER_DST.
void Stretch(const DeviceDispatch& d, VkCommandBuffer cb, VkImage src, uint32_t sw, uint32_t sh, VkImage dst, uint32_t dw, uint32_t dh,
             VkImageAspectFlags aspect, VkFilter filter)
{
    VkImageBlit bl{};
    bl.srcSubresource = bl.dstSubresource = {aspect, 0, 0, 1};
    bl.srcOffsets[1] = {static_cast<int32_t>(sw), static_cast<int32_t>(sh), 1};
    bl.dstOffsets[1] = {static_cast<int32_t>(dw), static_cast<int32_t>(dh), 1};
    d.CmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, filter);
}

// Brings one full-size picture of the game's up to date from its twin (DX: WorldRaster::Restore). The
// game's picture is in the layout the game last gave it; both pictures go back to their layouts.
void WorldRestoreEntry(CbState& cs, const CbState::Dirty& e)
{
    const DeviceDispatch& d = cs.dev->d;
    VkImageLayout gl = VK_IMAGE_LAYOUT_UNDEFINED;
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        const ImageInfo* ii = ImageOf(e.game);
        if (!ii) return; // the game destroyed it
        gl = static_cast<VkImageLayout>(ii->layout.load());
    }
    Twin& t = *e.twin;
    const VkImageLayout tl = static_cast<VkImageLayout>(t.layout.load());
    const VkImageAspectFlags a = t.Aspect();
    std::vector<VkImageMemoryBarrier> bs;
    Barrier(d, cs.cb, e.game, a, gl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bs);
    Barrier(d, cs.cb, t.image, a, tl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
    Flush(d, cs.cb, &bs);
    Stretch(d, cs.cb, t.image, t.w, t.h, e.game, t.full_w, t.full_h, a, t.filter);
    // A picture the game left without a layout stays where the copy put it: the game gives it one before it uses it.
    if (gl != VK_IMAGE_LAYOUT_UNDEFINED && gl != VK_IMAGE_LAYOUT_PREINITIALIZED)
        Barrier(d, cs.cb, e.game, a, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, gl, &bs);
    Barrier(d, cs.cb, t.image, a, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tl, &bs);
    Flush(d, cs.cb, &bs);
}
void WorldRestoreAll(CbState& cs)
{
    if (cs.world_dirty.empty()) return;
    for (const auto& e : cs.world_dirty) WorldRestoreEntry(cs, e);
    cs.world_dirty.clear();
    if (Host* h = HostOf(cs.dev)) h->world.t_restores.fetch_add(1, std::memory_order_relaxed);
}
void WorldRestoreOne(CbState& cs, VkImage game)
{
    for (auto it = cs.world_dirty.begin(); it != cs.world_dirty.end(); ++it)
        if (it->game == game) {
            WorldRestoreEntry(cs, *it);
            cs.world_dirty.erase(it);
            if (Host* h = HostOf(cs.dev)) h->world.t_restores.fetch_add(1, std::memory_order_relaxed);
            return;
        }
}
// Something that is not a small world pass comes next (another pass, a compute dispatch, a copy, the
// end of the list): it may read any of the game's pictures, so they are brought up to date first
// (DX: FinishWorld). Never inside a render pass.
void WorldInterrupt(CbState& cs)
{
    if (cs.world_would_dirty) { // rehearsal: this is where a catch-up would be
        cs.world_would_dirty = false;
        if (Host* h = HostOf(cs.dev)) h->world.t_restores.fetch_add(1, std::memory_order_relaxed);
    }
    if (!cs.world_dirty.empty() && !cs.in_pass) WorldRestoreAll(cs);
}
// The game writes one of its pictures at full size (a pass kept at full size, a clear, a copy into it):
// its twin no longer holds the newest picture and is filled again before its next use.
void WorldFullWrite(Host& h, VkImage game)
{
    World& w = h.world;
    std::shared_lock<std::shared_mutex> l(w.mu);
    if (w.twins.empty()) return;
    auto it = w.twins.find(H(game));
    if (it != w.twins.end()) it->second->live_frame.store(~0ull, std::memory_order_relaxed);
}

void DestroyTwin(DeviceData& dd, Twin& t)
{
    for (auto& kv : t.views) dd.d.DestroyImageView(dd.device, kv.second, nullptr);
    t.views.clear();
    if (t.image) dd.d.DestroyImage(dd.device, t.image, nullptr);
    if (t.mem) dd.d.FreeMemory(dd.device, t.mem, nullptr);
    t.image = VK_NULL_HANDLE;
    t.mem = VK_NULL_HANDLE;
}

// The twin of one of the game's pictures for this level, made on first need. Null: it cannot be had (*why says).
Twin* TwinFor(DeviceData& dd, World& w, VkImage game, uint32_t level, uint8_t* why)
{
    {
        std::shared_lock<std::shared_mutex> l(w.mu);
        auto it = w.twins.find(H(game));
        if (it != w.twins.end() && it->second->level == level) return it->second.get();
    }
    auto t = std::make_unique<Twin>();
    VkImageUsageFlags usage = 0;
    VkImageCreateFlags flags = 0;
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        const ImageInfo* ii = ImageOf(game);
        if (!ii || ii->samples != VK_SAMPLE_COUNT_1_BIT || ii->mips != 1 || ii->layers != 1) { *why = kHoldPictureKind; return nullptr; }
        t->format = ii->format;
        t->full_w = ii->w;
        t->full_h = ii->h;
        t->depth = ii->depth;
        t->stencil = ii->stencil;
        usage = ii->usage;
        flags = ii->flags;
    }
    const VkImageUsageFlags copies = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((usage & copies) != copies) { // made before the layer could ask for copy access, or the card refused it
        *why = kHoldNoCopy;
        return nullptr;
    }
    if (!FormatHas(dd, t->format, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        *why = t->depth ? kHoldDepthStretch : kHoldPictureKind;
        return nullptr;
    }
    const float scale = LevelScale(level);
    t->game = game;
    t->level = level;
    t->w = (std::max)(1u, static_cast<uint32_t>(static_cast<float>(t->full_w) * scale + 0.5f));
    t->h = (std::max)(1u, static_cast<uint32_t>(static_cast<float>(t->full_h) * scale + 0.5f));
    t->filter = !t->depth && FormatHas(dd, t->format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = t->format;
    ci.extent = {t->w, t->h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT)) |
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const DeviceDispatch& d = dd.d;
    bool ok = d.CreateImage(dd.device, &ci, nullptr, &t->image) == VK_SUCCESS;
    if (ok) {
        VkMemoryRequirements req{};
        d.GetImageMemoryRequirements(dd.device, t->image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == ~0u) ai.memoryTypeIndex = FindMemoryType(dd, req.memoryTypeBits, 0);
        ok = ai.memoryTypeIndex != ~0u && d.AllocateMemory(dd.device, &ai, nullptr, &t->mem) == VK_SUCCESS &&
             d.BindImageMemory(dd.device, t->image, t->mem, 0) == VK_SUCCESS;
    }
    if (!ok) {
        DestroyTwin(dd, *t);
        *why = kHoldMemory;
        return nullptr;
    }
    std::unique_lock<std::shared_mutex> l(w.mu);
    auto& slot = w.twins[H(game)];
    if (slot && slot->level == level) { // another recording thread made it meanwhile
        DestroyTwin(dd, *t);
        return slot.get();
    }
    if (slot) {
        World::Old o;
        o.free_at = RetireEpoch();
        o.twin = std::move(slot);
        w.old.push_back(std::move(o));
    }
    slot = std::move(t);
    return slot.get();
}

// The twin's view that stands in for one of the game's views of the full-size picture.
VkImageView TwinView(DeviceData& dd, World& w, Twin& t, VkImageView game_view)
{
    {
        std::shared_lock<std::shared_mutex> l(w.mu);
        auto it = t.views.find(H(game_view));
        if (it != t.views.end()) return it->second;
    }
    ViewInfo vi;
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        auto it = g_views.find(H(game_view));
        if (it == g_views.end()) return VK_NULL_HANDLE;
        vi = it->second;
    }
    if (vi.type != VK_IMAGE_VIEW_TYPE_2D || vi.range.baseMipLevel != 0 || vi.range.baseArrayLayer != 0) return VK_NULL_HANDLE;
    VkImageViewCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ci.image = t.image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = vi.format;
    ci.components = vi.components;
    ci.subresourceRange = {vi.range.aspectMask, 0, 1, 0, 1};
    VkImageView v = VK_NULL_HANDLE;
    if (dd.d.CreateImageView(dd.device, &ci, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    std::unique_lock<std::shared_mutex> l(w.mu);
    auto ins = t.views.emplace(H(game_view), v);
    if (!ins.second) dd.d.DestroyImageView(dd.device, v, nullptr);
    return ins.first->second;
}

// A classic render pass of the game's begins (after BeginPassCommon, before the call goes down).
// True: `*out` is the pass to begin in its place, on the small pictures.
bool WorldBeginPass(CbState& cs, const VkRenderPassBeginInfo* bi, bool inline_contents, VkRenderPassBeginInfo* out)
{
    cs.world_pass = 0;
    Host* h = HostOf(cs.dev);
    if (!h) return false;
    World& w = h->world;
    const uint32_t live = w.live.load(std::memory_order_relaxed);
    const uint32_t level = live ? live : w.prepare.load(std::memory_order_relaxed);
    if (level) cs.UsesResources();
    const bool world = level && !cs.secondary &&
                       ((cs.sel_depth && cs.depth_cls == cs.sel_depth) || (cs.sel_color && cs.rt_cls == cs.sel_color));
    if (!world) {
        WorldInterrupt(cs);
        if (level)
            for (VkImageView v : cs.fb_views) {
                VkImage img = VK_NULL_HANDLE;
                {
                    std::shared_lock<std::shared_mutex> l(g_obj_mu);
                    img = ImageOfView(v);
                }
                if (img) WorldFullWrite(*h, img);
            }
        return false;
    }
    cs.world_pass = 1;
    w.t_passes.fetch_add(1, std::memory_order_relaxed);
    uint8_t why = kHoldNone;
    std::vector<RenderPassInfo::Att> atts;
    std::vector<VkImage> images;
    size_t subs = 0;
    bool imageless = false;
    uint32_t fb_w = 0, fb_h = 0, fb_layers = 1;
    {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        auto pt = g_passes.find(H(bi->renderPass));
        auto ft = g_fbs.find(H(bi->framebuffer));
        if (pt != g_passes.end()) { atts = pt->second.atts; subs = pt->second.subs.size(); }
        if (ft != g_fbs.end()) { imageless = ft->second.imageless; fb_w = ft->second.w; fb_h = ft->second.h; fb_layers = ft->second.layers; }
        for (VkImageView v : cs.fb_views) {
            const VkImage img = ImageOfView(v);
            const ImageInfo* ii = img ? ImageOf(img) : nullptr;
            if (!ii || ii->w != cs.pass_w || ii->h != cs.pass_h) why = kHoldOtherSize;
            images.push_back(img);
        }
    }
    if (!inline_contents) why = kHoldRecordedLists;
    else if (subs != 1) why = kHoldSubpasses;
    else if (imageless) why = kHoldImageless;
    else if (fb_layers != 1 || atts.size() != cs.fb_views.size() || cs.fb_views.empty()) why = kHoldPictureKind;
    else if (fb_w != cs.pass_w || fb_h != cs.pass_h) why = kHoldOtherSize;
    std::vector<Twin*> twins;
    std::vector<VkImageView> views;
    for (size_t i = 0; !why && i < images.size(); ++i) {
        Twin* t = TwinFor(*cs.dev, w, images[i], level, &why);
        const VkImageView v = t ? TwinView(*cs.dev, w, *t, cs.fb_views[i]) : VK_NULL_HANDLE;
        if (t && !v) why = kHoldPictureKind;
        twins.push_back(t);
        views.push_back(v);
    }
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (!why) {
        {
            std::shared_lock<std::shared_mutex> l(w.mu);
            auto it = w.fbs.find(H(bi->framebuffer));
            if (it != w.fbs.end()) fb = it->second;
        }
        if (!fb) {
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fi.renderPass = bi->renderPass;
            fi.attachmentCount = static_cast<uint32_t>(views.size());
            fi.pAttachments = views.data();
            fi.width = twins[0]->w;
            fi.height = twins[0]->h;
            fi.layers = 1;
            if (cs.dev->d.CreateFramebuffer(cs.dev->device, &fi, nullptr, &fb) != VK_SUCCESS) { fb = VK_NULL_HANDLE; why = kHoldMemory; }
            else {
                std::unique_lock<std::shared_mutex> l(w.mu);
                auto ins = w.fbs.emplace(H(bi->framebuffer), fb);
                if (!ins.second) { cs.dev->d.DestroyFramebuffer(cs.dev->device, fb, nullptr); fb = ins.first->second; }
            }
        }
    }
    if (why || !live) {
        if (why) WorldNoteHold(w, why);
        else w.t_would.fetch_add(1, std::memory_order_relaxed);
        if (why || !live) {
            if (why) WorldInterrupt(cs);
            if (!why) cs.world_would_dirty = true;
            else
                for (VkImage img : images)
                    if (img) WorldFullWrite(*h, img);
        }
        return false;
    }
    // Live: every picture of the pass is its twin.
    const DeviceDispatch& d = cs.dev->d;
    const uint64_t now = w.frame.load(std::memory_order_relaxed);
    std::vector<VkImageMemoryBarrier> bs;
    cs.small_atts.clear();
    for (size_t i = 0; i < twins.size(); ++i) {
        Twin& t = *twins[i];
        const RenderPassInfo::Att& att = atts[i];
        const VkImageAspectFlags a = t.Aspect();
        const bool live_now = t.live_frame.load(std::memory_order_relaxed) == now;
        const bool loads = att.load == VK_ATTACHMENT_LOAD_OP_LOAD || (t.stencil && att.stencil_load == VK_ATTACHMENT_LOAD_OP_LOAD);
        if (loads && !live_now && att.initial_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            // The pass carries on from what the game's full-size picture holds: the twin is filled from it (DX: Seed).
            Barrier(d, cs.cb, images[i], a, att.initial_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &bs);
            Barrier(d, cs.cb, t.image, a, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bs);
            Flush(d, cs.cb, &bs);
            Stretch(d, cs.cb, images[i], t.full_w, t.full_h, t.image, t.w, t.h, a, t.filter);
            Barrier(d, cs.cb, images[i], a, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, att.initial_layout, &bs);
            Barrier(d, cs.cb, t.image, a, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, att.initial_layout, &bs);
            w.t_seeds.fetch_add(1, std::memory_order_relaxed);
        } else {
            const VkImageLayout from = live_now ? static_cast<VkImageLayout>(t.layout.load()) : VK_IMAGE_LAYOUT_UNDEFINED;
            if (att.initial_layout != VK_IMAGE_LAYOUT_UNDEFINED && from != att.initial_layout)
                Barrier(d, cs.cb, t.image, a, from, att.initial_layout, &bs);
        }
        CbState::SmallAtt sa;
        sa.game = images[i];
        sa.twin = &t;
        sa.initial = att.initial_layout;
        sa.final = att.final_layout;
        cs.small_atts.push_back(sa);
    }
    Flush(d, cs.cb, &bs);
    cs.small_w = twins[0]->w;
    cs.small_h = twins[0]->h;
    cs.small_sx = static_cast<float>(cs.small_w) / static_cast<float>(cs.pass_w);
    cs.small_sy = static_cast<float>(cs.small_h) / static_cast<float>(cs.pass_h);
    *out = *bi;
    out->framebuffer = fb;
    const VkRect2D ra = bi->renderArea;
    const int32_t x0 = static_cast<int32_t>(std::floor(static_cast<float>(ra.offset.x) * cs.small_sx));
    const int32_t y0 = static_cast<int32_t>(std::floor(static_cast<float>(ra.offset.y) * cs.small_sy));
    const int32_t x1 = (std::min)(static_cast<int32_t>(cs.small_w),
                                  static_cast<int32_t>(std::ceil(static_cast<float>(ra.offset.x + static_cast<int32_t>(ra.extent.width)) * cs.small_sx)));
    const int32_t y1 = (std::min)(static_cast<int32_t>(cs.small_h),
                                  static_cast<int32_t>(std::ceil(static_cast<float>(ra.offset.y + static_cast<int32_t>(ra.extent.height)) * cs.small_sy)));
    out->renderArea.offset = {(std::max)(0, x0), (std::max)(0, y0)};
    out->renderArea.extent = {static_cast<uint32_t>((std::max)(0, x1 - (std::max)(0, x0))), static_cast<uint32_t>((std::max)(0, y1 - (std::max)(0, y0)))};
    cs.small_pass = true;
    cs.world_pass = 2;
    w.t_small.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// The game's pass has ended (its end call has gone down). Before EndPassCommon.
void RestoreViewports(CbState& cs);
void WorldEndPass(CbState& cs)
{
    const uint8_t kind = cs.world_pass;
    cs.world_pass = 0;
    if (kind != 2) return;
    Host* h = HostOf(cs.dev);
    const DeviceDispatch& d = cs.dev->d;
    const uint64_t now = h ? h->world.frame.load(std::memory_order_relaxed) : 0;
    std::vector<VkImageMemoryBarrier> bs;
    for (const auto& sa : cs.small_atts) {
        Twin& t = *sa.twin;
        t.layout.store(sa.final, std::memory_order_relaxed);
        t.live_frame.store(now, std::memory_order_relaxed);
        // The game's own picture did not go through the pass: it is given the layout the pass would have left it in.
        if (sa.initial != sa.final) Barrier(d, cs.cb, sa.game, t.Aspect(), sa.initial, sa.final, &bs);
        bool have = false;
        for (const auto& e : cs.world_dirty) have = have || e.game == sa.game;
        if (!have) cs.world_dirty.push_back({sa.game, sa.twin});
    }
    Flush(d, cs.cb, &bs);
    cs.small_atts.clear();
    cs.small_pass = false;
    RestoreViewports(cs);
}

// ---------------------------------------------------------------- the game's viewports and scissors
// DX: provider.cpp SyncViewportJitter. Before each draw the driver is given what this draw needs:
// the game's own viewports, or those scaled for a small pass, with the frame's jitter on a draw into
// the scene depth that tests depth.
void EmitViewports(CbState& cs, bool smaller, bool jit, uint64_t sample)
{
    const DeviceDispatch& d = cs.dev->d;
    VkViewport v[CbState::kViewports];
    const uint32_t n = cs.vp_n;
    const float fw = static_cast<float>(cs.pass_w), fh = static_cast<float>(cs.pass_h);
    for (uint32_t i = 0; i < n; ++i) {
        v[i] = cs.vps[i];
        if (!smaller) continue;
        const bool whole = v[i].x == 0.f && v[i].width == fw && std::fabs(v[i].height) == fh && (v[i].y == 0.f || v[i].y == fh);
        if (whole) { // exactly the small picture, with no rounding
            v[i].width = static_cast<float>(cs.small_w);
            v[i].y = v[i].y == 0.f ? 0.f : static_cast<float>(cs.small_h);
            v[i].height = v[i].height < 0.f ? -static_cast<float>(cs.small_h) : static_cast<float>(cs.small_h);
        } else {
            v[i].x *= cs.small_sx;
            v[i].width *= cs.small_sx;
            v[i].y *= cs.small_sy;
            v[i].height *= cs.small_sy;
        }
    }
    float border = 0.f;
    if (jit) {
        float jx = 0, jy = 0;
        UnpackSample(sample, &jx, &jy);
        na::native11::ViewportRect r[CbState::kViewports];
        // A viewport with a negative height (the usual way to turn Vulkan's Y up) covers y+height .. y.
        for (uint32_t i = 0; i < n; ++i) r[i] = {v[i].x, v[i].height < 0.f ? v[i].y + v[i].height : v[i].y, v[i].width, std::fabs(v[i].height)};
        // Widened by the largest offset the sample can have: half a pixel, or a 2-pixel block's one and a half
        // (core/fold_shading.hpp RasterBorder), so the first column and row stay drawn.
        border = na::native11::JitterViewports(r, n, jx, jy, smaller ? cs.small_w : cs.pass_w, smaller ? cs.small_h : cs.pass_h,
                                               g_fold_pub.load(std::memory_order_relaxed) ? 1.5f : na::fold::kRasterBorderDlaa);
        for (uint32_t i = 0; i < n; ++i) {
            const bool flip = v[i].height < 0.f;
            v[i].x = r[i].x;
            v[i].width = r[i].w;
            v[i].y = flip ? r[i].y + r[i].h : r[i].y;
            v[i].height = flip ? -r[i].h : r[i].h;
        }
    }
    if (cs.vp_count_call) d.CmdSetViewportWithCount(cs.cb, n, v);
    else d.CmdSetViewport(cs.cb, 0, n, v);
    cs.vp_ours = smaller || jit;
    cs.vp_stale = false;
    cs.vp_small = smaller;
    cs.vp_jit = jit;
    cs.vp_sample = sample;
    if (jit) {
        const uint64_t frame = g_vpj_frame.load(std::memory_order_relaxed);
        if (cs.jitter_noted_frame != frame) { // once per list: the submit learns which sample the scene carried
            cs.jitter_noted_frame = frame;
            RecEvent e;
            e.t = RecEvent::Jitter;
            e.so = sample;
            e.a = static_cast<uint32_t>(border * 2.f + .5f); // in half pixels
            cs.ev.push_back(e);
            g_vpj_applied_frame.store(frame, std::memory_order_release);
        }
    }
}
void EmitScissors(CbState& cs, bool smaller)
{
    const DeviceDispatch& d = cs.dev->d;
    VkRect2D r[CbState::kViewports];
    const uint32_t n = cs.sc_n;
    for (uint32_t i = 0; i < n; ++i) {
        r[i] = cs.scs[i];
        if (!smaller) continue;
        const float x0 = std::floor(static_cast<float>(r[i].offset.x) * cs.small_sx), y0 = std::floor(static_cast<float>(r[i].offset.y) * cs.small_sy);
        const float x1 = std::ceil((static_cast<float>(r[i].offset.x) + static_cast<float>(r[i].extent.width)) * cs.small_sx);
        const float y1 = std::ceil((static_cast<float>(r[i].offset.y) + static_cast<float>(r[i].extent.height)) * cs.small_sy);
        r[i].offset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0)};
        r[i].extent = {static_cast<uint32_t>((std::max)(0.f, x1 - x0)), static_cast<uint32_t>((std::max)(0.f, y1 - y0))};
    }
    if (cs.sc_count_call) d.CmdSetScissorWithCount(cs.cb, n, r);
    else d.CmdSetScissor(cs.cb, 0, n, r);
    cs.sc_ours = smaller;
    cs.sc_stale = false;
}
// The game's own values go back to the driver (a pass ended, or a draw that takes neither).
void RestoreViewports(CbState& cs)
{
    if (cs.vp_ours && cs.vp_n) {
        EmitViewports(cs, false, false, 0);
        g_vpj_restores.fetch_add(1, std::memory_order_relaxed);
    }
    cs.vp_ours = false;
    if (cs.sc_ours && cs.sc_n) EmitScissors(cs, false);
    cs.sc_ours = false;
}
void SyncViewports(CbState& cs)
{
    const bool smaller = cs.small_pass;
    bool jit = false;
    uint64_t sample = 0;
    if (cs.sel_depth && cs.depth_cls == cs.sel_depth && g_vpj_on.load(std::memory_order_relaxed)) {
        if (cs.pipe_depth_test && cs.pipe_dynamic_viewport && cs.vp_n) {
            jit = true;
            sample = g_vpj_sample.load(std::memory_order_relaxed);
            ++cs.vpj_draws;
        } else ++cs.vpj_still; // a fixed viewport, or no depth test: this draw keeps the game's own grid
    }
    if (cs.world_pass && (!cs.pipe_dynamic_viewport || !cs.pipe_dynamic_scissor)) {
        if (Host* h = HostOf(cs.dev)) WorldNoteHold(h->world, kHoldViewports);
    }
    if (!smaller && !jit) {
        if (cs.vp_ours || cs.sc_ours) RestoreViewports(cs);
        return;
    }
    if (cs.pipe_dynamic_viewport && cs.vp_n &&
        (!cs.vp_ours || cs.vp_stale || cs.vp_small != smaller || cs.vp_jit != jit || (jit && cs.vp_sample != sample))) {
        EmitViewports(cs, smaller, jit, sample);
        g_vpj_sets.fetch_add(1, std::memory_order_relaxed);
    }
    if (smaller && cs.pipe_dynamic_scissor && cs.sc_n && (!cs.sc_ours || cs.sc_stale)) EmitScissors(cs, true);
}

// The shading rate this draw needs is given to the driver: blocks for a scene draw while the shaders method
// is on (DX: coarse11 / RSSetShadingRate before each scene draw), one per pixel for everything else.
void SyncBlockRate(CbState& cs, bool draw)
{
    const bool scene = draw && cs.in_pass && cs.sel_depth && cs.depth_cls == cs.sel_depth;
    const uint8_t want = scene ? static_cast<uint8_t>(g_fold_pub.load(std::memory_order_relaxed)) : uint8_t(0);
    if (want) g_fold_draws.fetch_add(1, std::memory_order_relaxed);
    if (!cs.pipe_block_rate || !cs.dev->d.CmdSetFragmentShadingRateKHR) return;
    if (cs.block_rate == want) return;
    const VkExtent2D size{want ? 2u : 1u, want == 2 ? 2u : 1u};
    const VkFragmentShadingRateCombinerOpKHR keep[2] = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
    cs.dev->d.CmdSetFragmentShadingRateKHR(cs.cb, &size, keep);
    cs.block_rate = want;
    g_fold_rate_sets.fetch_add(1, std::memory_order_relaxed);
}

void OnDraw(CbState& cs, uint64_t vertices, bool indirect)
{
    if (cs.in_pass) SyncViewports(cs);
    SyncBlockRate(cs, true);
    Event e;
    e.kind = Kind::Draw;
    if (cs.secondary && cs.continue_pass && !cs.rt_cls && !cs.depth_cls) e.rt0 = e.depth = kInherit;
    else { e.rt0 = cs.rt_cls; e.depth = cs.depth_cls; }
    e.depth_test = e.depth != 0;
    e.vertices = vertices;
    e.indirect = indirect;
    cs.last_draw_pipe = cs.gfx_pipe;
    int k = 0;
    e.cb[k++] = cs.push_id;
    for (int s = 0; s < kMaxSets && k < na::native11::kCbSlots; ++s)
        for (Id id : cs.gfx_ubo_ids[s]) {
            if (k >= na::native11::kCbSlots) break;
            e.cb[k++] = id;
        }
    if (cs.sel_color && e.rt0 == cs.sel_color && e.depth == cs.sel_depth) {
        ++cs.scene_draws;
        cs.reads_since_scene = 0;
        cs.last_scene_color = cs.rt_img;
        cs.last_scene_depth = cs.depth_img;
        if (Host* h = HostOf(cs.dev)) {
            h->last_scene_color.store(cs.rt_img);
            h->last_scene_depth.store(cs.depth_img);
        }
    }
    AddModel(cs, e, cs.YDown());
}

// ---------------------------------------------------------------- submit: replay into the model
void Replay(Host& h, CbState& cs, Id inherit_rt, Id inherit_depth, int depth_guard, Host::Submission& receipt) // under h.mu
{
    if (depth_guard > 2) return;
    const uint32_t list = ++h.frame_cbs;
    for (const RecEvent& r : cs.ev) {
        switch (r.t) {
        case RecEvent::Read: {
            if (r.a >= cs.read_notes.size()) break;
            ReadNote n = cs.read_notes[r.a];
            n.cb = list;
            if (h.frame_reads.size() < 48) h.frame_reads.push_back(n);
            Event e;
            e.kind = Kind::Read;
            e.resource = n.cls;
            e.tag = n.keys[h.point.chosen];
            const uint32_t before = h.model.ColorReadsThisFrame();
            h.model.Feed(e);
            const uint32_t now = h.model.ColorReadsThisFrame();
            if (now != before) h.point.Read(n, h.model.PointReadThisFrame() == now);
            break;
        }
        case RecEvent::Model: {
            Event e = r.ev;
            if (e.kind == Kind::Draw && e.rt0 == kInherit) { e.rt0 = inherit_rt; e.depth = inherit_depth; }
            const bool scene = e.kind == Kind::Draw && h.model.IsSceneDraw(e);
            if (scene) {
                h.scene_y_down = r.y_down;
            }
            const uint32_t v = h.model.Feed(e);
            (void)v;
            break;
        }
        case RecEvent::Push: {
            const Id id = r.ev.resource;
            h.push_bytes[id].assign(cs.blob.begin() + r.a, cs.blob.begin() + r.a + r.b);
            Event e;
            e.kind = Kind::CbUpdate;
            e.resource = id;
            h.model.Feed(e);
            break;
        }
        case RecEvent::BufUpdate: {
            // Bytes the game wrote inline; kept for every candidate id that lies inside.
            std::shared_lock<std::shared_mutex> l(g_obj_mu);
            for (const auto& kv : g_ubo_ids) {
                const UboRef& u = kv.second;
                if (u.buffer != r.dst || u.offset < r.dof || u.offset >= r.dof + r.size) continue;
                const VkDeviceSize n = std::min<VkDeviceSize>(u.range, r.dof + r.size - u.offset);
                const size_t at = r.a + static_cast<size_t>(u.offset - r.dof);
                h.update_bytes[kv.first].assign(cs.blob.begin() + at, cs.blob.begin() + at + static_cast<size_t>(std::min<VkDeviceSize>(n, kMaxCamBytes)));
                Event e;
                e.kind = Kind::CbUpdate;
                e.resource = kv.first;
                h.model.Feed(e);
            }
            break;
        }
        case RecEvent::BufCopy: {
            auto& v = h.copies[H(r.dst)];
            if (v.size() > 256) v.erase(v.begin(), v.begin() + 128);
            v.push_back({r.src, r.so, r.dof, r.size});
            break;
        }
        case RecEvent::Exec: {
            CbState* sec = nullptr;
            {
                std::lock_guard<std::mutex> l(g_cb_mu);
                auto it = g_cbs.find(H(r.sec));
                if (it != g_cbs.end()) sec = it->second.get();
            }
            if (sec) Replay(h, *sec, r.rt, r.depth, depth_guard + 1, receipt);
            break;
        }
        case RecEvent::Jitter: { // this list's scene draws carried this sample
            float jx = 0, jy = 0;
            UnpackSample(r.so, &jx, &jy);
            h.inj_jx = jx;
            h.inj_jy = jy;
            h.inj_border = static_cast<float>(r.a) * .5f;
            if (!h.jitter_written_this_frame) ++h.stats.jitter_writes;
            h.jitter_written_this_frame = true;
            break;
        }
        case RecEvent::Insert: {
            h.model.MarkFired();
            Slot& slot = h.slots[r.a];
            while (!h.pending.empty() && h.pending.front() != r.a) h.pending.pop_front();
            if (!h.pending.empty()) h.pending.pop_front();
            SlotParams p{};
            const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(p.reproject, id, sizeof(id));
            p.size[0] = slot.w;
            p.size[1] = slot.h;
            p.jitter[0] = static_cast<float>(slot.djx);
            p.jitter[1] = static_cast<float>(slot.djy);
            CameraPick cam;
            if (CameraNow(h, &cam)) {
                h.stats.camera = 1;
                h.stats.camera_offset = cam.offset;
                h.stats.depth_reversed = cam.reversed;
                if (h.tracker_reset) h.tracker.Reset();
                // The camera as the game wrote it, on the raster grid the scene was really drawn on
                // (a full-picture viewport is widened by its border each side while it is moved; DX: jitter11/expanded-raster).
                const auto raster_vp = na::native11::RasterViewProjection(cam.vp, h.jitter_written_this_frame ? h.inj_border : 0.f, slot.raster_w, slot.raster_h);
                const na::camera::CameraFrame f = h.tracker.Update(raster_vp, h.frame, slot.w, slot.h, nullptr);
                const bool same = slot.jittered ? h.jitter_written_this_frame && static_cast<float>(h.inj_jx) == static_cast<float>(slot.jx) &&
                                                      static_cast<float>(h.inj_jy) == static_cast<float>(slot.jy)
                                                : !h.jitter_written_this_frame || slot.off;
                if (!same) {
                    ++h.stats.jitter_mismatch;
                    if (h.stats.jitter_mismatch <= 5 || h.stats.jitter_mismatch % 600 == 0)
                        Log("jitter: DLSS was told %.3f %.3f but the scene's draws carried %s %.3f %.3f (%llu times)", slot.jx, slot.jy,
                            h.jitter_written_this_frame ? "the sample" : "no sample;", h.inj_jx, h.inj_jy,
                            static_cast<unsigned long long>(h.stats.jitter_mismatch));
                }
                if (f.valid) {
                    const auto m = na::camera::ComposeReprojectionRow(f.inv_view_proj_current_row, f.view_proj_previous_row);
                    for (int i = 0; i < 16; ++i) p.reproject[i] = static_cast<float>(m[i]);
                    p.depth_clear = cam.reversed ? 0.f : 1.f;
                    p.flags = 2u | (slot.y_down ? 1u : 0u);
                    if (h.tracker_reset || f.camera_cut) h.reset_pending = true; // DLSS's reset is recorded with the next insertion
                    h.tracker_reset = false;
                    if (slot.off) ++h.stats.user_off;
                    else if (slot.evaluated && slot.frame == h.frame) receipt = {h.frame, VK_NULL_HANDLE, slot.level, slot.method, slot.w, slot.h};
                    h.stats.jitter_x = p.jitter[0];
                    h.stats.jitter_y = p.jitter[1];
                    if (slot.evaluated) { h.stats.reason[0] = 0; h.last_logged_reason[0] = 0; }
                } else {
                    ++h.stats.no_camera;
                    h.SetReason("The camera matrix could not be inverted.");
                }
            } else {
                ++h.stats.no_camera;
                h.SetReason("No camera matrix was found at submit; this frame's DLSS ran with zero camera motion.");
            }
            std::memcpy(h.ring_ptr + r.a * kSlotStride, &p, sizeof(p));
            if (!h.ring_coherent) {
                VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, h.ring_mem, 0, VK_WHOLE_SIZE};
                h.dev->d.FlushMappedMemoryRanges(h.dev->device, 1, &mr);
            }
            break;
        }
        }
    }
}

void OnSubmit(DeviceData& dd, const std::vector<VkCommandBuffer>& cbs, Host::Submission& receipt)
{
    Host* h = HostOf(&dd);
    if (!h) return;
    std::lock_guard<std::mutex> l(h->mu);
    ++h->stats.submits;
    for (VkCommandBuffer c : cbs) {
        CbState* cs = nullptr;
        {
            std::lock_guard<std::mutex> l2(g_cb_mu);
            auto it = g_cbs.find(H(c));
            if (it != g_cbs.end()) cs = it->second.get();
        }
        if (cs) Replay(*h, *cs, 0, 0, 0, receipt);
    }
}

void LogFrame(Host& h)
{
    const uint64_t f = h.frame;
    if (!(f <= 600 ? f % 60 == 0 : f % 600 == 0)) return;
    const auto& s = h.model.GetStats();
    Log("frame %llu: draws %u, scene draws %u, colour reads %u, point key %d %s; inserted %llu, delivered %llu, refused %llu, "
        "no camera %llu, failed %llu, missed %llu, contradictions %llu, not unique %llu, camera share %.2f, jitter writes %llu, jitter mismatch %llu",
        static_cast<unsigned long long>(f), s.last_draws, s.last_scene_draws, s.last_reads, h.point.chosen, h.point.Published() ? "armed" : "not armed",
        static_cast<unsigned long long>(h.stats.recorded_inserts), static_cast<unsigned long long>(h.stats.delivered),
        static_cast<unsigned long long>(h.stats.refused), static_cast<unsigned long long>(h.stats.no_camera),
        static_cast<unsigned long long>(h.stats.failed), static_cast<unsigned long long>(s.missed),
        static_cast<unsigned long long>(s.contradictions), static_cast<unsigned long long>(s.tag_not_unique), s.camera_share,
        static_cast<unsigned long long>(h.stats.jitter_writes), static_cast<unsigned long long>(h.stats.jitter_mismatch));
}

const char* UserName(uint8_t u)
{
    switch (u) {
    case kUserPass: return "a pass";
    case kUserCopy: return "a copy";
    case kUserCompute: return "a compute step";
    case kUserSecondary: return "secondary lists";
    case kUserListEnd: return "nothing in this list (the list ends)";
    }
    return "?";
}

// One line per read: where it sat, what used the picture next, and which keys knew it.
void LogReads(const char* title, const std::vector<ReadNote>& reads, const uint64_t* learned)
{
    Log("  %s: %zu read(s) of the scene colour", title, reads.size());
    for (const ReadNote& n : reads) {
        char known[kKeyTypes + 1] = "------";
        for (int t = 0; t < kKeyTypes; ++t)
            if (learned[t] && n.keys[t] == learned[t]) known[t] = static_cast<char>('0' + t);
        Log("    list %u: read #%u after %u pass(es), %s, %s the scene draws, image %llx, used next by %s %llx, keys that know it [%s]%s%s%s%s%s", n.cb,
            n.reads, n.passes, n.kind == 1 ? "barrier" : n.kind == 2 ? "end of pass" : "copy", n.after_scene ? "after" : "before",
            static_cast<unsigned long long>(n.image), UserName(n.user), static_cast<unsigned long long>(n.user_id & 0xffffffffull), known,
            n.same_image ? "" : " (NOT the image the scene was drawn into)", n.first_since_scene ? " (first since the scene in its list)" : "", n.secondary ? " (secondary list)" : "",
            n.had_insert ? " (list already had DLSS)" : "", n.inserted ? "  <- DLSS WENT HERE" : "");
    }
}

// Under h.mu, once per frame after the model closed it. Says WHY a frame got no DLSS, or more
// than one, by showing this frame's reads beside the frame the point was learned in.
// `learned`: the keys the frame was recorded with (before this frame's learning).
void LogWhy(Host& h, uint64_t missed_before, const uint64_t* learned, int used_type, bool had_point)
{
    const auto& ms = h.model.GetStats();
    const uint64_t inserts = h.stats.recorded_inserts - h.logged_inserts;
    h.logged_inserts = h.stats.recorded_inserts;
    const bool missed = ms.missed != missed_before;
    if (missed) {
        if (h.miss_frames.size() < 64) h.miss_frames.push_back(h.frame);
        ++h.why_misses;
        if (h.why_misses <= 24 || h.why_misses % 100 == 0) {
            const char* cause = !learned[used_type] ? "last frame an earlier read had the same key as the point, so nothing was armed"
                                : !had_point        ? "this frame had no read of the scene colour after its last scene draw"
                                : h.point.hit[used_type] ? "the key named the right read, but DLSS could not be recorded there (see the skip line)"
                                                         : "the key in use did not name this frame's point";
            Log("why: frame %llu got no DLSS (miss %llu): %s. Key in use: %d (%s). Model: %s Lists this frame %u.",
                static_cast<unsigned long long>(h.frame), static_cast<unsigned long long>(h.why_misses), cause, used_type, kKeyNames[used_type],
                ms.last_miss && *ms.last_miss ? ms.last_miss : "(no reason given)", h.frame_cbs);
            LogReads("frame the point was learned in", h.prev_reads, learned);
            LogReads("this frame", h.frame_reads, learned);
        }
    }
    if (inserts > 1) {
        ++h.why_multi;
        if (h.why_multi <= 8 || h.why_multi % 500 == 0) {
            Log("why: frame %llu recorded DLSS %llu times (case %llu). Lists this frame %u.", static_cast<unsigned long long>(h.frame),
                static_cast<unsigned long long>(inserts), static_cast<unsigned long long>(h.why_multi), h.frame_cbs);
            LogReads("this frame", h.frame_reads, learned);
        }
    }
    if (h.frame % 600 == 0) {
        if (!h.miss_frames.empty()) {
            std::string list;
            for (uint64_t f : h.miss_frames) { list += list.empty() ? "" : " "; list += std::to_string(f); }
            Log("why: frames with no DLSS since the last summary: %s", list.c_str());
            h.miss_frames.clear();
        }
        Log("point: recognised by key %d (%s); how often each key was right lately: 0=%.0f%% 1=%.0f%% 2=%.0f%% 3=%.0f%% 4=%.0f%% 5=%.0f%%; changes of key %llu, "
            "second places left alone %llu",
            h.point.chosen, kKeyNames[h.point.chosen], h.point.score[0] * 100, h.point.score[1] * 100, h.point.score[2] * 100, h.point.score[3] * 100,
            h.point.score[4] * 100, h.point.score[5] * 100, static_cast<unsigned long long>(h.point.switches), static_cast<unsigned long long>(h.extra_points));
    }
    h.prev_reads.swap(h.frame_reads);
    h.frame_reads.clear();
    h.frame_cbs = 0;
}

// Under h.mu, at each present: the jitter sample for the frame recorded next (DX: ask_next_jitter).
// The cycle is the level's (core/fold_shading.hpp JitterCycle: DLAA 16, Quality 20, Balanced 24,
// Performance 32), the same for R2 and Halton; after DLSS's history restarts the offset comes back in steps.
void PublishJitter(Host& h)
{
    const uint32_t level = g_level_planned.load(std::memory_order_relaxed);
    const uint32_t positions = level ? na::fold::JitterCycle(level) : Cfg().jitter_phases;
    const bool r2 = g_jitter_r2.load(std::memory_order_relaxed) != 0;
    const bool on = g_user_on.load(std::memory_order_relaxed) && Cfg().jitter && h.model.Current().valid() && h.camera.found &&
                    (h.dlss_ok || Cfg().copy_test != 0);
    // The shaders method: the sample is spaced by its blocks and centred on the kept pixel, so that the
    // kept-pixel picture carries exactly the sample DLSS is told (fold_shading.hpp KeptPixelCentring).
    const uint32_t fold = on && g_method_shown.load(std::memory_order_relaxed) == 2 ? (level == 2 ? 2u : 1u) : 0u;
    const na::fold::Block blk = na::fold::BlockFor(fold == 2 ? na::fold::Mode::Performance : fold ? na::fold::Mode::Quality : na::fold::Mode::Off);
    float x = 0, y = 0;
    if (on) {
        const auto js = na::native11::DlaaJitterSample(h.jitter_phase++, r2, positions, false, g_dlss_model.load(std::memory_order_relaxed));
        const float ramp = neural_alias::RestartJitterScale(h.since_restart + 1, kRestartRamp);
        x = static_cast<float>(js.x_pixels) * ramp * static_cast<float>(blk.x) + na::fold::KeptPixelCentring(blk.x, blk.x - 1);
        y = static_cast<float>(js.y_pixels) * ramp * static_cast<float>(blk.y) + na::fold::KeptPixelCentring(blk.y, blk.y - 1);
    }
    g_fold_pub.store(fold, std::memory_order_relaxed);
    if (on && (h.said_positions != positions || h.said_r2 != r2 || h.said_method != g_method_shown.load())) {
        h.said_positions = positions;
        h.said_r2 = r2;
        h.said_method = g_method_shown.load();
        Log("jitter_cycle api=vulkan positions=%u sequence=%s method=%s level=%s route=viewports", positions,
            neural_alias::jitter_sequence_name(r2, positions, false, g_dlss_model.load(std::memory_order_relaxed)),
            g_method_shown.load() == 1 ? "world-small" : g_method_shown.load() == 2 ? "shaders" : "full-size", LevelName(level));
    }
    g_vpj_sample.store(PackSample(x, y), std::memory_order_relaxed);
    g_vpj_frame.store(h.frame, std::memory_order_relaxed);
    g_vpj_on.store(on, std::memory_order_release);
}

// Every twin and small framebuffer is set aside, to be freed once no recorded command can still use it. Under h.mu.
void FreeSizedResources(Host& h);
void WorldRetireAll(Host& h)
{
    World& w = h.world;
    bool any = false;
    {
        std::unique_lock<std::shared_mutex> l(w.mu);
        for (auto& kv : w.twins) {
            World::Old o;
            o.free_at = RetireEpoch();
            o.twin = std::move(kv.second);
            w.old.push_back(std::move(o));
            any = true;
        }
        w.twins.clear();
        for (auto& kv : w.fbs) {
            World::Old o;
            o.free_at = RetireEpoch();
            o.fb = kv.second;
            w.old.push_back(std::move(o));
        }
        w.fbs.clear();
    }
    if (any) FreeSizedResources(h); // the DLSS-side views of the small depth go with them
}
void WorldFreeOld(Host& h, bool all)
{
    World& w = h.world;
    DeviceData& dd = *h.dev;
    std::unique_lock<std::shared_mutex> l(w.mu);
    if (w.old.empty()) return;
    const uint64_t oldest = all ? UINT64_MAX : OldestRecording(*h.dev);
    for (auto it = w.old.begin(); it != w.old.end();) {
        if (!all && oldest <= it->free_at) { ++it; continue; }
        if (it->fb) dd.d.DestroyFramebuffer(dd.device, it->fb, nullptr);
        if (it->twin) DestroyTwin(dd, *it->twin);
        it = w.old.erase(it);
    }
}
// The game destroys one of its objects: what the layer made for it is set aside. Under h.mu.
void WorldForget(Host& h, uint64_t image, uint64_t view, uint64_t fb)
{
    World& w = h.world;
    std::unique_lock<std::shared_mutex> l(w.mu);
    if (w.twins.empty() && w.fbs.empty()) return;
    const uint64_t at = RetireEpoch();
    if (image) {
        auto it = w.twins.find(image);
        if (it != w.twins.end()) {
            const uint64_t twin_image = H(it->second->image);
            World::Old o;
            o.free_at = at;
            o.twin = std::move(it->second);
            w.old.push_back(std::move(o));
            w.twins.erase(it);
            auto ds = h.depth_sets.find(twin_image);
            if (ds != h.depth_sets.end()) {
                Host::Retired r;
                r.depth.push_back(ds->second);
                r.free_at = at;
                h.retired.push_back(std::move(r));
                h.depth_sets.erase(ds);
            }
        }
    }
    if (view)
        for (auto& kv : w.twins) {
            auto vt = kv.second->views.find(view);
            if (vt == kv.second->views.end()) continue;
            // The view is used by small framebuffers made for the game's: they go first (the game destroys its own too).
            auto dead = std::make_unique<Twin>();
            dead->views.emplace(view, vt->second);
            World::Old o;
            o.free_at = at;
            o.twin = std::move(dead);
            w.old.push_back(std::move(o));
            kv.second->views.erase(vt);
        }
    if (fb) {
        auto it = w.fbs.find(fb);
        if (it != w.fbs.end()) {
            World::Old o;
            o.free_at = at;
            o.fb = it->second;
            w.old.push_back(std::move(o));
            w.fbs.erase(it);
        }
    }
}

void LodFreeOld(DeviceData& dd, bool all);
void LodReport(Host& h);

// Under h.mu, at each present: what the next frame's world passes do. A level asked for in the menu is
// first rehearsed beside the picture on screen (its small pictures are made, every world pass is judged)
// and goes live once three frames in a row could be drawn small whole; DLAA stays on screen until then.
// A live world that meets something it cannot draw small goes back to full size and rests before it
// is tried again, four times longer after each failure (DX: the Referee's rest). The log says why.
void WorldPlan(Host& h)
{
    World& w = h.world;
    const uint32_t passes = w.t_passes.exchange(0), smaller = w.t_small.exchange(0), would = w.t_would.exchange(0);
    const uint32_t restores = w.t_restores.exchange(0), seeds = w.t_seeds.exchange(0);
    uint8_t hold = static_cast<uint8_t>(w.t_hold.exchange(0));
    h.stats.world_small_passes += smaller;
    h.stats.world_seeds += seeds;
    if (w.is_live) h.stats.world_restores += restores;
    const bool can = g_user_on.load(std::memory_order_relaxed) && h.model.Current().valid() && h.camera.found && (h.dlss_ok || Cfg().copy_test != 0);
    const uint32_t want = can ? g_level.load(std::memory_order_relaxed) : 0;
    if (want != w.level) { // another level, or none: its pictures are made beside the one on screen
        w.level = want;
        w.is_live = false;
        w.good = w.bad = 0;
        w.rest_until = w.rest = 0;
        w.why = 0;
        WorldRetireAll(h);
    }
    if (!hold && passes && restores > kWorldRestores) hold = kHoldInterleaved;
    if (!hold && !passes) hold = kHoldNoWorld;
    if (w.level) {
        if (w.is_live) {
            bool leave = false;
            if (hold == kHoldNoWorld) leave = ++w.bad > 120; // a menu or a loading screen draws no world: wait for it
            else if (hold) leave = true;
            else {
                w.bad = 0;
                if (++w.small_frames % 3600 == 0) w.rest = 0; // it holds: an old failure no longer lengthens the next rest
            }
            if (leave) {
                w.is_live = false;
                w.good = 0;
                w.why = hold;
                w.rest = w.rest ? (std::min<uint64_t>)(w.rest * 4, 108000) : 600;
                w.rest_until = h.frame + w.rest;
                ++w.held_frames;
            }
        } else if (h.frame >= w.rest_until) {
            if (!hold && would == passes) {
                if (++w.good >= 3) { w.is_live = true; w.bad = 0; w.why = 0; }
            } else {
                w.good = 0;
                w.why = hold;
            }
        }
    }
    const bool resting = w.level && !w.is_live && h.frame < w.rest_until;
    w.frame.store(h.frame, std::memory_order_relaxed);
    w.prepare.store(w.level && !w.is_live && !resting ? w.level : 0, std::memory_order_relaxed);
    w.live.store(w.is_live ? w.level : 0, std::memory_order_release);
    // The second method (DX: the Fold): where the world cannot be drawn small, the scene's draws are shaded in
    // blocks and DLSS is given one pixel of each. It has no Balanced: until Balanced becomes Quality (below) it is shown with Quality's blocks, never as DLAA.
    // The world drawn small is still tried again after each rest, beside it, and takes over when it holds.
    const bool world_held = w.level && !w.is_live && w.why && w.why != kHoldNoWorld;
    const char* fold_why = nullptr;
    if (world_held) {
        if (!h.dev->fsr && !Cfg().fold_without_rate) fold_why = h.dev->fsr_why;
        else if (h.init_tried && !h.fold_ok) fold_why = h.fold_why ? h.fold_why : "its pass could not be made";
        else if (h.fold_why) fold_why = h.fold_why;
    }
    // DX (live_dlaa): Balanced held for 300 pictures becomes Quality, so the menu never names a level that is not on screen.
    h.balanced_held = world_held && w.level == 3 ? h.balanced_held + 1 : 0;
    if (h.balanced_held >= 300) {
        h.balanced_held = 0;
        if (g_level.exchange(1) != 1) {
            g_lod_pick_x100.store(0);
            SaveChoices();
            Log("dlss_level api=vulkan asked=Balanced now=Quality why=\"%s\"", kWorldHoldWhy[w.why < kHoldCount ? w.why : 0]);
        }
    }
    const uint32_t fold = world_held && !fold_why ? (w.level == 2 ? 2u : 1u) : 0u;
    const uint32_t shown = w.is_live ? w.level : fold;
    g_level_planned.store(shown, std::memory_order_relaxed);
    g_method_shown.store(w.is_live ? 1u : fold ? 2u : 0u, std::memory_order_relaxed);
    if (fold) ++h.fold_frames;
    if (world_held && (h.fold_said != (fold ? "on" : fold_why) || w.said_level != w.level)) {
        h.fold_said = fold ? "on" : fold_why;
        if (fold)
            Log("world: level %s is shown by the second method (shaders: the scene is shaded in %s blocks and DLSS is given one pixel of each%s). "
                "Why not the first: %s",
                LevelName(w.level), fold == 2 ? "2x2" : "2x1", w.level == 3 ? "; this method has no Balanced, so Quality's blocks are used" : "",
                kWorldHoldWhy[w.why < kHoldCount ? w.why : 0]);
        else
            Log("world: level %s cannot be shown: the world cannot be drawn small (%s) and the shaders method cannot run (%s). DLAA stays on screen.",
                LevelName(w.level), kWorldHoldWhy[w.why < kHoldCount ? w.why : 0], fold_why);
    }
    if (!world_held) h.fold_said = nullptr;
    // The menu's word beside the level: 0 nothing, 1 Preparing, 2 Upscaled, 3 Upscaled Shaders, 4 it cannot be done here (see the log).
    const bool matches = h.stats.level_shown == w.level || (w.level == 3 && h.stats.level_shown == 1 && h.stats.method_shown == 2);
    g_level_word.store(!w.level ? 0 : matches && h.stats.method_shown == 1 ? 2 : matches && h.stats.method_shown == 2 ? 3 : world_held && !fold ? 4 : 1, std::memory_order_relaxed);
    LodRefresh(true);
    h.stats.level = g_level.load(std::memory_order_relaxed);
    h.stats.fold_draws = g_fold_draws.load(std::memory_order_relaxed);
    h.stats.world_hold = w.is_live ? 0u : w.why;
    h.stats.vpj_draws = g_vpj_draws.load(std::memory_order_relaxed);
    h.stats.vpj_still = g_vpj_still.load(std::memory_order_relaxed);
    h.stats.lod_total_x100 = g_lod_total_x100.load(std::memory_order_relaxed);
    LodFreeOld(*h.dev, false);
    LodReport(h);
    if (w.said_level != w.level || w.said_live != w.is_live || w.said_why != w.why) {
        const Selection& s = h.model.Current();
        const uint32_t fw = s.color_info.width, fh = s.color_info.height;
        const uint32_t rw = static_cast<uint32_t>(static_cast<float>(fw) * LevelScale(w.level) + 0.5f), rh = static_cast<uint32_t>(static_cast<float>(fh) * LevelScale(w.level) + 0.5f);
        if (!w.level) Log("world: level DLAA: the world is drawn at full size");
        else if (w.is_live)
            Log("world: level %s is on screen from frame %llu: the world is drawn small at %ux%u and DLSS makes %ux%u (method=world-small)", LevelName(w.level),
                static_cast<unsigned long long>(h.frame + 1), rw, rh, fw, fh);
        else if (resting)
            Log("world: level %s left the screen at frame %llu; DLAA carries on. Why: %s. It is tried again in %llu frames.", LevelName(w.level),
                static_cast<unsigned long long>(h.frame), kWorldHoldWhy[w.why < kHoldCount ? w.why : 0], static_cast<unsigned long long>(w.rest));
        else if (w.why)
            Log("world: level %s is asked for but the world cannot be drawn small yet; DLAA stays on screen. Why: %s (this frame: %u world passes, %u could go small, %u catch-ups)",
                LevelName(w.level), kWorldHoldWhy[w.why < kHoldCount ? w.why : 0], passes, would, restores);
        else Log("world: level %s is being made ready beside the picture on screen (%ux%u)", LevelName(w.level), rw, rh);
        w.said_level = w.level;
        w.said_live = w.is_live;
        w.said_why = w.why;
    }
}

void OnPresent(DeviceData& dd, VkQueue q, const VkPresentInfoKHR& pi, VkResult result)
{
    Host* hp = HostOf(&dd);
    if (!hp) return;
    Host& h = *hp;
    std::lock_guard<std::mutex> l(h.mu);
    if (!h.primary_chain && pi.swapchainCount == 1) h.primary_chain = pi.pSwapchains[0];
    // A secondary window does not retire the main window's frame or its pending receipt.
    if (!h.primary_chain || !pi.pSwapchains || std::find(pi.pSwapchains, pi.pSwapchains + pi.swapchainCount, h.primary_chain) == pi.pSwapchains + pi.swapchainCount) return;
    const bool primary = pi.swapchainCount == 1;
    const auto success = [](VkResult r) { return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR; };
    const auto receipt = h.submitted;
    const bool fresh = primary && success(result) && (!pi.pResults || success(pi.pResults[0])) && receipt.queue == q && receipt.frame == h.frame;
    h.submitted = {};
    if (fresh) {
        ++h.stats.delivered;
        if (receipt.level) ++h.stats.upscaled;
    }
    h.stats.level_shown = fresh ? receipt.level : 0;
    g_level_accepted.store(h.stats.level_shown, std::memory_order_relaxed);
    h.stats.method_shown = fresh ? receipt.method : 0;
    h.stats.render_w = fresh ? receipt.width : 0;
    h.stats.render_h = fresh ? receipt.height : 0;
    if (!success(result)) h.reset_pending = true;
    ++h.frame;
    const uint64_t missed_before = h.model.GetStats().missed;
    uint64_t keys_before[kKeyTypes];
    std::memcpy(keys_before, h.point.learned, sizeof(keys_before));
    const int type_before = h.point.chosen;
    const bool had_point = h.model.PointReadThisFrame() != 0;
    h.model.EndFrame();
    const bool changed = h.point.EndFrame(had_point);
    LogWhy(h, missed_before, keys_before, type_before, had_point);
    if (changed)
        Log("point: from frame %llu the DLSS spot is recognised by key %d (%s) instead of key %d; right lately: 0=%.0f%% 1=%.0f%% 2=%.0f%% 3=%.0f%% 4=%.0f%% 5=%.0f%%",
            static_cast<unsigned long long>(h.frame + 1), h.point.chosen, kKeyNames[h.point.chosen], type_before, h.point.score[0] * 100,
            h.point.score[1] * 100, h.point.score[2] * 100, h.point.score[3] * 100, h.point.score[4] * 100, h.point.score[5] * 100);
    const Selection& s = h.model.Current();
    if (s.depth != h.logged_sel.depth || s.color != h.logged_sel.color) {
        h.point.Forget();
        if (s.valid())
            Log("selection: scene colour %ux%u format %u, depth %ux%u format %u", s.color_info.width, s.color_info.height,
                s.color_info.format, s.depth_info.width, s.depth_info.height, s.depth_info.format);
        else Log("selection: none");
        h.logged_sel = s;
        h.camera = CameraPick{};
        h.camera_known = false;
        h.tracker_reset = h.reset_pending = true;
    }
    // Camera search with this frame's bytes (still in the game's memory).
    if (s.valid() && !h.camera.found) {
        CameraPick cam;
        if (CameraNow(h, &cam)) h.camera_known = true;
    }
    h.camera_known = h.camera.found;
    if (h.camera.found != h.logged_camera) {
        h.logged_camera = h.camera.found;
        if (!h.camera.found) Log("camera: none");
    }
    h.update_bytes.clear();
    h.jitter_written_this_frame = false;
    WorldPlan(h);
    WorldFreeOld(h, false);
    PublishJitter(h);
    ReleaseRetired(h, false);
    if (!h.captured.empty()) SaveCaptured(h, false);
    Publish(h);
    h.stats.frames = h.frame;
    h.stats.selected = s.valid();
    h.stats.camera = h.camera.found;
    h.stats.color_w = s.color_info.width;
    h.stats.color_h = s.color_info.height;
    h.stats.color_format = s.color_info.format;
    h.stats.depth_format = s.depth_info.format;
    h.stats.y_down = h.scene_y_down;
    const auto& ms = h.model.GetStats();
    h.stats.last_draws = ms.last_draws;
    h.stats.last_scene_draws = ms.last_scene_draws;
    h.stats.missed = ms.missed;
    h.stats.contradictions = ms.contradictions;
    h.stats.tag_not_unique = ms.tag_not_unique;
    // The menu's status word.
    g_menu_picture.store(fresh ? 2 : (h.dlss_tried && !h.dlss_ok && !Cfg().copy_test) ? 3 : 1, std::memory_order_relaxed);
    LogFrame(h);
}

// ================================================================ hooks: objects
#define NA_DEV(obj) DeviceData* dd = DeviceOf(obj)

VKAPI_ATTR VkResult VKAPI_CALL CreateImage_h(VkDevice device, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out)
{
    NA_DEV(device);
    VkImageCreateInfo c = *ci;
    bool external = false;
    for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) external = true;
    // Copy access on colour attachments and sampling on depth, so DLSS can read and write them.
    if (!external && !(c.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) && !(c.flags & VK_IMAGE_CREATE_PROTECTED_BIT) && c.tiling == VK_IMAGE_TILING_OPTIMAL && c.imageType == VK_IMAGE_TYPE_2D) {
        if ((c.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && FormatHas(*dd, c.format, VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
            c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        // The shaders method reads the scene colour pixel by pixel.
        if ((c.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && c.samples == VK_SAMPLE_COUNT_1_BIT && !(c.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) &&
            FormatHas(*dd, c.format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            c.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if ((c.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && c.samples == VK_SAMPLE_COUNT_1_BIT &&
            FormatHas(*dd, c.format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            c.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        // The world drawn small copies depth between the game's picture and its small twin (stretched both ways).
        if ((c.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && c.samples == VK_SAMPLE_COUNT_1_BIT && !(c.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) &&
            FormatHas(*dd, c.format, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT))
            c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    VkResult r = dd->d.CreateImage(device, &c, a, out);
    if (r != VK_SUCCESS && c.usage != ci->usage) { c.usage = ci->usage; r = dd->d.CreateImage(device, &c, a, out); }
    if (r != VK_SUCCESS) return r;
    if (!(ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) return r;
    auto info = std::make_unique<ImageInfo>();
    info->format = c.format;
    info->w = c.extent.width;
    info->h = c.extent.height;
    info->mips = c.mipLevels;
    info->layers = c.arrayLayers;
    info->samples = c.samples;
    info->usage = c.usage;
    info->flags = c.flags;
    info->depth = IsDepthFormat(c.format);
    info->stencil = HasStencil(c.format);
    info->layout.store(c.initialLayout);
    uint64_t cls = Mix(Mix(Mix(0xc1a55, c.format), (uint64_t(c.extent.width) << 32) | c.extent.height),
                       Mix(Mix(c.samples, c.mipLevels), Mix(c.arrayLayers, ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT))));
    info->cls = NonZero(cls & ~kSecondaryTag);
    ResourceInfo ri;
    ri.width = c.extent.width;
    ri.height = c.extent.height;
    ri.format = static_cast<uint32_t>(c.format);
    ri.samples = static_cast<uint32_t>(c.samples);
    ri.depth = info->depth;
    const Id id = info->cls;
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_images[H(*out)] = std::move(info);
        ++g_class_refs[id];
    }
    if (Host* h = HostOf(dd)) {
        std::lock_guard<std::mutex> l(h->mu);
        h->model.SetInfo(id, ri);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyImage_h(VkDevice device, VkImage image, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    Id forget = 0;
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        auto it = g_images.find(H(image));
        if (it != g_images.end()) {
            const Id cls = it->second->cls;
            if (--g_class_refs[cls] == 0) { g_class_refs.erase(cls); forget = cls; }
            g_images.erase(it);
        }
    }
    if (Host* h = HostOf(dd)) {
        std::lock_guard<std::mutex> l(h->mu);
        if (forget) {
            h->model.Forget(forget);
            Publish(*h);
        }
        WorldForget(*h, H(image), 0, 0);
        if (h->last_scene_color.load() == image) h->last_scene_color.store(VK_NULL_HANDLE);
        if (h->last_scene_depth.load() == image) h->last_scene_depth.store(VK_NULL_HANDLE);
        auto ds = h->depth_sets.find(H(image));
        if (ds != h->depth_sets.end()) {
            // No device wait: our view is only used inside the game's own command
            // buffers next to the image itself, and the game destroys the image only
            // once the GPU is done with those.
            if (ds->second.set) dd->d.FreeDescriptorSets(device, h->pool, 1, &ds->second.set);
            if (ds->second.sharp_set) dd->d.FreeDescriptorSets(device, h->pool, 1, &ds->second.sharp_set);
            dd->d.DestroyImageView(device, ds->second.view, nullptr);
            h->depth_sets.erase(ds);
        }
        for (auto it = h->fold_sets.begin(); it != h->fold_sets.end();) { // the shaders method's views of this picture, the same way
            if (it->second.color_image != image && it->second.depth_image != image) { ++it; continue; }
            if (it->second.set) dd->d.FreeDescriptorSets(device, h->pool, 1, &it->second.set);
            dd->d.DestroyImageView(device, it->second.color, nullptr);
            dd->d.DestroyImageView(device, it->second.depth, nullptr);
            it = h->fold_sets.erase(it);
        }
    }
    dd->d.DestroyImage(device, image, a);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImageView_h(VkDevice device, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateImageView(device, ci, a, out);
    if (r == VK_SUCCESS) {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_views[H(*out)] = ViewInfo{ci->image, ci->format, ci->viewType, ci->components, ci->subresourceRange};
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyImageView_h(VkDevice device, VkImageView v, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_views.erase(H(v));
    }
    if (Host* h = HostOf(dd)) {
        std::lock_guard<std::mutex> l(h->mu);
        WorldForget(*h, 0, H(v), 0);
    }
    dd->d.DestroyImageView(device, v, a);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer_h(VkDevice device, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateBuffer(device, ci, a, out);
    if (r == VK_SUCCESS) {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_buffers[H(*out)] = BufferInfo{ci->size, VK_NULL_HANDLE, 0};
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyBuffer_h(VkDevice device, VkBuffer b, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_buffers.erase(H(b));
    }
    if (Host* h = HostOf(dd)) {
        std::lock_guard<std::mutex> l(h->mu);
        h->copies.erase(H(b));
    }
    dd->d.DestroyBuffer(device, b, a);
}
VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory_h(VkDevice device, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.AllocateMemory(device, ai, a, out);
    if (r == VK_SUCCESS) {
        MemoryInfo m;
        m.size = ai->allocationSize;
        if (ai->memoryTypeIndex < dd->mem.memoryTypeCount)
            m.coherent = (dd->mem.memoryTypes[ai->memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_mems[H(*out)] = m;
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL FreeMemory_h(VkDevice device, VkDeviceMemory m, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_mems.erase(H(m));
    }
    dd->d.FreeMemory(device, m, a);
}
VKAPI_ATTR VkResult VKAPI_CALL MapMemory_h(VkDevice device, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize size, VkMemoryMapFlags f, void** pp)
{
    NA_DEV(device);
    const VkResult r = dd->d.MapMemory(device, m, off, size, f, pp);
    if (r == VK_SUCCESS) {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        auto it = g_mems.find(H(m));
        if (it != g_mems.end()) {
            it->second.mapped = static_cast<uint8_t*>(*pp);
            it->second.map_offset = off;
            it->second.map_size = size == VK_WHOLE_SIZE ? it->second.size - off : size;
        }
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL UnmapMemory_h(VkDevice device, VkDeviceMemory m)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        auto it = g_mems.find(H(m));
        if (it != g_mems.end()) it->second.mapped = nullptr;
    }
    dd->d.UnmapMemory(device, m);
}
void NoteBind(VkBuffer b, VkDeviceMemory m, VkDeviceSize off)
{
    std::unique_lock<std::shared_mutex> l(g_obj_mu);
    auto it = g_buffers.find(H(b));
    if (it != g_buffers.end()) { it->second.mem = m; it->second.mem_offset = off; }
}
VKAPI_ATTR VkResult VKAPI_CALL BindBufferMemory_h(VkDevice device, VkBuffer b, VkDeviceMemory m, VkDeviceSize off)
{
    NA_DEV(device);
    const VkResult r = dd->d.BindBufferMemory(device, b, m, off);
    if (r == VK_SUCCESS) NoteBind(b, m, off);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL BindBufferMemory2_h(VkDevice device, uint32_t n, const VkBindBufferMemoryInfo* infos)
{
    NA_DEV(device);
    const VkResult r = dd->d.BindBufferMemory2(device, n, infos);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; ++i) NoteBind(infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return r;
}

// ================================================================ LOD Bias, live
// DX swaps the game's samplers when they are bound. Vulkan fixes a sampler's bias when it is made and
// names samplers inside descriptor sets, so here: each texture sampler of the game's (the DX rule,
// native11/sampler_policy.hpp WantsBias) gets a twin for the total in force; whatever the game writes
// into a descriptor set is written with the twin; a set that still holds samplers written for an
// older total is bound through the layer's copy of it, made with the new twins. The game's own sets
// are never rewritten behind its back. What cannot follow (samplers fixed into a set layout, set
// kinds the layer cannot copy) is counted and named in the log.
enum : uint8_t { kLodFollows = 0, kLodLeftImmutable, kLodLeftAfterBind, kLodLeftKind, kLodLeftVariable, kLodLeftMemory, kLodLeftCount };
constexpr const char* kLodLeftWhy[kLodLeftCount] = {
    "", "samplers fixed into a set layout when it was made", "sets that may change while in use (update-after-bind)",
    "sets holding inline data or changeable descriptor kinds", "sets with a size picked when they were made", "no room for a copy of the set"};
struct SamplerRecord {
    VkSamplerCreateInfo ci{};
    struct Twin { int total; VkSampler sampler; };
    std::vector<Twin> twins; // descriptors may retain these until the original sampler is destroyed
};

std::shared_mutex g_smp_mu;
std::unordered_map<uint64_t, SamplerRecord> g_samplers; // the game's texture samplers only
struct LodOld { VkSampler sampler = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE; uint64_t free_at = 0; };
struct LodPool { VkDescriptorPool pool; uint64_t layout; };
std::mutex g_lod_mu; // g_lod_old, g_lod_pools, g_lod_kept_layouts, and every use of the layer's pools
std::vector<LodOld> g_lod_old;
std::vector<LodPool> g_lod_pools;
std::vector<VkDescriptorSetLayout> g_lod_kept_layouts; // layouts the game let go of: kept to the end, the layer's copies are made from them

std::atomic<uint64_t> g_lod_samplers{0}, g_lod_twins{0}, g_lod_swaps{0}, g_lod_copies{0}, g_lod_copy_binds{0}, g_lod_copies_live{0};
std::atomic<uint64_t> g_lod_left[kLodLeftCount]{};

struct LodState { uint64_t gen; int total; };
inline LodState LodNow()
{
    for (;;) {
        const uint64_t g = g_lod_gen.load(std::memory_order_acquire);
        const int t = g_lod_total_x100.load(std::memory_order_relaxed);
        if (g_lod_gen.load(std::memory_order_acquire) == g) return {g, t};
    }
}
inline bool BearsSampler(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_SAMPLER || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; }

// Vulkan retains its existing rule for anisotropic samplers: a surface sampler (anisotropic, or linear and tiling) with mip levels.
bool SamplerWantsBias(const VkSamplerCreateInfo& ci)
{
    if (ci.pNext || ci.compareEnable || ci.unnormalizedCoordinates) return false; // conversions, custom borders, shadow maps: left alone
    const auto tiles = [](VkSamplerAddressMode m) {
        return m == VK_SAMPLER_ADDRESS_MODE_REPEAT || m == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT || m == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    };
    na::native11::SamplerFacts f;
    if (ci.anisotropyEnable) return ci.maxLod > 0.0f;
    f.filter = ci.minFilter == VK_FILTER_LINEAR ? 0x10u : 0u;
    f.address_u = tiles(ci.addressModeU) ? 1u : 3u;
    f.address_v = tiles(ci.addressModeV) ? 1u : 3u;
    f.max_lod = ci.maxLod;
    return na::native11::WantsBias(f);
}

// The sampler to give the driver in place of the game's `s` at this total. `texture`: it is one the rule covers.
VkSampler LodSampler(DeviceData& dd, VkSampler s, int total, bool* texture = nullptr)
{
    if (texture) *texture = false;
    if (!s) return s;
    {
        std::shared_lock<std::shared_mutex> l(g_smp_mu);
        auto it = g_samplers.find(H(s));
        if (it == g_samplers.end()) return s;
        if (texture) *texture = true;
        if (total <= 0) return s;
        for (const auto& t : it->second.twins)
            if (t.total == total) return t.sampler;
    }
    std::unique_lock<std::shared_mutex> l(g_smp_mu);
    auto it = g_samplers.find(H(s));
    if (it == g_samplers.end()) return s;
    for (const auto& t : it->second.twins)
        if (t.total == total) return t.sampler;
    VkSamplerCreateInfo ci = it->second.ci;
    const float limit = dd.props.limits.maxSamplerLodBias > 0.f ? dd.props.limits.maxSamplerLodBias : 15.f;
    ci.mipLodBias = std::clamp(-static_cast<float>(total) / 100.f, -limit, limit); // the total replaces the game's own bias, as on DX
    VkSampler twin = VK_NULL_HANDLE;
    if (dd.d.CreateSampler(dd.device, &ci, nullptr, &twin) != VK_SUCCESS) {
        if (g_lod_left[kLodLeftMemory].fetch_add(1) == 0) Log("lod: the driver refused one more sampler; that sampler keeps the game's own bias");
        return s;
    }
    g_lod_twins.fetch_add(1, std::memory_order_relaxed);
    auto& twins = it->second.twins;
    twins.push_back({total, twin});
    return twin;
}

// The layer's copy of a set is let go (the set was freed, or a newer copy replaces it).
void LodRetireCopy(SetLod& lod)
{
    const VkDescriptorSet c = lod.copy.exchange(VK_NULL_HANDLE);
    if (!c) return;
    g_lod_copies_live.fetch_sub(1, std::memory_order_relaxed);
    LodOld o;
    o.pool = lod.copy_pool;
    o.set = c;
    o.free_at = RetireEpoch();
    std::lock_guard<std::mutex> l(g_lod_mu);
    g_lod_old.push_back(o);
}

// Once per shown picture: what was retired long enough ago is freed. `all`: the device is going.
void LodFreeOld(DeviceData& dd, bool all)
{
    std::unique_lock<std::mutex> l(g_lod_mu);
    if (!all && g_lod_old.empty()) return;
    const uint64_t oldest = all ? UINT64_MAX : OldestRecording(dd);
    size_t keep = 0;
    for (size_t i = 0; i < g_lod_old.size(); ++i) {
        const LodOld& o = g_lod_old[i];
        if (!all && o.free_at >= oldest) { g_lod_old[keep++] = o; continue; }
        if (o.sampler) dd.d.DestroySampler(dd.device, o.sampler, nullptr);
        if (o.set && !all) dd.d.FreeDescriptorSets(dd.device, o.pool, 1, &o.set);
    }
    g_lod_old.resize(keep);
    if (!all) return;
    for (const auto& lp : g_lod_pools) dd.d.DestroyDescriptorPool(dd.device, lp.pool, nullptr);
    g_lod_pools.clear();
    for (VkDescriptorSetLayout sl : g_lod_kept_layouts) dd.d.DestroyDescriptorSetLayout(dd.device, sl, nullptr);
    g_lod_kept_layouts.clear();
    l.unlock();
    std::unique_lock<std::shared_mutex> ls(g_smp_mu);
    for (auto& kv : g_samplers)
        for (const auto& t : kv.second.twins) dd.d.DestroySampler(dd.device, t.sampler, nullptr);
    g_samplers.clear();
}

// A set of the layer's own with the game's layout. Under the set's shard lock (unique).
VkDescriptorSet LodAllocate(DeviceData& dd, const SetInfo& si, VkDescriptorPool* pool)
{
    std::lock_guard<std::mutex> l(g_lod_mu);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &si.layout;
    VkDescriptorSet out = VK_NULL_HANDLE;
    for (auto it = g_lod_pools.rbegin(); it != g_lod_pools.rend(); ++it) {
        if (it->layout != H(si.layout)) continue;
        ai.descriptorPool = it->pool;
        if (dd.d.AllocateDescriptorSets(dd.device, &ai, &out) == VK_SUCCESS) { *pool = it->pool; return out; }
        break; // the newest pool of this layout is full
    }
    constexpr uint32_t kBatch = 16;
    std::vector<VkDescriptorPoolSize> sizes;
    for (const auto& b : si.bindings) {
        if (!b.count) continue;
        bool found = false;
        for (auto& ps : sizes)
            if (ps.type == b.type) { ps.descriptorCount += b.count * kBatch; found = true; }
        if (!found) sizes.push_back({b.type, b.count * kBatch});
    }
    if (sizes.empty()) return VK_NULL_HANDLE;
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pi.maxSets = kBatch;
    pi.poolSizeCount = static_cast<uint32_t>(sizes.size());
    pi.pPoolSizes = sizes.data();
    VkDescriptorPool np = VK_NULL_HANDLE;
    if (dd.d.CreateDescriptorPool(dd.device, &pi, nullptr, &np) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_lod_pools.push_back({np, H(si.layout)});
    ai.descriptorPool = np;
    if (dd.d.AllocateDescriptorSets(dd.device, &ai, &out) != VK_SUCCESS) return VK_NULL_HANDLE;
    *pool = np;
    return out;
}

// At a bind: the set to give the driver in place of the game's `set`, which holds samplers written for
// an older total. Makes the layer's copy when there is none for this total.
VkDescriptorSet LodCopyFor(DeviceData& dd, VkDescriptorSet set, const LodState& now)
{
    SetShard& sh = SetShardOf(H(set));
    std::unique_lock<std::shared_mutex> l(sh.mu);
    auto st = sh.sets.find(H(set));
    if (st == sh.sets.end() || !st->second.lod) return set;
    SetInfo& si = st->second;
    SetLod& lod = *si.lod;
    if (lod.clean_gen.load(std::memory_order_relaxed) == now.gen) return set;
    if (!lod.copy_dirty.load(std::memory_order_relaxed) && lod.copy_gen.load(std::memory_order_relaxed) == now.gen) {
        if (const VkDescriptorSet c = lod.copy.load(std::memory_order_relaxed)) return c; // another thread made it meanwhile
    }
    bool old = false;
    for (const auto& kv : lod.tex) old = old || kv.second.gen != now.gen;
    if (!old) {
        lod.clean_gen.store(now.gen, std::memory_order_relaxed);
        return set;
    }
    const auto left = [&](uint8_t why) {
        if (lod.left_gen.exchange(now.gen) != now.gen) g_lod_left[why].fetch_add(1, std::memory_order_relaxed);
        return set;
    };
    if (si.no_copy || !si.layout) return left(si.no_copy ? si.no_copy : static_cast<uint8_t>(kLodLeftKind));
    LodRetireCopy(lod);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    const VkDescriptorSet copy = LodAllocate(dd, si, &pool);
    if (!copy) return left(kLodLeftMemory);
    // Everything the game's set holds, then the texture samplers again as twins for this total.
    std::vector<VkCopyDescriptorSet> copies;
    for (const auto& b : si.bindings) {
        if (!b.count || (b.immutable && b.type == VK_DESCRIPTOR_TYPE_SAMPLER)) continue;
        VkCopyDescriptorSet c{VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
        c.srcSet = set;
        c.dstSet = copy;
        c.srcBinding = c.dstBinding = b.binding;
        c.descriptorCount = b.count;
        copies.push_back(c);
    }
    if (!copies.empty()) dd.d.UpdateDescriptorSets(dd.device, 0, nullptr, static_cast<uint32_t>(copies.size()), copies.data());
    std::vector<VkDescriptorImageInfo> infos;
    std::vector<VkWriteDescriptorSet> writes;
    infos.reserve(lod.tex.size());
    {
        std::shared_lock<std::shared_mutex> lo(g_obj_mu);
        for (const auto& kv : lod.tex) {
            const SetLod::Tex& t = kv.second;
            // A picture the game has destroyed since is not named again (its descriptor is not one the game can still use).
            if (t.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && (!t.view || !g_views.count(H(t.view)))) continue;
            infos.push_back({VK_NULL_HANDLE, t.view, t.layout});
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = copy;
            w.dstBinding = static_cast<uint32_t>(kv.first >> 32);
            w.dstArrayElement = static_cast<uint32_t>(kv.first);
            w.descriptorCount = 1;
            w.descriptorType = t.type;
            writes.push_back(w);
        }
    }
    for (size_t i = 0; i < writes.size(); ++i) {
        const uint64_t key = (uint64_t(writes[i].dstBinding) << 32) | writes[i].dstArrayElement;
        infos[i].sampler = LodSampler(dd, lod.tex[key].sampler, now.total);
        writes[i].pImageInfo = &infos[i];
    }
    if (!writes.empty()) dd.d.UpdateDescriptorSets(dd.device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    lod.copy_pool = pool;
    lod.copy_dirty.store(false, std::memory_order_relaxed);
    lod.copy_gen.store(now.gen, std::memory_order_relaxed);
    lod.copy.store(copy, std::memory_order_release);
    g_lod_copies.fetch_add(1, std::memory_order_relaxed);
    g_lod_copies_live.fetch_add(1, std::memory_order_relaxed);
    return copy;
}

// The game writes samplers into a set: the twins go to the driver in their place (`out`, `n` of them),
// and the set remembers what the game named. Returns the layer's copy of the set when it has a
// current one (the write is then repeated on it), else null.
VkDescriptorSet LodNoteWrite(DeviceData& dd, VkDescriptorSet set, uint32_t binding, uint32_t first, VkDescriptorType type, const uint8_t* infos, size_t stride,
                             uint32_t n, VkDescriptorImageInfo* out, const LodState& now, bool* swapped)
{
    thread_local std::vector<uint8_t> texture;
    texture.assign(n, 0);
    for (uint32_t k = 0; k < n; ++k) {
        std::memcpy(&out[k], infos + k * stride, sizeof(VkDescriptorImageInfo));
        bool tex = false;
        const VkSampler twin = LodSampler(dd, out[k].sampler, now.total, &tex);
        texture[k] = static_cast<uint8_t>(tex ? 1 : 0);
        if (twin != out[k].sampler) *swapped = true;
    }
    SetShard& sh = SetShardOf(H(set));
    std::unique_lock<std::shared_mutex> l(sh.mu);
    auto st = sh.sets.find(H(set));
    if (st == sh.sets.end()) return VK_NULL_HANDLE; // a set the layer never saw allocated: the game's own samplers go through
    SetInfo& si = st->second;
    for (const auto& b : si.bindings)
        if (b.binding == binding && b.immutable) return VK_NULL_HANDLE; // the sampler field means nothing here
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t key = (uint64_t(binding) << 32) | (first + k);
        VkDescriptorImageInfo game;
        std::memcpy(&game, infos + k * stride, sizeof(game));
        if (texture[k]) {
            if (!si.lod) si.lod = std::make_unique<SetLod>();
            si.lod->tex[key] = {game.sampler, type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? game.imageView : VK_NULL_HANDLE, game.imageLayout, type, now.gen};
            const VkSampler twin = LodSampler(dd, game.sampler, now.total);
            if (twin != game.sampler) g_lod_swaps.fetch_add(1, std::memory_order_relaxed);
            out[k].sampler = twin;
        } else {
            if (si.lod) si.lod->tex.erase(key);
            out[k].sampler = game.sampler;
        }
    }
    if (!si.lod) return VK_NULL_HANDLE;
    if (si.lod->copy_dirty.load(std::memory_order_relaxed) || si.lod->copy_gen.load(std::memory_order_relaxed) != now.gen) return VK_NULL_HANDLE;
    return si.lod->copy.load(std::memory_order_relaxed);
}
// The layer's current copy of a set, if it has one (any other write of the game's is repeated on it).
VkDescriptorSet LodCopyOf(VkDescriptorSet set, const LodState& now)
{
    SetShard& sh = SetShardOf(H(set));
    std::shared_lock<std::shared_mutex> l(sh.mu);
    auto st = sh.sets.find(H(set));
    if (st == sh.sets.end() || !st->second.lod) return VK_NULL_HANDLE;
    const SetLod& lod = *st->second.lod;
    if (lod.copy_dirty.load(std::memory_order_relaxed) || lod.copy_gen.load(std::memory_order_relaxed) != now.gen) return VK_NULL_HANDLE;
    return lod.copy.load(std::memory_order_relaxed);
}

// Once per shown picture, under h.mu: the numbers, and one log line once a new total has had two seconds to spread.
void LodReport(Host& h)
{
    NaVkStats& st = h.stats;
    st.samplers_biased = g_lod_twins.load(std::memory_order_relaxed);
    st.lod_twins = st.samplers_biased;
    st.lod_swaps = g_lod_swaps.load(std::memory_order_relaxed);
    st.lod_shadows = g_lod_copies.load(std::memory_order_relaxed);
    uint64_t left = 0;
    for (int i = 1; i < kLodLeftCount; ++i) left += g_lod_left[i].load(std::memory_order_relaxed);
    st.lod_left = left;
    static uint64_t said_gen = ~0ull, since = 0;
    const LodState now = LodNow();
    if (said_gen == now.gen) return;
    if (++since < 120) return;
    since = 0;
    said_gen = now.gen;
    std::string why;
    for (int i = 1; i < kLodLeftCount; ++i)
        if (const uint64_t n = g_lod_left[i].load(std::memory_order_relaxed)) {
            char t[160];
            std::snprintf(t, sizeof t, "%s%llu: %s", why.empty() ? "" : "; ", static_cast<unsigned long long>(n), kLodLeftWhy[i]);
            why += t;
        }
    Log("lod: total -%.2f in force (%s). The game has %llu texture samplers; %llu twins made so far, %llu sampler entries written as twins, "
        "%llu sets bound through a copy (%llu alive). Left behind: %s",
        now.total / 100.0, g_lod_pick_x100.load() ? "picked by hand" : "set by the level", static_cast<unsigned long long>(g_lod_samplers.load()),
        static_cast<unsigned long long>(st.lod_twins), static_cast<unsigned long long>(st.lod_swaps), static_cast<unsigned long long>(st.lod_shadows),
        static_cast<unsigned long long>(g_lod_copies_live.load()), why.empty() ? "nothing" : why.c_str());
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSampler_h(VkDevice device, const VkSamplerCreateInfo* ci, const VkAllocationCallbacks* a, VkSampler* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateSampler(device, ci, a, out);
    if (r != VK_SUCCESS || !HostOf(dd) || !SamplerWantsBias(*ci)) return r;
    {
        std::unique_lock<std::shared_mutex> l(g_smp_mu);
        SamplerRecord rec;
        rec.ci = *ci;
        g_samplers[H(*out)] = std::move(rec);
    }
    g_lod_samplers.fetch_add(1, std::memory_order_relaxed);
    LodSampler(*dd, *out, LodNow().total); // its twin for the total in force is made now, not at the first draw
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroySampler_h(VkDevice device, VkSampler s, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    std::vector<VkSampler> twins;
    {
        std::unique_lock<std::shared_mutex> l(g_smp_mu);
        auto it = g_samplers.find(H(s));
        if (it != g_samplers.end()) {
            for (const auto& t : it->second.twins) twins.push_back(t.sampler);
            g_samplers.erase(it);
            g_lod_samplers.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    for (VkSampler t : twins) dd->d.DestroySampler(device, t, nullptr); // the game uses nothing made with its sampler any more
    dd->d.DestroySampler(device, s, a);
}

template <class AttDesc, class SubDesc>
void NoteRenderPass(VkRenderPass rp, uint32_t na, const AttDesc* atts, uint32_t ns, const SubDesc* subs)
{
    RenderPassInfo info;
    for (uint32_t i = 0; i < na; ++i) {
        info.atts.push_back({atts[i].format, atts[i].loadOp, atts[i].finalLayout, atts[i].stencilLoadOp, atts[i].initialLayout});
    }
    for (uint32_t i = 0; i < ns; ++i) {
        RenderPassInfo::Sub s;
        if (subs[i].colorAttachmentCount && subs[i].pColorAttachments) s.color0 = subs[i].pColorAttachments[0].attachment;
        if (subs[i].pDepthStencilAttachment) s.depth = subs[i].pDepthStencilAttachment->attachment;
        info.subs.push_back(s);
    }
    std::unique_lock<std::shared_mutex> l(g_obj_mu);
    g_passes[H(rp)] = std::move(info);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass_h(VkDevice device, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateRenderPass(device, ci, a, out);
    if (r == VK_SUCCESS) NoteRenderPass(*out, ci->attachmentCount, ci->pAttachments, ci->subpassCount, ci->pSubpasses);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass2_h(VkDevice device, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateRenderPass2(device, ci, a, out);
    if (r == VK_SUCCESS) NoteRenderPass(*out, ci->attachmentCount, ci->pAttachments, ci->subpassCount, ci->pSubpasses);
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyRenderPass_h(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_passes.erase(H(rp));
    }
    dd->d.DestroyRenderPass(device, rp, a);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer_h(VkDevice device, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateFramebuffer(device, ci, a, out);
    if (r == VK_SUCCESS) {
        FramebufferInfo f;
        f.imageless = (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0;
        if (!f.imageless && ci->pAttachments) f.views.assign(ci->pAttachments, ci->pAttachments + ci->attachmentCount);
        f.w = ci->width;
        f.h = ci->height;
        f.layers = ci->layers;
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_fbs[H(*out)] = std::move(f);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyFramebuffer_h(VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_fbs.erase(H(fb));
    }
    if (Host* h = HostOf(dd)) {
        std::lock_guard<std::mutex> l(h->mu);
        WorldForget(*h, 0, 0, H(fb));
    }
    dd->d.DestroyFramebuffer(device, fb, a);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateGraphicsPipelines_h(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                                         const VkAllocationCallbacks* a, VkPipeline* out)
{
    NA_DEV(device);
    // The shaders method shades the scene's draws in blocks. Vulkan takes that rate from the command list only
    // when the pipeline says so, so each pipeline is made to say so (the list is then always given a rate before
    // a draw: one per pixel, unless the method is on and the draw is a scene draw). A pipeline that sets a rate
    // of its own, or is put together from pipeline libraries, is left exactly as the game made it.
    std::vector<uint8_t> ours(n, 0);
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    bool made = false;
    if (dd->fsr && HostOf(dd)) {
        std::vector<VkGraphicsPipelineCreateInfo> cis(ci, ci + n);
        std::vector<VkPipelineDynamicStateCreateInfo> dyns(n);
        std::vector<std::vector<VkDynamicState>> states(n);
        bool any = false;
        for (uint32_t i = 0; i < n; ++i) {
            bool leave = (ci[i].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0;
            for (auto* p = static_cast<const VkBaseInStructure*>(ci[i].pNext); p; p = p->pNext)
                leave = leave || p->sType == VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR ||
                        p->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || p->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
            if (const auto* ds = ci[i].pDynamicState) {
                states[i].assign(ds->pDynamicStates, ds->pDynamicStates + ds->dynamicStateCount);
                for (VkDynamicState st : states[i]) leave = leave || st == VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;
                dyns[i] = *ds;
            } else dyns[i] = VkPipelineDynamicStateCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            if (leave) continue;
            states[i].push_back(VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR);
            dyns[i].dynamicStateCount = static_cast<uint32_t>(states[i].size());
            dyns[i].pDynamicStates = states[i].data();
            cis[i].pDynamicState = &dyns[i];
            ours[i] = 1;
            any = true;
        }
        if (any) {
            r = dd->d.CreateGraphicsPipelines(device, cache, n, cis.data(), a, out);
            made = r == VK_SUCCESS || r == VK_PIPELINE_COMPILE_REQUIRED;
            if (!made) std::fill(ours.begin(), ours.end(), uint8_t(0)); // refused that way: made exactly as the game asked
        }
    }
    if (!made) r = dd->d.CreateGraphicsPipelines(device, cache, n, ci, a, out);
    if (r == VK_SUCCESS || r == VK_PIPELINE_COMPILE_REQUIRED) {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        for (uint32_t i = 0; i < n; ++i) {
            if (!out[i]) continue;
            PipelineInfo p;
            bool dynamic_depth_test = false;
            if (const auto* ds = ci[i].pDynamicState) {
                for (uint32_t k = 0; k < ds->dynamicStateCount; ++k) {
                    const VkDynamicState st = ds->pDynamicStates[k];
                    if (st == VK_DYNAMIC_STATE_VIEWPORT || st == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) p.dynamic_viewport = true;
                    else if (st == VK_DYNAMIC_STATE_SCISSOR || st == VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT) p.dynamic_scissor = true;
                    else if (st == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE) dynamic_depth_test = true;
                }
            }
            if (!p.dynamic_viewport && ci[i].pViewportState && ci[i].pViewportState->pViewports && ci[i].pViewportState->viewportCount)
                p.viewport_h = ci[i].pViewportState->pViewports[0].height;
            // Tested against depth (DX: a scene draw for jitter writes the scene depth with the depth test on).
            p.depth_test = dynamic_depth_test || (ci[i].pDepthStencilState && ci[i].pDepthStencilState->depthTestEnable);
            p.block_rate = ours[i] != 0;
            g_pipes[H(out[i])] = p;
        }
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyPipeline_h(VkDevice device, VkPipeline p, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_obj_mu);
        g_pipes.erase(H(p));
    }
    dd->d.DestroyPipeline(device, p, a);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateDescriptorSetLayout_h(VkDevice device, const VkDescriptorSetLayoutCreateInfo* ci, const VkAllocationCallbacks* a,
                                                           VkDescriptorSetLayout* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateDescriptorSetLayout(device, ci, a, out);
    if (r == VK_SUCCESS) {
        SetLayoutInfo s;
        if (ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT) s.no_copy = kLodLeftAfterBind;
        else if (ci->flags & ~VkDescriptorSetLayoutCreateFlags(0)) s.no_copy = kLodLeftKind; // push descriptors, descriptor buffers, host-only pools
        for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
                const auto* bf = reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo*>(p);
                for (uint32_t i = 0; i < bf->bindingCount; ++i) {
                    if (bf->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) s.no_copy = kLodLeftVariable;
                    else if (bf->pBindingFlags[i] & (VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT) && !s.no_copy)
                        s.no_copy = kLodLeftAfterBind;
                }
            } else if (!s.no_copy) s.no_copy = kLodLeftKind; // changeable descriptor kinds and the like
        for (uint32_t i = 0; i < ci->bindingCount; ++i) {
            SetLayoutInfo::B b{ci->pBindings[i].binding, ci->pBindings[i].descriptorCount, ci->pBindings[i].descriptorType, ci->pBindings[i].stageFlags};
            b.immutable = BearsSampler(b.type) && ci->pBindings[i].pImmutableSamplers != nullptr;
            if (b.immutable) { // fixed for good when the layout is made: they cannot follow the menu
                std::shared_lock<std::shared_mutex> ls(g_smp_mu);
                for (uint32_t k = 0; k < b.count; ++k)
                    if (g_samplers.count(H(ci->pBindings[i].pImmutableSamplers[k]))) g_lod_left[kLodLeftImmutable].fetch_add(1, std::memory_order_relaxed);
            }
            if (b.type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK || b.type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT) s.no_copy = kLodLeftKind;
            s.bindings.push_back(b);
            if (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || b.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) s.dynamic.push_back(b);
            if ((b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) && (b.stages & kVertexStages))
                s.vertex_ubo = true;
        }
        std::sort(s.dynamic.begin(), s.dynamic.end(), [](const auto& x, const auto& y) { return x.binding < y.binding; });
        std::unique_lock<std::shared_mutex> l(g_layout_mu);
        g_set_layouts[H(*out)] = std::move(s);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorSetLayout_h(VkDevice device, VkDescriptorSetLayout s, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_layout_mu);
        g_set_layouts.erase(H(s));
    }
    // Sets made from a layout outlive it, and the layer's copies of those sets are made from it: with no
    // allocator of the game's own in the way it is kept until the device goes (a layout is a small thing).
    if (s && !a && HostOf(dd)) {
        std::lock_guard<std::mutex> l(g_lod_mu);
        g_lod_kept_layouts.push_back(s);
        return;
    }
    dd->d.DestroyDescriptorSetLayout(device, s, a);
}
// The pool's sets are gone (pool reset or destroyed). The pool is externally synchronised by the game.
void ForgetPoolSets(uint64_t pool)
{
    std::vector<uint64_t> sets;
    {
        std::lock_guard<std::mutex> l(g_pool_mu);
        auto it = g_pool_sets.find(pool);
        if (it == g_pool_sets.end()) return;
        sets.swap(it->second);
        g_pool_sets.erase(it);
    }
    for (uint64_t h : sets) {
        SetShard& sh = SetShardOf(h);
        std::unique_lock<std::shared_mutex> l(sh.mu);
        auto it = sh.sets.find(h);
        if (it == sh.sets.end()) continue;
        if (it->second.lod) LodRetireCopy(*it->second.lod);
        sh.sets.erase(it);
    }
}
VKAPI_ATTR VkResult VKAPI_CALL AllocateDescriptorSets_h(VkDevice device, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.AllocateDescriptorSets(device, ai, out);
    if (r == VK_SUCCESS) {
        for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) {
            SetInfo s;
            {
                std::shared_lock<std::shared_mutex> l(g_layout_mu);
                auto lt = g_set_layouts.find(H(ai->pSetLayouts[i]));
                if (lt != g_set_layouts.end()) {
                    s.bindings = lt->second.bindings;
                    s.dynamic = lt->second.dynamic;
                    s.no_copy = lt->second.no_copy;
                    s.layout = ai->pSetLayouts[i];
                }
            }
            SetShard& sh = SetShardOf(H(out[i]));
            std::unique_lock<std::shared_mutex> l(sh.mu);
            sh.sets[H(out[i])] = std::move(s);
        }
        std::lock_guard<std::mutex> l(g_pool_mu);
        auto& pool = g_pool_sets[H(ai->descriptorPool)];
        for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) pool.push_back(H(out[i]));
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL FreeDescriptorSets_h(VkDevice device, VkDescriptorPool pool, uint32_t n, const VkDescriptorSet* sets)
{
    NA_DEV(device);
    for (uint32_t i = 0; i < n; ++i) {
        if (!sets[i]) continue;
        SetShard& sh = SetShardOf(H(sets[i]));
        std::unique_lock<std::shared_mutex> l(sh.mu);
        auto it = sh.sets.find(H(sets[i]));
        if (it == sh.sets.end()) continue;
        if (it->second.lod) LodRetireCopy(*it->second.lod);
        sh.sets.erase(it);
    }
    return dd->d.FreeDescriptorSets(device, pool, n, sets);
}
VKAPI_ATTR VkResult VKAPI_CALL ResetDescriptorPool_h(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags f)
{
    NA_DEV(device);
    ForgetPoolSets(H(pool));
    return dd->d.ResetDescriptorPool(device, pool, f);
}
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorPool_h(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    ForgetPoolSets(H(pool));
    dd->d.DestroyDescriptorPool(device, pool, a);
}

// Notes one uniform-buffer descriptor (vertex-visible only). Under the set's shard lock (unique).
void NoteUbo(SetInfo& s, uint32_t binding, uint32_t element, VkDescriptorType type, const VkDescriptorBufferInfo& bi)
{
    if (type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) return;
    bool vertex = false;
    for (const auto& b : s.bindings)
        if (b.binding == binding) vertex = (b.stages & kVertexStages) != 0;
    if (!vertex) return;
    SetInfo::Ubo u;
    u.buffer = bi.buffer;
    u.offset = bi.offset;
    u.range = bi.range;
    if (u.range == VK_WHOLE_SIZE) {
        std::shared_lock<std::shared_mutex> l(g_obj_mu);
        auto bt = g_buffers.find(H(bi.buffer));
        u.range = bt != g_buffers.end() && bt->second.size > bi.offset ? bt->second.size - bi.offset : 0;
    }
    u.dynamic = type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    s.ubos[(uint64_t(binding) << 32) | element] = u;
}

// Descriptor array elements spill into the next bindings (Vulkan's consecutive-binding rule); kept simple: same binding.
VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSets_h(VkDevice device, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c)
{
    NA_DEV(device);
    // Only uniform-buffer writes matter to us; images, samplers and storage
    // buffers (most of a game's updates) pass straight through, with no lock.
    for (uint32_t i = 0; i < nw; ++i) {
        if (!w[i].pBufferInfo) continue;
        if (w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && w[i].descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
        SetShard& sh = SetShardOf(H(w[i].dstSet));
        std::unique_lock<std::shared_mutex> l(sh.mu);
        auto it = sh.sets.find(H(w[i].dstSet));
        if (it == sh.sets.end()) continue;
        for (uint32_t k = 0; k < w[i].descriptorCount; ++k)
            NoteUbo(it->second, w[i].dstBinding, w[i].dstArrayElement + k, w[i].descriptorType, w[i].pBufferInfo[k]);
    }
    for (uint32_t i = 0; i < nc; ++i) {
        const uint64_t sh_src = H(c[i].srcSet), sh_dst = H(c[i].dstSet);
        const uint32_t a = SetShardIndex(sh_src), b = SetShardIndex(sh_dst);
        // Both shards, always lower index first (no deadlock with another copy).
        std::unique_lock<std::shared_mutex> l1(g_set_shards[a < b ? a : b].mu);
        std::unique_lock<std::shared_mutex> l2;
        if (a != b) l2 = std::unique_lock<std::shared_mutex>(g_set_shards[a < b ? b : a].mu);
        auto& src_sets = g_set_shards[a].sets;
        auto& dst_sets = g_set_shards[b].sets;
        auto st = src_sets.find(sh_src);
        auto dt = dst_sets.find(sh_dst);
        if (st == src_sets.end() || dt == dst_sets.end()) continue;
        // LOD Bias: what the copied descriptors carry goes with them, and the layer's copy of the target is made again.
        if (st->second.lod || dt->second.lod) {
            for (uint32_t k = 0; k < c[i].descriptorCount; ++k) {
                const uint64_t dkey = (uint64_t(c[i].dstBinding) << 32) | (c[i].dstArrayElement + k);
                const SetLod::Tex* t = nullptr;
                if (st->second.lod) {
                    auto f = st->second.lod->tex.find((uint64_t(c[i].srcBinding) << 32) | (c[i].srcArrayElement + k));
                    if (f != st->second.lod->tex.end()) t = &f->second;
                }
                if (t) {
                    if (!dt->second.lod) dt->second.lod = std::make_unique<SetLod>();
                    const SetLod::Tex copy = *t;
                    dt->second.lod->tex[dkey] = copy;
                    dt->second.lod->clean_gen.store(~0ull, std::memory_order_relaxed);
                } else if (dt->second.lod) dt->second.lod->tex.erase(dkey);
            }
            if (dt->second.lod) dt->second.lod->copy_dirty.store(true, std::memory_order_relaxed);
        }
        if (st->second.ubos.empty()) continue;
        for (uint32_t k = 0; k < c[i].descriptorCount; ++k) {
            auto u = st->second.ubos.find((uint64_t(c[i].srcBinding) << 32) | (c[i].srcArrayElement + k));
            if (u != st->second.ubos.end()) dt->second.ubos[(uint64_t(c[i].dstBinding) << 32) | (c[i].dstArrayElement + k)] = u->second;
        }
    }
    // LOD Bias: samplers the game names are written as their twins for the total in force, and a set the
    // layer holds a copy of gets every write on the copy too (the game may only write a set that nothing
    // on its way to the screen still uses, and the copy is used exactly where the set is).
    if (HostOf(dd) && nw) {
        const LodState now = LodNow();
        const bool copies_live = g_lod_copies_live.load(std::memory_order_relaxed) != 0;
        thread_local std::vector<VkWriteDescriptorSet> ww;
        thread_local std::vector<VkDescriptorImageInfo> infos;
        size_t total = 0;
        for (uint32_t i = 0; i < nw; ++i)
            if (BearsSampler(w[i].descriptorType) && w[i].pImageInfo) total += w[i].descriptorCount;
        if (total || copies_live) {
            infos.resize(total);
            ww.assign(w, w + nw);
            size_t at = 0;
            bool changed = false;
            for (uint32_t i = 0; i < nw; ++i) {
                VkDescriptorSet copy = VK_NULL_HANDLE;
                if (BearsSampler(w[i].descriptorType) && w[i].pImageInfo && w[i].descriptorCount) {
                    copy = LodNoteWrite(*dd, w[i].dstSet, w[i].dstBinding, w[i].dstArrayElement, w[i].descriptorType, reinterpret_cast<const uint8_t*>(w[i].pImageInfo),
                                        sizeof(VkDescriptorImageInfo), w[i].descriptorCount, &infos[at], now, &changed);
                    ww[i].pImageInfo = &infos[at];
                    at += w[i].descriptorCount;
                } else if (copies_live) copy = LodCopyOf(w[i].dstSet, now);
                if (copy) {
                    VkWriteDescriptorSet m = ww[i];
                    m.dstSet = copy;
                    ww.push_back(m);
                    changed = true;
                }
            }
            if (changed) {
                dd->d.UpdateDescriptorSets(device, static_cast<uint32_t>(ww.size()), ww.data(), nc, c);
                return;
            }
        }
    }
    dd->d.UpdateDescriptorSets(device, nw, w, nc, c);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateDescriptorUpdateTemplate_h(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* ci,
                                                                const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.CreateDescriptorUpdateTemplate(device, ci, a, out);
    if (r == VK_SUCCESS) {
        TemplateInfo t;
        t.entries.assign(ci->pDescriptorUpdateEntries, ci->pDescriptorUpdateEntries + ci->descriptorUpdateEntryCount);
        t.for_sets = ci->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
        for (const auto& e : t.entries)
            if (e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || e.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) t.has_ubo = true;
        // LOD Bias: which entries name samplers, and how many bytes of the caller's data the template reads.
        bool sized = true;
        for (const auto& e : t.entries) {
            size_t one = 0;
            switch (e.descriptorType) {
            case VK_DESCRIPTOR_TYPE_SAMPLER: case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: one = sizeof(VkDescriptorImageInfo); break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: one = sizeof(VkDescriptorBufferInfo); break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: one = sizeof(VkBufferView); break;
            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: one = sizeof(VkAccelerationStructureKHR); break;
            default: sized = false; break;
            }
            if (e.descriptorCount && one) t.span = (std::max)(t.span, e.offset + size_t(e.descriptorCount - 1) * e.stride + one);
            t.bears.push_back(static_cast<uint8_t>(BearsSampler(e.descriptorType) && e.descriptorCount ? 1 : 0));
            t.has_tex = t.has_tex || t.bears.back() != 0;
        }
        if (!sized) { t.span = 0; t.has_tex = false; }
        std::unique_lock<std::shared_mutex> l(g_layout_mu);
        g_templates[H(*out)] = std::move(t);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorUpdateTemplate_h(VkDevice device, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::unique_lock<std::shared_mutex> l(g_layout_mu);
        g_templates.erase(H(t));
    }
    dd->d.DestroyDescriptorUpdateTemplate(device, t, a);
}
VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSetWithTemplate_h(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate t, const void* data)
{
    NA_DEV(device);
    if (data) {
        std::shared_lock<std::shared_mutex> lt(g_layout_mu); // the template stays alive while we read it
        auto tt = g_templates.find(H(t));
        if (tt != g_templates.end() && tt->second.for_sets && tt->second.has_ubo) {
            SetShard& sh = SetShardOf(H(set));
            std::unique_lock<std::shared_mutex> l(sh.mu);
            auto st = sh.sets.find(H(set));
            if (st != sh.sets.end())
                for (const auto& e : tt->second.entries) {
                    if (e.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && e.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) continue;
                    for (uint32_t k = 0; k < e.descriptorCount; ++k) {
                        const auto* bi = reinterpret_cast<const VkDescriptorBufferInfo*>(static_cast<const uint8_t*>(data) + e.offset + k * e.stride);
                        NoteUbo(st->second, e.dstBinding, e.dstArrayElement + k, e.descriptorType, *bi);
                    }
                }
        }
    }
    // LOD Bias, as in UpdateDescriptorSets_h: the twins are written, and the layer's copy of the set gets the write too.
    if (data && HostOf(dd)) {
        const LodState now = LodNow();
        thread_local std::vector<uint8_t> buf;
        VkDescriptorSet copy = VK_NULL_HANDLE;
        bool patched = false;
        {
            std::shared_lock<std::shared_mutex> lt(g_layout_mu);
            auto tt = g_templates.find(H(t));
            if (tt != g_templates.end() && tt->second.for_sets && tt->second.has_tex && tt->second.span) {
                const TemplateInfo& ti = tt->second;
                buf.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + ti.span);
                thread_local std::vector<VkDescriptorImageInfo> out;
                for (size_t i = 0; i < ti.entries.size(); ++i) {
                    if (!ti.bears[i]) continue;
                    const auto& e = ti.entries[i];
                    out.resize(e.descriptorCount);
                    bool changed = false;
                    copy = LodNoteWrite(*dd, set, e.dstBinding, e.dstArrayElement, e.descriptorType, static_cast<const uint8_t*>(data) + e.offset, e.stride,
                                        e.descriptorCount, out.data(), now, &changed);
                    for (uint32_t k = 0; k < e.descriptorCount; ++k) std::memcpy(buf.data() + e.offset + k * e.stride, &out[k], sizeof(VkDescriptorImageInfo));
                }
                patched = true;
            }
        }
        if (!patched && g_lod_copies_live.load(std::memory_order_relaxed)) copy = LodCopyOf(set, now);
        const void* given = patched ? buf.data() : data;
        dd->d.UpdateDescriptorSetWithTemplate(device, set, t, given);
        if (copy) dd->d.UpdateDescriptorSetWithTemplate(device, copy, t, given);
        return;
    }
    dd->d.UpdateDescriptorSetWithTemplate(device, set, t, data);
}
// Push descriptors: written into the command list itself, so the twin for the total in force is all it takes.
VKAPI_ATTR void VKAPI_CALL CmdPushDescriptorSetKHR_h(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set, uint32_t nw,
                                                     const VkWriteDescriptorSet* w)
{
    DeviceData* dd = DeviceOf(cb);
    size_t total = 0;
    for (uint32_t i = 0; i < nw; ++i)
        if (BearsSampler(w[i].descriptorType) && w[i].pImageInfo) total += w[i].descriptorCount;
    if (total && HostOf(dd)) {
        const int lod = LodNow().total;
        thread_local std::vector<VkWriteDescriptorSet> ww;
        thread_local std::vector<VkDescriptorImageInfo> infos;
        ww.assign(w, w + nw);
        infos.resize(total);
        size_t at = 0;
        for (uint32_t i = 0; i < nw; ++i) {
            if (!(BearsSampler(w[i].descriptorType) && w[i].pImageInfo)) continue;
            for (uint32_t k = 0; k < w[i].descriptorCount; ++k) {
                infos[at + k] = w[i].pImageInfo[k];
                const VkSampler twin = LodSampler(*dd, infos[at + k].sampler, lod);
                if (twin != infos[at + k].sampler) g_lod_swaps.fetch_add(1, std::memory_order_relaxed);
                infos[at + k].sampler = twin;
            }
            ww[i].pImageInfo = &infos[at];
            at += w[i].descriptorCount;
        }
        dd->d.CmdPushDescriptorSetKHR(cb, bp, layout, set, nw, ww.data());
        return;
    }
    dd->d.CmdPushDescriptorSetKHR(cb, bp, layout, set, nw, w);
}
VKAPI_ATTR void VKAPI_CALL CmdPushDescriptorSetWithTemplateKHR_h(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout layout, uint32_t set,
                                                                 const void* data)
{
    DeviceData* dd = DeviceOf(cb);
    if (data && HostOf(dd)) {
        thread_local std::vector<uint8_t> buf;
        bool patched = false;
        {
            std::shared_lock<std::shared_mutex> lt(g_layout_mu);
            auto tt = g_templates.find(H(t));
            if (tt != g_templates.end() && tt->second.has_tex && tt->second.span) {
                const TemplateInfo& ti = tt->second;
                const int lod = LodNow().total;
                buf.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + ti.span);
                for (size_t i = 0; i < ti.entries.size(); ++i) {
                    if (!ti.bears[i]) continue;
                    const auto& e = ti.entries[i];
                    for (uint32_t k = 0; k < e.descriptorCount; ++k) {
                        VkDescriptorImageInfo info;
                        std::memcpy(&info, buf.data() + e.offset + k * e.stride, sizeof(info));
                        const VkSampler twin = LodSampler(*dd, info.sampler, lod);
                        if (twin == info.sampler) continue;
                        g_lod_swaps.fetch_add(1, std::memory_order_relaxed);
                        info.sampler = twin;
                        std::memcpy(buf.data() + e.offset + k * e.stride, &info, sizeof(info));
                    }
                }
                patched = true;
            }
        }
        dd->d.CmdPushDescriptorSetWithTemplateKHR(cb, t, layout, set, patched ? buf.data() : data);
        return;
    }
    dd->d.CmdPushDescriptorSetWithTemplateKHR(cb, t, layout, set, data);
}

// ================================================================ NVIDIA Reflex
#ifdef VK_NV_low_latency2
// Who times Reflex and why, in the DX menu's words; logged whenever it changes. Under rx.mu.
void ReflexChoose(Reflex& rx)
{
    if (!rx.extension) { rx.timing = 0; rx.why = "Needs an NVIDIA graphics card and driver with Reflex; the driver's low-latency functions did not answer."; }
    else if (rx.game_calls.load()) { rx.timing = 1; rx.why = "The game has its own Reflex; NeuralAlias only sets its mode."; }
    else if (rx.by_game) { rx.timing = 0; rx.why = "The game prepared its own Reflex but has not used it yet."; }
    else if (!rx.timeline || !rx.wait || !rx.sem) { rx.timing = 0; rx.why = "This game's Vulkan set-up has no timeline semaphores, which the driver's wait needs."; }
    else if (rx.wait_broken) { rx.timing = 0; rx.why = "The driver's wait did not answer in this game, so Reflex was stopped for this run."; }
    else if (!rx.chain) { rx.timing = 0; rx.why = "Waiting for the game's first picture."; }
    else { rx.timing = 2; rx.why = "Timed by NeuralAlias at the game's Present."; }
    if (rx.logged != rx.why) {
        rx.logged = rx.why;
        Log("reflex: timing=%s. %s", rx.timing == 1 ? "game" : rx.timing == 2 ? "neuralalias_present" : "none", rx.why.c_str());
    }
}

void ReflexMark(DeviceData& dd, VkSwapchainKHR chain, uint64_t frame, VkLatencyMarkerNV what)
{
    VkSetLatencyMarkerInfoNV m{VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV};
    m.presentID = frame;
    m.marker = what;
    dd.reflex.marker(dd.device, chain, &m);
}

// The switch, given to the driver when it or the swap chain changed. Under rx.mu.
void ReflexApply(DeviceData& dd, VkSwapchainKHR chain)
{
    Reflex& rx = dd.reflex;
    const int mode = std::clamp(g_reflex.load(std::memory_order_relaxed), 0, 2);
    if (rx.applied == mode || !rx.set_mode || !chain) return;
    if (rx.timing == 1 && !rx.have_game_mode) return; // the game's own call brings its frame limit; the mode goes in there
    VkLatencySleepModeInfoNV info{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV};
    if (rx.timing == 1) info.minimumIntervalUs = rx.game_mode.minimumIntervalUs;
    info.lowLatencyMode = mode > 0 ? VK_TRUE : VK_FALSE;
    info.lowLatencyBoost = mode == 2 ? VK_TRUE : VK_FALSE;
    const VkResult r = rx.set_mode(dd.device, chain, &info);
    Log("reflex: switch %s given to the driver (result %d)", mode == 0 ? "Off" : mode == 1 ? "On" : "On + Boost", static_cast<int>(r));
    rx.applied = mode; // a refusal is logged once, not retried every frame
}

// Before the game's Present goes down. Returns the swap chain being timed (or null).
VkSwapchainKHR ReflexPresentBegin(DeviceData& dd, const VkPresentInfoKHR& pi)
{
    Reflex& rx = dd.reflex;
    if (!rx.extension) return VK_NULL_HANDLE;
    std::lock_guard<std::mutex> l(rx.mu);
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    bool game_made = false;
    for (uint32_t i = 0; i < pi.swapchainCount && !chain; ++i) {
        auto it = rx.chains.find(H(pi.pSwapchains[i]));
        if (it != rx.chains.end()) { chain = pi.pSwapchains[i]; game_made = it->second; }
    }
    if (chain != rx.chain) {
        rx.chain = chain;
        rx.applied = -1;
        rx.open = false;
    }
    (void)game_made;
    ReflexChoose(rx);
    if (!chain || !rx.timing) return VK_NULL_HANDLE;
    ReflexApply(dd, chain);
    ++rx.presents;
    if (rx.timing != 2) return VK_NULL_HANDLE; // the game marks its own frames
    if (rx.open) {
        ReflexMark(dd, chain, rx.frame, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
        ReflexMark(dd, chain, rx.frame, VK_LATENCY_MARKER_PRESENT_START_NV);
    }
    return chain;
}

// Right after the game's Present returned: the game's next frame begins now. With Reflex on, the
// driver holds the game's thread here until the graphics card is about to need that frame. With
// Reflex off the wait ends at once (the driver keeps measuring, so Off can be compared with On).
void ReflexPresentEnd(DeviceData& dd, VkSwapchainKHR chain)
{
    if (!chain) return;
    Reflex& rx = dd.reflex;
    std::unique_lock<std::mutex> l(rx.mu);
    if (rx.timing != 2 || chain != rx.chain) return;
    if (rx.open) ReflexMark(dd, chain, rx.frame, VK_LATENCY_MARKER_PRESENT_END_NV);
    rx.open = false;
    // With the switch Off there is nothing to wait for: the markers alone keep the driver measuring.
    if (rx.applied > 0) {
        VkLatencySleepInfoNV si{VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV};
        si.signalSemaphore = rx.sem;
        si.value = ++rx.value;
        const VkSemaphore sem = rx.sem;
        const uint64_t value = rx.value;
        const VkResult asked = rx.sleep(dd.device, chain, &si);
        ++rx.sleeps;
        l.unlock(); // the wait itself is not held under the lock
        VkResult waited = VK_SUCCESS;
        if (asked == VK_SUCCESS) {
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1;
            wi.pSemaphores = &sem;
            wi.pValues = &value;
            waited = rx.wait(dd.device, &wi, 100000000ull); // never longer than a tenth of a second, whatever the driver does
        }
        l.lock();
        if (asked != VK_SUCCESS || waited != VK_SUCCESS) {
            if (waited == VK_TIMEOUT) ++rx.late;
            if (++rx.sleep_errors <= 3) Log("reflex: the driver's wait did not finish normally (asked %d, waited %d); the game carries on", static_cast<int>(asked), static_cast<int>(waited));
            // Three in a row: this is not a slow frame, the wait does not work here. Stop, so the game is not held back.
            if (++rx.late_in_a_row >= 3) {
                rx.wait_broken = true;
                rx.open = false;
                ReflexChoose(rx);
                return;
            }
        } else rx.late_in_a_row = 0;
    }
    if (chain != rx.chain) return;
    rx.open = true;
    const uint64_t next = ++rx.frame;
    // NeuralAlias cannot see where the game's simulation ends inside its frame: the whole frame up to
    // its Present is reported as render submission, as on DX.
    ReflexMark(dd, chain, next, VK_LATENCY_MARKER_SIMULATION_START_NV);
    ReflexMark(dd, chain, next, VK_LATENCY_MARKER_SIMULATION_END_NV);
    ReflexMark(dd, chain, next, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
    // What the driver measured: a frame's start to the graphics card finishing it, kept by switch position.
    if (rx.timings && rx.presents % 30 == 0) {
        VkLatencyTimingsFrameReportNV reports[64];
        for (auto& r : reports) r = VkLatencyTimingsFrameReportNV{VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV};
        VkGetLatencyMarkerInfoNV gi{VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV};
        gi.timingCount = 64;
        gi.pTimings = reports;
        rx.timings(dd.device, chain, &gi);
        const int mode = std::clamp(rx.applied, 0, 2);
        uint64_t newest = rx.last_report;
        for (uint32_t i = 0; i < gi.timingCount && i < 64; ++i) {
            const auto& r = reports[i];
            if (r.presentID <= rx.last_report || r.gpuRenderEndTimeUs <= r.simStartTimeUs || !r.simStartTimeUs) continue;
            const double ms = static_cast<double>(r.gpuRenderEndTimeUs - r.simStartTimeUs) / 1000.0;
            if (ms > 1000.0) continue;
            ++rx.mode_frames[mode];
            rx.mode_sum_ms[mode] += ms;
            newest = (std::max)(newest, r.presentID);
        }
        rx.last_report = newest;
        if (rx.presents % 1800 == 0)
            Log("reflex: measured delay Off %.1f ms (%llu frames), On %.1f ms (%llu), On + Boost %.1f ms (%llu); waits %llu, late %llu", rx.mode_frames[0] ? rx.mode_sum_ms[0] / rx.mode_frames[0] : 0.0,
                static_cast<unsigned long long>(rx.mode_frames[0]), rx.mode_frames[1] ? rx.mode_sum_ms[1] / rx.mode_frames[1] : 0.0,
                static_cast<unsigned long long>(rx.mode_frames[1]), rx.mode_frames[2] ? rx.mode_sum_ms[2] / rx.mode_frames[2] : 0.0,
                static_cast<unsigned long long>(rx.mode_frames[2]), static_cast<unsigned long long>(rx.sleeps), static_cast<unsigned long long>(rx.late));
    }
}

// The game's own Reflex: its timing is kept, the menu's switch goes into the mode it sets.
VKAPI_ATTR VkResult VKAPI_CALL SetLatencySleepModeNV_h(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepModeInfoNV* info)
{
    NA_DEV(device);
    Reflex& rx = dd->reflex;
    if (!rx.set_mode) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (!info) return rx.set_mode(device, swapchain, info);
    VkLatencySleepModeInfoNV mine = *info;
    {
        std::lock_guard<std::mutex> l(rx.mu);
        rx.game_calls.store(true);
        rx.game_mode = *info;
        rx.have_game_mode = true;
        const int mode = std::clamp(g_reflex.load(std::memory_order_relaxed), 0, 2);
        mine.lowLatencyMode = mode > 0 ? VK_TRUE : VK_FALSE;
        mine.lowLatencyBoost = mode == 2 ? VK_TRUE : VK_FALSE;
        rx.applied = mode;
    }
    return rx.set_mode(device, swapchain, &mine);
}
VKAPI_ATTR VkResult VKAPI_CALL LatencySleepNV_h(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepInfoNV* info)
{
    NA_DEV(device);
    if (!dd->reflex.sleep) return VK_ERROR_EXTENSION_NOT_PRESENT;
    dd->reflex.game_calls.store(true);
    return dd->reflex.sleep(device, swapchain, info);
}

// What the menu shows (DX: FillReflex in glass_bridge.cpp, the same words).
void ReflexFill(DeviceData& dd, na::glass::Snapshot& n)
{
    Reflex& rx = dd.reflex;
    std::lock_guard<std::mutex> l(rx.mu);
    n.reflex_offered = rx.extension && rx.timing != 0;
    n.reflex = std::clamp(g_reflex.load(std::memory_order_relaxed), 0, 2);
    if (!rx.extension) { n.reflex_note = "Needs an NVIDIA graphics card."; return; }
    if (rx.timing != 2) { n.reflex_note = rx.why; return; }
    constexpr uint64_t kEnough = 120; // about two seconds of frames before a figure is shown
    const int now = n.reflex;
    if (rx.mode_frames[now] < kEnough) { n.reflex_note = "Measuring the delay..."; return; }
    char text[160];
    if (now != 0 && rx.mode_frames[0] >= kEnough)
        std::snprintf(text, sizeof text, "Measured delay %.1f ms (Off: %.1f ms).", rx.mode_sum_ms[now] / rx.mode_frames[now], rx.mode_sum_ms[0] / rx.mode_frames[0]);
    else std::snprintf(text, sizeof text, "Measured delay %.1f ms.", rx.mode_sum_ms[now] / rx.mode_frames[now]);
    n.reflex_note = text;
}
#else
VkSwapchainKHR ReflexPresentBegin(DeviceData&, const VkPresentInfoKHR&) { return VK_NULL_HANDLE; }
void ReflexPresentEnd(DeviceData&, VkSwapchainKHR) {}
void ReflexFill(DeviceData&, na::glass::Snapshot& n) { n.reflex_offered = false; n.reflex_note = "Needs an NVIDIA graphics card."; }
#endif

VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR_h(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSwapchainKHR* out)
{
    NA_DEV(device);
    // The menu's frosted glass reads the picture the game presents: ask for copy access where the
    // surface allows it. Refused (or not allowed): the swap chain is made exactly as the game asked
    // and the menu uses plain glass.
    VkSwapchainCreateInfoKHR made = *ci;
    bool readable = (ci->imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (!readable && dd->inst && dd->inst->GetPhysicalDeviceSurfaceCapabilitiesKHR) {
        VkSurfaceCapabilitiesKHR caps{};
        if (dd->inst->GetPhysicalDeviceSurfaceCapabilitiesKHR(dd->phys, ci->surface, &caps) == VK_SUCCESS &&
            (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
            made.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            readable = true;
        }
    }
    // Reflex: the swap chain is made for low latency, unless the game already asked for that itself.
    bool latency_by_game = false, latency_by_layer = false;
#ifdef VK_NV_low_latency2
    VkSwapchainLatencyCreateInfoNV latency{VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV};
    if (dd->reflex.extension) {
        for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV) latency_by_game = reinterpret_cast<const VkSwapchainLatencyCreateInfoNV*>(p)->latencyModeEnable != VK_FALSE;
        if (!latency_by_game && !dd->reflex.by_game) {
            latency.latencyModeEnable = VK_TRUE;
            latency.pNext = made.pNext;
            made.pNext = &latency;
            latency_by_layer = true;
        }
    }
#endif
    VkResult r = dd->d.CreateSwapchainKHR(device, &made, a, out);
    if (r != VK_SUCCESS && latency_by_layer) {
        Log("reflex: the swap chain could not be made for low latency (result %d); made the game's way, Reflex stays off", static_cast<int>(r));
        made.pNext = ci->pNext;
        latency_by_layer = false;
        r = dd->d.CreateSwapchainKHR(device, &made, a, out);
    }
    if (r != VK_SUCCESS && made.imageUsage != ci->imageUsage) {
        made = *ci;
        readable = false;
        r = dd->d.CreateSwapchainKHR(device, &made, a, out);
    }
    if (r != VK_SUCCESS) return r;
    if (latency_by_game || latency_by_layer) {
        std::lock_guard<std::mutex> rl(dd->reflex.mu);
        dd->reflex.chains[H(*out)] = latency_by_game;
    }
    {
        std::unique_lock<std::shared_mutex> l(g_tables_mu);
        if (!dd->host) {
            // The first device that presents is the game's.
            bool taken = false;
            for (auto& kv : g_devices) taken = taken || kv.second->host;
            if (!taken) {
                dd->host = std::make_unique<Host>();
                dd->host->dev = dd;
                dd->host->stats.size = sizeof(NaVkStats);
                dd->host->stats.active = 1;
                dd->host->stats.dlss_built = na::vk::VkDlss::BuiltWithDlss();
                Log("device: %s presents (%ux%u); this is the game's device", dd->props.deviceName, ci->imageExtent.width, ci->imageExtent.height);
                // Render targets made before the swap chain.
                std::shared_lock<std::shared_mutex> ol(g_obj_mu);
                for (const auto& kv : g_images) {
                    const ImageInfo& ii = *kv.second;
                    ResourceInfo ri;
                    ri.width = ii.w;
                    ri.height = ii.h;
                    ri.format = static_cast<uint32_t>(ii.format);
                    ri.samples = static_cast<uint32_t>(ii.samples);
                    ri.depth = ii.depth;
                    dd->host->model.SetInfo(ii.cls, ri);
                }
            }
        }
    }
    if (Host* h = HostOf(dd)) {
        std::lock_guard<std::mutex> l(h->mu);
        if (!h->primary_chain || ci->oldSwapchain == h->primary_chain) h->primary_chain = *out;
        if (h->primary_chain == *out) {
        h->swap_w = ci->imageExtent.width;
        h->swap_h = ci->imageExtent.height;
        h->model.SetSwapChainSize(h->swap_w, h->swap_h);
        Log("swapchain: %ux%u format %d", h->swap_w, h->swap_h, static_cast<int>(ci->imageFormat));
        TryInitDlss(*h);
        }
    }
    if (HostOf(dd)) {
        void* window = nullptr;
        {
            std::lock_guard<std::mutex> l(g_surfaces_mu);
            auto it = g_surface_window.find(H(ci->surface));
            if (it != g_surface_window.end()) window = it->second;
        }
        na::vkmenu::SwapchainCreated(device, *out, made, readable, window);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR_h(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    if (Host* h = HostOf(dd)) { std::lock_guard<std::mutex> lock(h->mu); if (h->primary_chain == swapchain) h->primary_chain = VK_NULL_HANDLE; }
    if (swapchain) na::vkmenu::SwapchainDestroyed(device, swapchain); // the menu's own views of its pictures go first
    {
        std::lock_guard<std::mutex> rl(dd->reflex.mu);
        dd->reflex.chains.erase(H(swapchain));
        if (dd->reflex.chain == swapchain) { dd->reflex.chain = VK_NULL_HANDLE; dd->reflex.open = false; dd->reflex.applied = -1; }
    }
    dd->d.DestroySwapchainKHR(device, swapchain, a);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue_h(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
    NA_DEV(device);
    dd->d.GetDeviceQueue(device, family, index, queue);
    if (queue && *queue) {
        std::lock_guard<std::mutex> l(dd->queues_mu);
        dd->queue_family[*queue] = family;
    }
}
VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2_h(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue)
{
    NA_DEV(device);
    dd->GetDeviceQueue2(device, info, queue);
    if (info && queue && *queue) {
        std::lock_guard<std::mutex> l(dd->queues_mu);
        dd->queue_family[*queue] = info->queueFamilyIndex;
    }
}

#if defined(_WIN32)
// The game's window, for the menu's mouse and keys. Declared here so <vulkan/vulkan_win32.h> (and
// with it all of windows.h's Vulkan types) is not needed.
struct NaWin32SurfaceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    HINSTANCE hinstance;
    HWND hwnd;
};
using NaCreateWin32Surface = VkResult(VKAPI_PTR*)(VkInstance, const NaWin32SurfaceCreateInfo*, const VkAllocationCallbacks*, VkSurfaceKHR*);
VKAPI_ATTR VkResult VKAPI_CALL CreateWin32SurfaceKHR_h(VkInstance instance, const NaWin32SurfaceCreateInfo* ci, const VkAllocationCallbacks* a, VkSurfaceKHR* out)
{
    InstanceData* inst = InstanceOf(instance);
    auto next = inst ? reinterpret_cast<NaCreateWin32Surface>(inst->gipa(instance, "vkCreateWin32SurfaceKHR")) : nullptr;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = next(instance, ci, a, out);
    if (r == VK_SUCCESS && ci && out) {
        std::lock_guard<std::mutex> l(g_surfaces_mu);
        g_surface_window[H(*out)] = ci->hwnd;
    }
    return r;
}
#endif

// ================================================================ hooks: command buffers
VKAPI_ATTR VkResult VKAPI_CALL AllocateCommandBuffers_h(VkDevice device, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out)
{
    NA_DEV(device);
    const VkResult r = dd->d.AllocateCommandBuffers(device, ai, out);
    if (r != VK_SUCCESS) return r;
    std::lock_guard<std::mutex> l(g_cb_mu);
    auto& pool = g_pool_cbs[H(ai->commandPool)];
    for (uint32_t i = 0; i < ai->commandBufferCount; ++i) {
        auto st = std::make_unique<CbState>();
        st->dev = dd;
        st->cb = out[i];
        st->pool = ai->commandPool;
        st->secondary = ai->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        g_cbs[H(out[i])] = std::move(st);
        pool.push_back(H(out[i]));
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL FreeCommandBuffers_h(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer* cbs)
{
    NA_DEV(device);
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        auto& list = g_pool_cbs[H(pool)];
        for (uint32_t i = 0; i < n; ++i) {
            if (!cbs[i]) continue;
            g_cbs.erase(H(cbs[i]));
            list.erase(std::remove(list.begin(), list.end(), H(cbs[i])), list.end());
        }
        g_cb_epoch.fetch_add(1, std::memory_order_release);
    }
    dd->d.FreeCommandBuffers(device, pool, n, cbs);
}
VKAPI_ATTR void VKAPI_CALL DestroyCommandPool_h(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* a)
{
    NA_DEV(device);
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        auto it = g_pool_cbs.find(H(pool));
        if (it != g_pool_cbs.end()) {
            for (uint64_t c : it->second) g_cbs.erase(c);
            g_pool_cbs.erase(it);
        }
        g_cb_epoch.fetch_add(1, std::memory_order_release);
    }
    dd->d.DestroyCommandPool(device, pool, a);
}
VKAPI_ATTR VkResult VKAPI_CALL ResetCommandPool_h(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags f)
{
    NA_DEV(device);
    const VkResult r = dd->d.ResetCommandPool(device, pool, f);
    if (r != VK_SUCCESS) return r;
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        auto it = g_pool_cbs.find(H(pool));
        if (it != g_pool_cbs.end())
            for (uint64_t c : it->second) {
                auto ct = g_cbs.find(c);
                if (ct != g_cbs.end()) ct->second->Reset();
            }
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL ResetCommandBuffer_h(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    CbState* cs = Cb(cb);
    const VkResult r = (cs ? cs->dev : DeviceOf(cb))->d.ResetCommandBuffer(cb, f);
    if (cs && r == VK_SUCCESS) cs->Reset();
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL BeginCommandBuffer_h(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi)
{
    CbState* cs = Cb(cb);
    if (!cs) return DeviceOf(cb)->d.BeginCommandBuffer(cb, bi);
    const VkResult begun = cs->dev->d.BeginCommandBuffer(cb, bi);
    if (begun != VK_SUCCESS) return begun;
    cs->Reset();
    cs->simultaneous = (bi->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) != 0;
    if (Host* h = HostOf(cs->dev)) {
        // No h.mu here: a submit replay can hold it for a while, and every recording thread begins command buffers.
        cs->learned_tag = h->pub_tag.load(std::memory_order_acquire);
        cs->sel_color = h->pub_color.load(std::memory_order_relaxed);
        cs->sel_depth = h->pub_depth.load(std::memory_order_relaxed);
    } else {
        cs->sel_color = cs->sel_depth = 0;
        cs->learned_tag = 0;
    }
    if (cs->secondary && bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) && bi->pInheritanceInfo) {
        cs->continue_pass = true;
        cs->in_pass = true;
        if (bi->pInheritanceInfo->framebuffer && bi->pInheritanceInfo->renderPass) {
            {
                std::shared_lock<std::shared_mutex> l(g_obj_mu);
                auto ft = g_fbs.find(H(bi->pInheritanceInfo->framebuffer));
                if (ft != g_fbs.end()) cs->fb_views = ft->second.views;
            }
            cs->rp = bi->pInheritanceInfo->renderPass;
            cs->subpass = bi->pInheritanceInfo->subpass;
            LoadSubpass(*cs);
        }
    }
    return begun;
}

VKAPI_ATTR VkResult VKAPI_CALL EndCommandBuffer_h(VkCommandBuffer cb)
{
    CbState* cs = Cb(cb);
    // A read nothing in this command buffer used: the user is in a later one, DLSS can still go here.
    if (cs) ResolveReads(*cs, kUserListEnd, 0, 0);
    if (cs) {
        if (!cs->secondary || !cs->continue_pass) { cs->in_pass = false; WorldInterrupt(*cs); }
        if (cs->vpj_draws) g_vpj_draws.fetch_add(cs->vpj_draws, std::memory_order_relaxed);
        if (cs->vpj_still) g_vpj_still.fetch_add(cs->vpj_still, std::memory_order_relaxed);
        cs->vpj_draws = cs->vpj_still = 0;
    }
    return (cs ? cs->dev : DeviceOf(cb))->d.EndCommandBuffer(cb);
}
VKAPI_ATTR void VKAPI_CALL CmdDispatch_h(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    CbState* cs = Cb(cb);
    if (cs) ResolveReads(*cs, kUserCompute, H(cs->comp_pipe), H(cs->comp_pipe));
    if (cs) WorldInterrupt(*cs);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDispatch(cb, x, y, z);
}
VKAPI_ATTR void VKAPI_CALL CmdDispatchIndirect_h(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    CbState* cs = Cb(cb);
    if (cs) ResolveReads(*cs, kUserCompute, H(cs->comp_pipe), H(cs->comp_pipe));
    if (cs) WorldInterrupt(*cs);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDispatchIndirect(cb, b, o);
}

VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass_h(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents c)
{
    CbState* cs = Cb(cb);
    VkRenderPassBeginInfo smaller;
    if (cs) {
        BeginPassCommon(*cs, bi->renderPass, bi->framebuffer, bi->pNext);
        if (WorldBeginPass(*cs, bi, c == VK_SUBPASS_CONTENTS_INLINE, &smaller)) bi = &smaller;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBeginRenderPass(cb, bi, c);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass2_h(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sb)
{
    CbState* cs = Cb(cb);
    VkRenderPassBeginInfo smaller;
    if (cs) {
        BeginPassCommon(*cs, bi->renderPass, bi->framebuffer, bi->pNext);
        if (WorldBeginPass(*cs, bi, !sb || sb->contents == VK_SUBPASS_CONTENTS_INLINE, &smaller)) bi = &smaller;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBeginRenderPass2(cb, bi, sb);
}
VKAPI_ATTR void VKAPI_CALL CmdNextSubpass_h(VkCommandBuffer cb, VkSubpassContents c)
{
    CbState* cs = Cb(cb);
    if (cs) { ++cs->subpass; LoadSubpass(*cs); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdNextSubpass(cb, c);
}
VKAPI_ATTR void VKAPI_CALL CmdNextSubpass2_h(VkCommandBuffer cb, const VkSubpassBeginInfo* b, const VkSubpassEndInfo* e)
{
    CbState* cs = Cb(cb);
    if (cs) { ++cs->subpass; LoadSubpass(*cs); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdNextSubpass2(cb, b, e);
}
VKAPI_ATTR void VKAPI_CALL CmdEndRenderPass_h(VkCommandBuffer cb)
{
    CbState* cs = Cb(cb);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdEndRenderPass(cb);
    if (cs) { RestoreViewports(*cs); WorldEndPass(*cs); }
    if (cs) EndPassCommon(*cs); // reads after the pass (and DLSS, if it is the point) come after the game's command
}
VKAPI_ATTR void VKAPI_CALL CmdEndRenderPass2_h(VkCommandBuffer cb, const VkSubpassEndInfo* e)
{
    CbState* cs = Cb(cb);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdEndRenderPass2(cb, e);
    if (cs) { RestoreViewports(*cs); WorldEndPass(*cs); }
    if (cs) EndPassCommon(*cs);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRendering_h(VkCommandBuffer cb, const VkRenderingInfo* ri)
{
    CbState* cs = Cb(cb);
    if (cs) {
        cs->in_pass = true;
        ++cs->passes;
        cs->rp = VK_NULL_HANDLE;
        cs->fb = VK_NULL_HANDLE;
        cs->fb_views.clear();
        cs->pass_finals.clear();
        cs->rt_cls = cs->depth_cls = 0;
        cs->rt_img = cs->depth_img = VK_NULL_HANDLE;
        Id clear_cls = 0;
        {
            std::shared_lock<std::shared_mutex> l(g_obj_mu);
            if (ri->colorAttachmentCount && ri->pColorAttachments && ri->pColorAttachments[0].imageView) {
                cs->rt_img = ImageOfView(ri->pColorAttachments[0].imageView);
                if (ImageInfo* ii = cs->rt_img ? ImageOf(cs->rt_img) : nullptr) { cs->rt_cls = ii->cls; ii->layout.store(ri->pColorAttachments[0].imageLayout); }
            }
            if (ri->pDepthAttachment && ri->pDepthAttachment->imageView) {
                cs->depth_img = ImageOfView(ri->pDepthAttachment->imageView);
                if (ImageInfo* ii = cs->depth_img ? ImageOf(cs->depth_img) : nullptr) {
                    cs->depth_cls = ii->cls;
                    cs->pass_w = ii->w;
                    cs->pass_h = ii->h;
                    ii->layout.store(ri->pDepthAttachment->imageLayout);
                    if (ri->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) clear_cls = ii->cls;
                }
            }
        }
        {
            const bool has_color = ri->colorAttachmentCount && ri->pColorAttachments && ri->pColorAttachments[0].imageView;
            const uint64_t view = has_color ? H(ri->pColorAttachments[0].imageView) : ri->pDepthAttachment ? H(ri->pDepthAttachment->imageView) : 0;
            ResolveReads(*cs, kUserPass, Mix(0, view), Mix(0, cs->rt_cls ? cs->rt_cls : cs->depth_cls));
        }
        if (clear_cls) {
            Event e;
            e.kind = Kind::ClearDepth;
            e.resource = clear_cls;
            AddModel(*cs, e);
        }
        // The world drawn small is not carried over to dynamic rendering yet: such a world keeps its full size, and the log says so.
        cs->in_pass = false;
        WorldInterrupt(*cs);
        cs->in_pass = true;
        if (Host* h = HostOf(cs->dev)) {
            World& w = h->world;
            if ((w.live.load(std::memory_order_relaxed) || w.prepare.load(std::memory_order_relaxed)) && !cs->secondary &&
                ((cs->sel_depth && cs->depth_cls == cs->sel_depth) || (cs->sel_color && cs->rt_cls == cs->sel_color))) {
                w.t_passes.fetch_add(1, std::memory_order_relaxed);
                WorldNoteHold(w, kHoldDynamicRendering);
            }
        }
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBeginRendering(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL CmdEndRendering_h(VkCommandBuffer cb)
{
    CbState* cs = Cb(cb);
    if (cs) {
        cs->in_pass = false;
        cs->rt_cls = cs->depth_cls = 0;
        cs->rt_img = cs->depth_img = VK_NULL_HANDLE;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdEndRendering(cb);
    if (cs) RestoreViewports(*cs);
}

VKAPI_ATTR void VKAPI_CALL CmdBindPipeline_h(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    CbState* cs = Cb(cb);
    if (cs) {
        if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) cs->comp_pipe = p;
        else if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
            cs->gfx_pipe = p;
            std::shared_lock<std::shared_mutex> l(g_obj_mu);
            auto it = g_pipes.find(H(p));
            cs->pipe_dynamic_viewport = it == g_pipes.end() || it->second.dynamic_viewport;
            cs->pipe_viewport_h = it == g_pipes.end() ? 1.f : it->second.viewport_h;
            cs->pipe_depth_test = it == g_pipes.end() || it->second.depth_test;
            cs->pipe_dynamic_scissor = it == g_pipes.end() || it->second.dynamic_scissor;
            // A pipeline with its own fixed viewports or scissors replaces whatever was set before it.
            if (!cs->pipe_dynamic_viewport) cs->vp_ours = cs->vp_stale = false;
            if (!cs->pipe_dynamic_scissor) cs->sc_ours = cs->sc_stale = false;
            cs->pipe_block_rate = it != g_pipes.end() && it->second.block_rate;
        }
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBindPipeline(cb, bp, p);
    // A pipeline that takes its shading rate from the list must find one there, whatever draw call follows.
    if (cs && bp == VK_PIPELINE_BIND_POINT_GRAPHICS && cs->pipe_block_rate && cs->block_rate == 0xFF) SyncBlockRate(*cs, false);
}
VKAPI_ATTR void VKAPI_CALL CmdSetViewport_h(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v)
{
    CbState* cs = Cb(cb);
    if (cs && first == 0 && n && v) cs->dyn_viewport_h = v[0].height;
    if (cs && v) {
        for (uint32_t i = 0; i < n && first + i < CbState::kViewports; ++i) cs->vps[first + i] = v[i];
        cs->vp_n = (std::min)(CbState::kViewports, (std::max)(cs->vp_n, first + n));
        cs->vp_count_call = false;
        if (cs->vp_ours && cs->in_pass) { cs->vp_stale = true; return; } // ours stay in force; the next draw gets these, adjusted
        cs->vp_ours = false;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdSetViewport(cb, first, n, v);
}
VKAPI_ATTR void VKAPI_CALL CmdSetViewportWithCount_h(VkCommandBuffer cb, uint32_t n, const VkViewport* v)
{
    CbState* cs = Cb(cb);
    if (cs && n && v) cs->dyn_viewport_h = v[0].height;
    if (cs && v) {
        for (uint32_t i = 0; i < n && i < CbState::kViewports; ++i) cs->vps[i] = v[i];
        cs->vp_n = (std::min)(CbState::kViewports, n);
        cs->vp_count_call = true;
        if (cs->vp_ours && cs->in_pass) { cs->vp_stale = true; return; }
        cs->vp_ours = false;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdSetViewportWithCount(cb, n, v);
}
VKAPI_ATTR void VKAPI_CALL CmdSetScissor_h(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D* r)
{
    CbState* cs = Cb(cb);
    if (cs && r) {
        for (uint32_t i = 0; i < n && first + i < CbState::kViewports; ++i) cs->scs[first + i] = r[i];
        cs->sc_n = (std::min)(CbState::kViewports, (std::max)(cs->sc_n, first + n));
        cs->sc_count_call = false;
        if (cs->sc_ours && cs->in_pass) { cs->sc_stale = true; return; }
        cs->sc_ours = false;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdSetScissor(cb, first, n, r);
}
VKAPI_ATTR void VKAPI_CALL CmdSetScissorWithCount_h(VkCommandBuffer cb, uint32_t n, const VkRect2D* r)
{
    CbState* cs = Cb(cb);
    if (cs && r) {
        for (uint32_t i = 0; i < n && i < CbState::kViewports; ++i) cs->scs[i] = r[i];
        cs->sc_n = (std::min)(CbState::kViewports, n);
        cs->sc_count_call = true;
        if (cs->sc_ours && cs->in_pass) { cs->sc_stale = true; return; }
        cs->sc_ours = false;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdSetScissorWithCount(cb, n, r);
}
// A clear of part of the pass's pictures: in a small pass the rectangles are the small picture's.
VKAPI_ATTR void VKAPI_CALL CmdClearAttachments_h(VkCommandBuffer cb, uint32_t na, const VkClearAttachment* atts, uint32_t nr, const VkClearRect* rects)
{
    CbState* cs = Cb(cb);
    if (cs && cs->small_pass && rects) {
        std::vector<VkClearRect> r(rects, rects + nr);
        for (auto& c : r) {
            const float x0 = std::floor(static_cast<float>(c.rect.offset.x) * cs->small_sx), y0 = std::floor(static_cast<float>(c.rect.offset.y) * cs->small_sy);
            const float x1 = (std::min)(static_cast<float>(cs->small_w), std::ceil((static_cast<float>(c.rect.offset.x) + static_cast<float>(c.rect.extent.width)) * cs->small_sx));
            const float y1 = (std::min)(static_cast<float>(cs->small_h), std::ceil((static_cast<float>(c.rect.offset.y) + static_cast<float>(c.rect.extent.height)) * cs->small_sy));
            c.rect.offset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0)};
            c.rect.extent = {static_cast<uint32_t>((std::max)(0.f, x1 - x0)), static_cast<uint32_t>((std::max)(0.f, y1 - y0))};
        }
        cs->dev->d.CmdClearAttachments(cb, na, atts, nr, r.data());
        return;
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdClearAttachments(cb, na, atts, nr, rects);
}
VKAPI_ATTR void VKAPI_CALL CmdBindDescriptorSets_h(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n,
                                                    const VkDescriptorSet* sets, uint32_t ndyn, const uint32_t* dyn)
{
    CbState* cs = Cb(cb);
    if (cs) {
        cs->UsesResources();
        // Reused per thread: no heap allocation per bind once warmed up.
        thread_local std::vector<std::pair<Id, UboRef>> fresh; // candidate ids this bind produced
        thread_local std::vector<std::pair<uint64_t, uint32_t>> dyn_of; // (binding << 32 | element) -> dynamic offset
        thread_local std::vector<VkDescriptorSet> bound; // what the driver is given, where it differs from the game's sets
        thread_local std::vector<uint32_t> lod_make;
        const LodState lod_now = LodNow();
        bound.clear();
        lod_make.clear();
        fresh.clear();
        uint32_t di = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t slot = first + i;
            SetBind* b = nullptr;
            if (slot < kMaxSets) {
                b = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? &cs->comp_sets[slot] : &cs->gfx_sets[slot];
                b->layout = layout;
                b->set = sets[i];
                b->dyn.clear();
            }
            const bool gfx = b && bp == VK_PIPELINE_BIND_POINT_GRAPHICS;
            if (gfx) cs->gfx_ubo_ids[slot].clear();
            if (!sets[i]) continue;
            SetShard& sh = SetShardOf(H(sets[i]));
            std::shared_lock<std::shared_mutex> l(sh.mu);
            auto st = sh.sets.find(H(sets[i]));
            if (st == sh.sets.end()) continue;
            // LOD Bias: a set holding samplers written for an older total is bound through the layer's copy.
            if (const SetLod* lod = st->second.lod.get(); lod && lod->clean_gen.load(std::memory_order_relaxed) != lod_now.gen) {
                const VkDescriptorSet c = lod->copy.load(std::memory_order_acquire);
                if (bound.empty()) bound.assign(sets, sets + n);
                if (c && !lod->copy_dirty.load(std::memory_order_relaxed) && lod->copy_gen.load(std::memory_order_relaxed) == lod_now.gen) {
                    bound[i] = c;
                    g_lod_copy_binds.fetch_add(1, std::memory_order_relaxed);
                } else lod_make.push_back(i);
            }
            // This set's dynamic offsets, in binding order (Vulkan's rule; the order is worked out at layout creation).
            dyn_of.clear();
            for (const auto& bd : st->second.dynamic)
                for (uint32_t e = 0; e < bd.count && di < ndyn; ++e) {
                    const uint32_t v = dyn[di++];
                    if (b) b->dyn.push_back(v);
                    if (bd.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) dyn_of.push_back({(uint64_t(bd.binding) << 32) | e, v});
                }
            if (!gfx) continue;
            auto& ids = cs->gfx_ubo_ids[slot];
            for (const auto& kv : st->second.ubos) {
                if (ids.size() >= 4) break;
                UboRef ref{kv.second.buffer, kv.second.offset, kv.second.range};
                if (kv.second.dynamic)
                    for (const auto& d : dyn_of)
                        if (d.first == kv.first) { ref.offset += d.second; break; }
                const Id id = NonZero(Mix(Mix(0x0b0, H(ref.buffer)), Mix(ref.offset, ref.range)) & ~kSecondaryTag);
                ids.push_back(id);
                fresh.push_back({id, ref});
            }
        }
        if (!fresh.empty()) {
            bool missing = false;
            {
                std::shared_lock<std::shared_mutex> l(g_obj_mu);
                for (const auto& f : fresh)
                    if (!g_ubo_ids.count(f.first)) { missing = true; break; }
            }
            if (missing) {
                std::unique_lock<std::shared_mutex> l(g_obj_mu);
                if (g_ubo_ids.size() > 200000) g_ubo_ids.clear(); // bounded: re-learned from the next binds
                for (const auto& f : fresh) g_ubo_ids.emplace(f.first, f.second);
            }
        }
        for (uint32_t i : lod_make) {
            bound[i] = LodCopyFor(*cs->dev, sets[i], lod_now);
            if (bound[i] != sets[i]) g_lod_copy_binds.fetch_add(1, std::memory_order_relaxed);
        }
        if (!bound.empty()) {
            cs->dev->d.CmdBindDescriptorSets(cb, bp, layout, first, n, bound.data(), ndyn, dyn);
            return;
        }
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBindDescriptorSets(cb, bp, layout, first, n, sets, ndyn, dyn);
}
VKAPI_ATTR void VKAPI_CALL CmdPushConstants_h(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                                              const void* values)
{
    CbState* cs = Cb(cb);
    if (cs) {
        const auto* b = static_cast<const uint8_t*>(values);
        bool found = false;
        for (auto& p : cs->pushes)
            if (p.layout == layout && p.stages == stages && p.offset == offset) { p.bytes.assign(b, b + size); found = true; }
        if (!found && cs->pushes.size() < 16) cs->pushes.push_back({layout, stages, offset, std::vector<uint8_t>(b, b + size)});
        if ((stages & kVertexStages) && size >= 64) {
            cs->push_id = NonZero(Mix(0x9c, Mix(offset, size)) & ~kSecondaryTag);
            if (cs->last_push.size() != size || std::memcmp(cs->last_push.data(), b, size) != 0) {
                cs->last_push.assign(b, b + size);
                RecEvent r;
                r.t = RecEvent::Push;
                r.ev.resource = cs->push_id;
                r.a = static_cast<uint32_t>(cs->blob.size());
                r.b = std::min<uint32_t>(size, static_cast<uint32_t>(kMaxCamBytes));
                cs->blob.insert(cs->blob.end(), b, b + r.b);
                cs->ev.push_back(r);
            }
        }
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdPushConstants(cb, layout, stages, offset, size, values);
}

VKAPI_ATTR void VKAPI_CALL CmdDraw_h(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    CbState* cs = Cb(cb);
    if (cs) OnDraw(*cs, uint64_t(vc) * ic, false);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDraw(cb, vc, ic, fv, fi);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndexed_h(VkCommandBuffer cb, uint32_t n, uint32_t ic, uint32_t fi, int32_t vo, uint32_t fin)
{
    CbState* cs = Cb(cb);
    if (cs) OnDraw(*cs, uint64_t(n) * ic, false);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDrawIndexed(cb, n, ic, fi, vo, fin);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndirect_h(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    CbState* cs = Cb(cb);
    if (cs) OnDraw(*cs, 0, true);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDrawIndirect(cb, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndexedIndirect_h(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    CbState* cs = Cb(cb);
    if (cs) OnDraw(*cs, 0, true);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDrawIndexedIndirect(cb, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndirectCount_h(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t m, uint32_t s)
{
    CbState* cs = Cb(cb);
    if (cs) OnDraw(*cs, 0, true);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDrawIndirectCount(cb, b, o, cbuf, co, m, s);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndexedIndirectCount_h(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t m,
                                                         uint32_t s)
{
    CbState* cs = Cb(cb);
    if (cs) OnDraw(*cs, 0, true);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdDrawIndexedIndirectCount(cb, b, o, cbuf, co, m, s);
}

// Barriers: reads of the scene colour (the DLSS point is right before), and layouts.
template <class B> void BarrierImages(CbState& cs, uint32_t n, const B* bs, bool sync2)
{
    // A full-size picture that is behind its twin is brought up to date before the game makes it readable.
    // Not the scene colour: its reader is the DLSS point (or the next thing that uses it), which brings it back itself.
    if (!cs.world_dirty.empty() && !cs.in_pass)
        for (uint32_t i = 0; i < n; ++i) {
            if (!IsReadLayout(bs[i].newLayout) || bs[i].oldLayout == bs[i].newLayout) continue;
            Id cls = 0;
            {
                std::shared_lock<std::shared_mutex> l(g_obj_mu);
                if (const ImageInfo* ii = ImageOf(bs[i].image)) cls = ii->cls;
            }
            if (cls && cls != cs.sel_color) WorldRestoreOne(cs, bs[i].image);
        }
    for (uint32_t i = 0; i < n; ++i) {
        const VkAccessFlags2 src = bs[i].srcAccessMask, dst = bs[i].dstAccessMask;
        (void)sync2;
        if (!cs.in_pass && BarrierIsRead(bs[i].oldLayout, bs[i].newLayout, src, dst)) OnRead(cs, bs[i].image, bs[i].newLayout, 1);
        else if (bs[i].oldLayout != bs[i].newLayout && !cs.pending_reads.empty()) OnLayoutChange(cs, bs[i].image, bs[i].newLayout);
    }
    for (uint32_t i = 0; i < n; ++i)
        if (bs[i].oldLayout != bs[i].newLayout) SetLayout(bs[i].image, bs[i].newLayout);
}
VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier_h(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f, uint32_t nm,
                                                const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni,
                                                const VkImageMemoryBarrier* im)
{
    CbState* cs = Cb(cb);
    if (cs) BarrierImages(*cs, ni, im, false);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdPipelineBarrier(cb, ss, ds, f, nm, m, nb, b, ni, im);
}
VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier2_h(VkCommandBuffer cb, const VkDependencyInfo* di)
{
    CbState* cs = Cb(cb);
    if (cs && di) BarrierImages(*cs, di->imageMemoryBarrierCount, di->pImageMemoryBarriers, true);
    (cs ? cs->dev : DeviceOf(cb))->d.CmdPipelineBarrier2(cb, di);
}

VKAPI_ATTR void VKAPI_CALL CmdCopyImage_h(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* r)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, s, sl, H(d), true); WorldOnTransfer(*cs, d); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdCopyImage(cb, s, sl, d, dl, n, r);
}
VKAPI_ATTR void VKAPI_CALL CmdCopyImage2_h(VkCommandBuffer cb, const VkCopyImageInfo2* i)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, i->srcImage, i->srcImageLayout, H(i->dstImage), true); WorldOnTransfer(*cs, i->dstImage); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdCopyImage2(cb, i);
}
VKAPI_ATTR void VKAPI_CALL CmdBlitImage_h(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* r,
                                          VkFilter f)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, s, sl, H(d), true); WorldOnTransfer(*cs, d); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBlitImage(cb, s, sl, d, dl, n, r, f);
}
VKAPI_ATTR void VKAPI_CALL CmdBlitImage2_h(VkCommandBuffer cb, const VkBlitImageInfo2* i)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, i->srcImage, i->srcImageLayout, H(i->dstImage), true); WorldOnTransfer(*cs, i->dstImage); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdBlitImage2(cb, i);
}
VKAPI_ATTR void VKAPI_CALL CmdResolveImage_h(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                                             const VkImageResolve* r)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, s, sl, H(d), true); WorldOnTransfer(*cs, d); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdResolveImage(cb, s, sl, d, dl, n, r);
}
VKAPI_ATTR void VKAPI_CALL CmdResolveImage2_h(VkCommandBuffer cb, const VkResolveImageInfo2* i)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, i->srcImage, i->srcImageLayout, H(i->dstImage), true); WorldOnTransfer(*cs, i->dstImage); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdResolveImage2(cb, i);
}
VKAPI_ATTR void VKAPI_CALL CmdCopyImageToBuffer_h(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer d, uint32_t n, const VkBufferImageCopy* r)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, s, sl, H(d), false); WorldOnTransfer(*cs, VK_NULL_HANDLE); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdCopyImageToBuffer(cb, s, sl, d, n, r);
}
VKAPI_ATTR void VKAPI_CALL CmdCopyImageToBuffer2_h(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i)
{
    CbState* cs = Cb(cb);
    if (cs) { OnCopyRead(*cs, i->srcImage, i->srcImageLayout, H(i->dstBuffer), false); WorldOnTransfer(*cs, VK_NULL_HANDLE); }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdCopyImageToBuffer2(cb, i);
}
VKAPI_ATTR void VKAPI_CALL CmdClearDepthStencilImage_h(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearDepthStencilValue* v, uint32_t n,
                                                       const VkImageSubresourceRange* r)
{
    CbState* cs = Cb(cb);
    if (cs) {
        Id cls = 0;
        {
            std::shared_lock<std::shared_mutex> lk(g_obj_mu);
            if (const ImageInfo* ii = ImageOf(img)) cls = ii->cls;
        }
        if (cls) {
            Event e;
            e.kind = Kind::ClearDepth;
            e.resource = cls;
            AddModel(*cs, e);
        }
        WorldOnTransfer(*cs, img);
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdClearDepthStencilImage(cb, img, l, v, n, r);
}
VKAPI_ATTR void VKAPI_CALL CmdCopyBuffer_h(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* r)
{
    CbState* cs = Cb(cb);
    if (cs)
        for (uint32_t i = 0; i < n && i < 64; ++i) {
            RecEvent e;
            e.t = RecEvent::BufCopy;
            e.src = s;
            e.dst = d;
            e.so = r[i].srcOffset;
            e.dof = r[i].dstOffset;
            e.size = r[i].size;
            cs->ev.push_back(e);
        }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdCopyBuffer(cb, s, d, n, r);
}
VKAPI_ATTR void VKAPI_CALL CmdCopyBuffer2_h(VkCommandBuffer cb, const VkCopyBufferInfo2* i)
{
    CbState* cs = Cb(cb);
    if (cs)
        for (uint32_t k = 0; k < i->regionCount && k < 64; ++k) {
            RecEvent e;
            e.t = RecEvent::BufCopy;
            e.src = i->srcBuffer;
            e.dst = i->dstBuffer;
            e.so = i->pRegions[k].srcOffset;
            e.dof = i->pRegions[k].dstOffset;
            e.size = i->pRegions[k].size;
            cs->ev.push_back(e);
        }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdCopyBuffer2(cb, i);
}
VKAPI_ATTR void VKAPI_CALL CmdUpdateBuffer_h(VkCommandBuffer cb, VkBuffer d, VkDeviceSize off, VkDeviceSize size, const void* data)
{
    CbState* cs = Cb(cb);
    if (cs && size >= 64 && size <= 65536) {
        RecEvent e;
        e.t = RecEvent::BufUpdate;
        e.dst = d;
        e.dof = off;
        e.size = size;
        e.a = static_cast<uint32_t>(cs->blob.size());
        e.b = static_cast<uint32_t>(size);
        const auto* b = static_cast<const uint8_t*>(data);
        cs->blob.insert(cs->blob.end(), b, b + size);
        cs->ev.push_back(e);
    }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdUpdateBuffer(cb, d, off, size, data);
}
VKAPI_ATTR void VKAPI_CALL CmdExecuteCommands_h(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* secs)
{
    CbState* cs = Cb(cb);
    if (cs && !cs->in_pass) ResolveReads(*cs, kUserSecondary, 0, 0);
    if (cs && !cs->in_pass) WorldInterrupt(*cs);
    if (cs) { // Vulkan invalidates primary binding and dynamic state at ExecuteCommands.
        cs->block_rate = 0xFF;
        cs->vp_n = cs->sc_n = 0;
        cs->vp_ours = cs->vp_stale = cs->sc_ours = cs->sc_stale = false;
        cs->gfx_pipe = cs->comp_pipe = VK_NULL_HANDLE;
        for (auto& b : cs->gfx_sets) b = {};
        for (auto& b : cs->comp_sets) b = {};
        for (auto& ids : cs->gfx_ubo_ids) ids.clear();
        cs->pushes.clear(); cs->last_push.clear(); cs->push_id = 0;
    }
    if (cs)
        for (uint32_t i = 0; i < n; ++i) {
            RecEvent e;
            e.t = RecEvent::Exec;
            e.sec = secs[i];
            e.rt = cs->rt_cls;
            e.depth = cs->depth_cls;
            cs->ev.push_back(e);
            // Scene draws inside secondaries feed the record-time "last scene image" too.
            if (cs->sel_color && cs->rt_cls == cs->sel_color && cs->depth_cls == cs->sel_depth) {
                cs->last_scene_color = cs->rt_img;
                cs->last_scene_depth = cs->depth_img;
                ++cs->scene_draws;
                cs->reads_since_scene = 0;
            }
        }
    (cs ? cs->dev : DeviceOf(cb))->d.CmdExecuteCommands(cb, n, secs);
}

void FinishSubmission(DeviceData& dd, VkQueue q, Host::Submission& receipt, VkResult result)
{
    if (receipt.frame == UINT64_MAX) return;
    auto& h = *HostOf(&dd);
    std::lock_guard<std::mutex> lock(h.mu);
    if (result == VK_SUCCESS && receipt.frame == h.frame) {
        receipt.queue = q;
        h.submitted = receipt;
    } else { h.submitted = {}; h.reset_pending = true; }
}
VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit_h(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f)
{
    DeviceData* dd = DeviceOf(q);
    if (HostOf(dd)) {
        std::vector<VkCommandBuffer> cbs;
        for (uint32_t i = 0; i < n; ++i) cbs.insert(cbs.end(), s[i].pCommandBuffers, s[i].pCommandBuffers + s[i].commandBufferCount);
        Host::Submission receipt;
        OnSubmit(*dd, cbs, receipt);
        const VkResult result = dd->d.QueueSubmit(q, n, s, f);
        FinishSubmission(*dd, q, receipt, result);
        return result;
    }
    return dd->d.QueueSubmit(q, n, s, f);
}
VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2_h(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f)
{
    DeviceData* dd = DeviceOf(q);
    if (HostOf(dd)) {
        std::vector<VkCommandBuffer> cbs;
        for (uint32_t i = 0; i < n; ++i)
            for (uint32_t k = 0; k < s[i].commandBufferInfoCount; ++k) cbs.push_back(s[i].pCommandBufferInfos[k].commandBuffer);
        Host::Submission receipt;
        OnSubmit(*dd, cbs, receipt);
        const VkResult result = dd->d.QueueSubmit2(q, n, s, f);
        FinishSubmission(*dd, q, receipt, result);
        return result;
    }
    return dd->d.QueueSubmit2(q, n, s, f);
}
VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR_h(VkQueue q, const VkPresentInfoKHR* pi)
{
    DeviceData* dd = DeviceOf(q);
    if (HostOf(dd) && pi) {
        // The menu draws onto the picture being shown, on this queue, which the game holds for this call.
        uint32_t family = ~0u;
        bool draws = false;
        {
            std::lock_guard<std::mutex> l(dd->queues_mu);
            auto it = dd->queue_family.find(q);
            if (it != dd->queue_family.end()) {
                family = it->second;
                draws = family < dd->families.size() && (dd->families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT);
            }
        }
        VkSemaphore menu_done = VK_NULL_HANDLE;
        const bool menu = na::vkmenu::Present(dd->device, q, family, draws, *pi, &menu_done);
        VkPresentInfoKHR with_menu = *pi;
        if (menu) {
            with_menu.waitSemaphoreCount = 1;
            with_menu.pWaitSemaphores = &menu_done;
        }
        const VkSwapchainKHR timed = ReflexPresentBegin(*dd, *pi);
        const VkResult r = dd->d.QueuePresentKHR(q, menu ? &with_menu : pi);
        if (menu) na::vkmenu::PresentComplete(dd->device, pi->pSwapchains[0], pi->pImageIndices[0], menu_done,
            r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR ? (pi->pResults ? pi->pResults[0] : r) : r);
        ReflexPresentEnd(*dd, timed);
        OnPresent(*dd, q, *pi, r);
        return r;
    }
    return dd->d.QueuePresentKHR(q, pi);
}

// ================================================================ instance / device
VKAPI_ATTR VkResult VKAPI_CALL CreateInstance_h(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a, VkInstance* out)
{
    auto* chain = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(ci->pNext));
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO))
        chain = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(chain->pNext));
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    const bool active = Cfg().enabled;
    std::vector<const char*> exts;
    if (ci->enabledExtensionCount) exts.assign(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    std::vector<std::string> want_i, want_d;
    if (active) na::vk::VkDlss::RequiredExtensions(&want_i, &want_d);
    std::vector<std::string> keep;
    if (!want_i.empty()) {
        auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        uint32_t cnt = 0;
        std::vector<VkExtensionProperties> have;
        if (enumerate && enumerate(nullptr, &cnt, nullptr) == VK_SUCCESS) { have.resize(cnt); enumerate(nullptr, &cnt, have.data()); have.resize(cnt); }
        for (const auto& w : want_i) {
            bool present = false, listed = false;
            for (const auto& hx : have) present = present || w == hx.extensionName;
            for (const char* e : exts) listed = listed || w == e;
            if (present && !listed) keep.push_back(w);
        }
    }
    for (const auto& k : keep) exts.push_back(k.c_str());
    VkInstanceCreateInfo c = *ci;
    c.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    c.ppEnabledExtensionNames = exts.data();
    VkResult r = create(&c, a, out);
    if (r != VK_SUCCESS && !keep.empty()) r = create(ci, a, out);
    if (r != VK_SUCCESS) return r;

    auto inst = std::make_unique<InstanceData>();
    inst->instance = *out;
    inst->gipa = gipa;
    inst->active = active;
    inst->DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(*out, "vkDestroyInstance"));
    inst->GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(*out, "vkGetPhysicalDeviceMemoryProperties"));
    inst->GetPhysicalDeviceFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(gipa(*out, "vkGetPhysicalDeviceFormatProperties"));
    inst->GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(*out, "vkGetPhysicalDeviceProperties"));
    inst->EnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(*out, "vkEnumerateDeviceExtensionProperties"));
    inst->GetPhysicalDeviceQueueFamilyProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa(*out, "vkGetPhysicalDeviceQueueFamilyProperties"));
    inst->GetPhysicalDeviceSurfaceCapabilitiesKHR =
        reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(gipa(*out, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    if (active) {
        OpenLog();
        Log("NeuralAlias Vulkan layer: on (%s), pid %u, jitter=%d mip_bias=%.2f preset=%u copy_test=%u, DLSS %s", Cfg().ini_path.u8string().c_str(), Pid(),
            Cfg().jitter ? 1 : 0, Cfg().mip_bias, Cfg().preset, Cfg().copy_test, na::vk::VkDlss::BuiltWithDlss() ? "built in" : "not in this build");
        if (!keep.empty()) Log("instance: added %zu extension(s) DLSS needs", keep.size());
        static std::once_flag choices;
        std::call_once(choices, LoadChoices);
    }
    std::unique_lock<std::shared_mutex> l(g_tables_mu);
    g_instances[Key(*out)] = std::move(inst);
    g_tables_epoch.fetch_add(1, std::memory_order_release);
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance_h(VkInstance instance, const VkAllocationCallbacks* a)
{
    std::unique_ptr<InstanceData> inst;
    {
        std::unique_lock<std::shared_mutex> l(g_tables_mu);
        auto it = g_instances.find(Key(instance));
        if (it == g_instances.end()) return;
        inst = std::move(it->second);
        g_instances.erase(it);
        g_tables_epoch.fetch_add(1, std::memory_order_release);
    }
    inst->DestroyInstance(instance, a);
}

// ================================================================ what the menu's More cards show and do
// The Debug menu's rows, the DX menu's own (glass_bridge.cpp, FillDebug), in the same order and words.
enum DebugId { kDbgCaptureDlaa = 1, kDbgCapturePresents, kDbgRecord, kDbgView, kDbgSmear, kDbgCrumbs, kDbgIndicator, kDbgJitter, kDbgSharpener = 12 };

// NVIDIA's own on-screen DLSS indicator: one value in the registry, read here, set through an
// elevated reg.exe (Windows asks first), exactly as the DX menu does it (overlay/dlss_debug.cpp).
#if defined(_WIN32)
constexpr const wchar_t* kNgxKey = L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore";
bool IndicatorOn(bool* known)
{
    static std::mutex mu;
    static ULONGLONG read_at = 0;
    static bool on = false, is_known = false;
    std::lock_guard<std::mutex> l(mu);
    const ULONGLONG now = GetTickCount64();
    if (!read_at || now - read_at > 2000) {
        read_at = now;
        on = is_known = false;
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kNgxKey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
            DWORD v = 0, cb = sizeof v, type = 0;
            is_known = true; // the key exists; without the value the indicator is off
            if (RegQueryValueExW(k, L"ShowDlssIndicator", nullptr, &type, reinterpret_cast<BYTE*>(&v), &cb) == ERROR_SUCCESS && type == REG_DWORD) on = v != 0;
            RegCloseKey(k);
        }
    }
    if (known) *known = is_known;
    return on;
}
void SetIndicator(bool on)
{
    wchar_t args[512];
    if (on) swprintf_s(args, L"add \"HKLM\\%s\" /v ShowDlssIndicator /t REG_DWORD /d 1024 /f", kNgxKey);
    else swprintf_s(args, L"delete \"HKLM\\%s\" /v ShowDlssIndicator /f", kNgxKey);
    const HINSTANCE r = ShellExecuteW(nullptr, L"runas", L"reg.exe", args, nullptr, SW_HIDE);
    Log("debug: NVIDIA DLSS indicator asked %s (Windows asks for permission first; started: %s)", on ? "on" : "off", reinterpret_cast<INT_PTR>(r) > 32 ? "yes" : "no");
}
constexpr bool kIndicatorHere = true;
#else
bool IndicatorOn(bool* known) { if (known) *known = false; return false; }
void SetIndicator(bool) {}
constexpr bool kIndicatorHere = false;
#endif

void FillMenuReflex(na::glass::Snapshot& n)
{
    std::shared_lock<std::shared_mutex> l(g_tables_mu);
    for (auto& kv : g_devices)
        if (kv.second->host) { ReflexFill(*kv.second, n); return; }
}

void MenuFill(na::glass::Snapshot& n)
{
    using na::glass::DebugItem;
    FillMenuReflex(n);
    // The levels, as on DX: DLAA and two levels, whichever method makes them. The word beside them says how the
    // level on screen is made.
    const uint32_t asked = g_level.load(std::memory_order_relaxed);
    const bool evaluator = Cfg().copy_test || (na::vk::VkDlss::BuiltWithDlss() && g_menu_picture.load() != 3);
    n.sharpness_offered = n.dlss_model_offered = n.dlss_offered = evaluator;
    n.levels = {{"DLAA", evaluator}, {"Quality", evaluator}, {"Performance", evaluator}};
    n.level = asked == 1 || asked == 3 ? 1 : asked == 2 ? 2 : 0; // the menu's order: DLAA, Quality, Performance; Balanced reads as Quality
    if (n.enabled && asked && evaluator) {
        switch (g_level_word.load(std::memory_order_relaxed)) {
        case 2: n.status = na::glass::PictureStatus::Upscaled; break;
        case 3: n.status = na::glass::PictureStatus::UpscaledShaders; break;
        case 4: n.status = na::glass::PictureStatus::FailedToStart; break;
        default: n.status = na::glass::PictureStatus::Preparing; break;
        }
    }
    // LOD Bias, as on DX: the total sets itself from the level on screen; a number picked here
    // replaces it until the level is changed. Live: the game's texture bindings are given samplers
    // remade for the new total (LodSampler), no restart.
    n.lod_x100 = g_lod_total_x100.load(std::memory_order_relaxed);
    n.lod_can = n.enabled && evaluator && Cfg().jitter && Cfg().mip_bias != 0.f;
    n.lod_word = !n.lod_can ? "" : !g_lod_samplers.load() ? "Waiting for samplers" : g_lod_swaps.load() ? "Ready" : "Preparing";
    const bool on = g_user_on.load(std::memory_order_relaxed);
    const CaptureState cap = CaptureNow();
    char text[200];
    std::snprintf(text, sizeof text, "Capture %u", kCaptureDlaaFrames);
    n.debug_capture = {
        {kDbgCaptureDlaa, "DLAA frames, in and out", text, cap.dlaa_busy, on && !cap.dlaa_busy && !cap.shown_busy},
        {kDbgCapturePresents, "40 frames as shown", "Capture", cap.shown_busy, !cap.shown_busy && !cap.dlaa_busy},
        {kDbgRecord, "Debug folder for a report", "Record", false, !cap.shown_busy && !cap.dlaa_busy},
    };
    bool known = false;
    const bool indicator = IndicatorOn(&known) && known;
    n.debug_diagnose = {
        {kDbgView, "Show what DLAA is given", "Off", false, false},     // as on DX11: not on this route
        {kDbgSmear, "Smear test, about 20 s", "Start", false, false},   // as on DX11: not on this route
        {kDbgCrumbs, "GPU breadcrumbs for crashes", "Off", false, false}, // a Direct3D 12 tool; Vulkan has none yet
        {kDbgJitter, "Jitter pattern", g_jitter_r2.load(std::memory_order_relaxed) ? "R2" : "Halton", false, Cfg().jitter && evaluator},
        {kDbgIndicator, "NVIDIA DLSS indicator", indicator ? "On" : "Off", indicator, kIndicatorHere},
        {kDbgSharpener, "Sharpening method", g_sharpen_stock.load(std::memory_order_relaxed) ? "AMD RCAS" : "NeuralAlias", g_sharpen_stock.load(std::memory_order_relaxed) != 0, true},
    };
    n.debug_note = cap.note;
}

// The menu's level buttons, in the menu's order (DLAA, Quality, Performance), which is also the levels' own
// numbering now that Balanced is not offered. Live: the level is made ready beside the picture on screen and
// takes over when it is (WorldPlan).
void MenuSetLevel(int index)
{
    if (index < 0 || index > 2) return; // there is no fourth button, and nothing else may pick Balanced
    const uint32_t level = static_cast<uint32_t>(index);
    if (g_level.exchange(level) == level) return;
    g_lod_pick_x100.store(0); // DX: a number picked by hand holds until the level is changed
    SaveChoices();
    Log("menu: level set to %s (live)", LevelName(level));
}
// LOD Bias picked in the menu: a total, 158 = -1.58.
void MenuSetLod(int x100)
{
    g_lod_pick_x100.store(std::clamp(x100, 0, 300));
    SaveChoices();
    Log("menu: LOD Bias picked: a total of -%.2f (live, in force within a few pictures)", std::clamp(x100, 0, 300) / 100.0);
}

// A Debug menu button. Returns 1 when the menu should go out of view (both capture buttons, as on DX).
int MenuDebug(int id)
{
    int close = 0;
    switch (id) {
    case kDbgCaptureDlaa: close = CaptureStart(1) ? 1 : 0; break;
    case kDbgCapturePresents: close = CaptureStart(2) ? 1 : 0; break;
    case kDbgRecord: CaptureStart(3); break;
    case kDbgJitter:
        if (!Cfg().jitter) return 0;
        g_jitter_r2.store(g_jitter_r2.load() ? 0u : 1u);
        SaveChoices();
        Log("menu: jitter pattern set to %s (live)", g_jitter_r2.load() ? "R2" : "Halton");
        break;
    case kDbgIndicator: { bool known = false; SetIndicator(!(IndicatorOn(&known) && known)); break; }
    case kDbgSharpener: // live, this run only
        g_sharpen_stock.store(g_sharpen_stock.load() ? 0u : 1u);
        Log("menu: sharpening method set to %s (live, this run only)", g_sharpen_stock.load() ? "AMD RCAS" : "NeuralAlias Sharpening");
        break;
    default: return 0;
    }
    Log("menu: debug button %d", id);
    return close;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice_h(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a, VkDevice* out)
{
    InstanceData* inst = InstanceOf(phys);
    auto* chain = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(ci->pNext));
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO))
        chain = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(chain->pNext));
    if (!chain || !inst) return VK_ERROR_INITIALIZATION_FAILED;
    // The loader's callback for command buffers a layer makes itself (the menu's).
    PFN_vkSetDeviceLoaderData set_loader_data = nullptr;
    for (auto* c = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(ci->pNext)); c; c = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(c->pNext)))
        if (c->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && c->function == VK_LOADER_DATA_CALLBACK) set_loader_data = c->u.pfnSetDeviceLoaderData;
    PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst->instance, "vkCreateDevice"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;

    std::vector<const char*> exts;
    if (ci->enabledExtensionCount) exts.assign(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    std::vector<std::string> want_i, want_d, keep;
    if (inst->active) na::vk::VkDlss::RequiredExtensions(&want_i, &want_d);
    if (!want_d.empty() && inst->EnumerateDeviceExtensionProperties) {
        uint32_t cnt = 0;
        std::vector<VkExtensionProperties> have;
        if (inst->EnumerateDeviceExtensionProperties(phys, nullptr, &cnt, nullptr) == VK_SUCCESS) {
            have.resize(cnt);
            inst->EnumerateDeviceExtensionProperties(phys, nullptr, &cnt, have.data());
            have.resize(cnt);
        }
        for (const auto& w : want_d) {
            bool present = false, listed = false;
            for (const auto& hx : have) present = present || w == hx.extensionName;
            for (const char* e : exts) listed = listed || w == e;
            if (present && !listed) keep.push_back(w);
        }
    }
    for (const auto& k : keep) exts.push_back(k.c_str());
    // Shading in blocks, for the shaders method of Quality / Performance: the extension and its per-pipeline
    // rate are switched on where the card has them and the game did not ask itself. A game that asked is left as it asked.
    bool fsr_added = false, fsr_game = false;
    const char* fsr_why = "this graphics card's driver cannot shade in blocks";
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr_feature{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    if (inst->active && inst->EnumerateDeviceExtensionProperties) {
        uint32_t cnt = 0;
        std::vector<VkExtensionProperties> have;
        if (inst->EnumerateDeviceExtensionProperties(phys, nullptr, &cnt, nullptr) == VK_SUCCESS) {
            have.resize(cnt);
            inst->EnumerateDeviceExtensionProperties(phys, nullptr, &cnt, have.data());
            have.resize(cnt);
        }
        bool present = false, listed = false;
        for (const auto& hx : have) present = present || !std::strcmp(hx.extensionName, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
        for (const char* e : exts) listed = listed || !std::strcmp(e, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
        const VkPhysicalDeviceFragmentShadingRateFeaturesKHR* game = nullptr;
        for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR) game = reinterpret_cast<const VkPhysicalDeviceFragmentShadingRateFeaturesKHR*>(p);
        if (listed || game) {
            fsr_game = listed && game && game->pipelineFragmentShadingRate;
            if (!fsr_game) fsr_why = "the game sets up shading rates itself, without the per-pipeline rate";
        } else if (present) {
            auto features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst->instance, "vkGetPhysicalDeviceFeatures2"));
            if (!features2) features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst->instance, "vkGetPhysicalDeviceFeatures2KHR"));
            VkPhysicalDeviceProperties pp{};
            if (inst->GetPhysicalDeviceProperties) inst->GetPhysicalDeviceProperties(phys, &pp);
            VkPhysicalDeviceFragmentShadingRateFeaturesKHR can{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            f2.pNext = &can;
            if (features2) features2(phys, &f2);
            if (can.pipelineFragmentShadingRate && pp.apiVersion >= VK_API_VERSION_1_2) { // 1.2: what the extension builds on is part of the card's Vulkan
                exts.push_back(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
                // A game that asked for an older Vulkan than the card's: what the extension builds on is named too.
                bool rp2_has = false, rp2_listed = false;
                for (const auto& hx : have) rp2_has = rp2_has || !std::strcmp(hx.extensionName, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
                for (const char* e : exts) rp2_listed = rp2_listed || !std::strcmp(e, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
                if (rp2_has && !rp2_listed) exts.push_back(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
                fsr_feature.pipelineFragmentShadingRate = VK_TRUE;
                fsr_added = true;
            }
        }
    }
    VkDeviceCreateInfo c = *ci;
    c.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    c.ppEnabledExtensionNames = exts.data();
    if (fsr_added) {
        fsr_feature.pNext = const_cast<void*>(c.pNext);
        c.pNext = &fsr_feature;
    }

    // NGX obtains buffer addresses and emits unformatted storage writes even for a 1.1 game.
    // Keep feature structures supplied by the application intact. Disable NGX if it
    // cannot be used with that contract, and let the original device creation succeed.
    bool ngx_features = false;
    VkPhysicalDeviceBufferDeviceAddressFeatures address{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceBufferDeviceAddressFeaturesEXT address_ext{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT};
    if (inst->active && !Cfg().copy_test && na::vk::VkDlss::BuiltWithDlss()) {
        uint32_t count=0;
        std::vector<VkExtensionProperties> have;
        if (inst->EnumerateDeviceExtensionProperties && inst->EnumerateDeviceExtensionProperties(phys,nullptr,&count,nullptr)==VK_SUCCESS) {
            have.resize(count);
            if (inst->EnumerateDeviceExtensionProperties(phys,nullptr,&count,have.data())==VK_SUCCESS) have.resize(count); else have.clear();
        }
        const auto listed = [&](const char* name) { return std::any_of(exts.begin(),exts.end(),[&](const char* e){return !std::strcmp(e,name);}); };
        const auto has = [&](const char* name) { return std::any_of(have.begin(),have.end(),[&](const auto& e){return !std::strcmp(e.extensionName,name);}); };
        const VkBool32* game_address=nullptr;
        const VkPhysicalDeviceFeatures* core=ci->pEnabledFeatures;
        for (auto* p=static_cast<const VkBaseInStructure*>(ci->pNext); p; p=p->pNext) {
            if (p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) game_address=&reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(p)->bufferDeviceAddress;
            if (p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) game_address=&reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(p)->bufferDeviceAddress;
            if (p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT) game_address=&reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeaturesEXT*>(p)->bufferDeviceAddress;
            if (p->sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) core=&reinterpret_cast<const VkPhysicalDeviceFeatures2*>(p)->features;
        }
        bool writes = core && core->shaderStorageImageWriteWithoutFormat;
        if (has("VK_KHR_format_feature_flags2")) {
            if (!listed("VK_KHR_format_feature_flags2")) exts.push_back("VK_KHR_format_feature_flags2");
            writes=true;
        }
        bool enabled = game_address && *game_address;
        if (!game_address && writes) {
            const bool use_ext=listed(VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
            const char* name=use_ext ? VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME : VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME;
            auto query=reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst->instance,"vkGetPhysicalDeviceFeatures2"));
            if (!query) query=reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst->instance,"vkGetPhysicalDeviceFeatures2KHR"));
            if (query && has(name)) {
                VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                supported.pNext=use_ext ? static_cast<void*>(&address_ext) : static_cast<void*>(&address);
                query(phys,&supported);
                enabled=use_ext ? address_ext.bufferDeviceAddress : address.bufferDeviceAddress;
                if (enabled) {
                    if (!listed(name)) exts.push_back(name);
                    if (use_ext) { address_ext={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT}; address_ext.bufferDeviceAddress=VK_TRUE; address_ext.pNext=const_cast<void*>(c.pNext); c.pNext=&address_ext; }
                    else { address={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES}; address.bufferDeviceAddress=VK_TRUE; address.pNext=const_cast<void*>(c.pNext); c.pNext=&address; }
                }
            }
        }
        ngx_features=writes && enabled;
        c.enabledExtensionCount=static_cast<uint32_t>(exts.size());
        c.ppEnabledExtensionNames=exts.data();
    }

    // NVIDIA Reflex: the driver's low-latency extension, and the timeline semaphores its wait signals.
    // Tried first with them; if the device cannot be made that way it is made without, and Reflex is
    // greyed out with the reason. A game that asks for the extension itself is left exactly as it asked.
    bool reflex_ext = false, reflex_by_game = false, reflex_timeline = false;
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    bool made = false;
#ifdef VK_NV_low_latency2
    if (inst->active && inst->EnumerateDeviceExtensionProperties) {
        uint32_t cnt = 0;
        std::vector<VkExtensionProperties> have;
        if (inst->EnumerateDeviceExtensionProperties(phys, nullptr, &cnt, nullptr) == VK_SUCCESS) {
            have.resize(cnt);
            inst->EnumerateDeviceExtensionProperties(phys, nullptr, &cnt, have.data());
            have.resize(cnt);
        }
        const auto has = [&](const char* name) { for (const auto& hx : have) if (!std::strcmp(hx.extensionName, name)) return true; return false; };
        const auto listed = [&](const char* name) { for (const char* e : exts) if (!std::strcmp(e, name)) return true; return false; };
        // What the game enabled of timeline semaphores, in whichever of the two structures it used.
        const VkBool32* game_timeline = nullptr;
        bool has_12 = false;
        for (auto* p = static_cast<const VkBaseInStructure*>(ci->pNext); p; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) { has_12 = true; game_timeline = &reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(p)->timelineSemaphore; }
            else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) game_timeline = &reinterpret_cast<const VkPhysicalDeviceTimelineSemaphoreFeatures*>(p)->timelineSemaphore;
        }
        if (listed(VK_NV_LOW_LATENCY_2_EXTENSION_NAME)) {
            reflex_ext = reflex_by_game = true;
            reflex_timeline = game_timeline && *game_timeline;
        } else if ((!game_timeline || *game_timeline) && listed(VK_KHR_SWAPCHAIN_EXTENSION_NAME) && (listed("VK_KHR_present_id2") || has(VK_KHR_PRESENT_ID_EXTENSION_NAME)) &&
                   has(VK_NV_LOW_LATENCY_2_EXTENSION_NAME) && has(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
            std::vector<const char*> with = exts;
            with.push_back(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
            if (!listed(VK_KHR_PRESENT_ID_EXTENSION_NAME) && !listed("VK_KHR_present_id2")) with.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            if (!listed(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) with.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
            VkDeviceCreateInfo cr = c;
            cr.enabledExtensionCount = static_cast<uint32_t>(with.size());
            cr.ppEnabledExtensionNames = with.data();
            VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
            timeline.timelineSemaphore = VK_TRUE;
            if (!game_timeline && !has_12) { timeline.pNext = const_cast<void*>(cr.pNext); cr.pNext = &timeline; }
            r = create(phys, &cr, a, out);
            if (r == VK_SUCCESS) {
                made = true;
                reflex_ext = reflex_timeline = true;
            } else Log("reflex: the device could not be made with the driver's low-latency extension (result %d); made without it, Reflex is greyed out", static_cast<int>(r));
        }
    }
#endif
    if (!made) r = create(phys, &c, a, out);
    if (r != VK_SUCCESS && (!keep.empty() || fsr_added || c.pNext != ci->pNext || c.enabledExtensionCount != ci->enabledExtensionCount)) {
        ngx_features = false;
        keep.clear();
        if (fsr_added) fsr_why = "the device could not be made with shading in blocks switched on";
        fsr_added = false;
        r = create(phys, ci, a, out);
    }
    if (r != VK_SUCCESS) return r;

    auto dd = std::make_unique<DeviceData>();
    dd->device = *out;
    dd->phys = phys;
    dd->inst = inst;
    dd->gdpa = gdpa;
    dd->ngx_features = ngx_features;
    dd->fsr = fsr_added || fsr_game;
    dd->fsr_why = fsr_why;
    dd->reflex.extension = reflex_ext;
    dd->reflex.by_game = reflex_by_game;
    dd->reflex.timeline = reflex_timeline;
#ifdef VK_NV_low_latency2
    if (reflex_ext) {
        Reflex& rx = dd->reflex;
        rx.set_mode = reinterpret_cast<PFN_vkSetLatencySleepModeNV>(gdpa(*out, "vkSetLatencySleepModeNV"));
        rx.sleep = reinterpret_cast<PFN_vkLatencySleepNV>(gdpa(*out, "vkLatencySleepNV"));
        rx.marker = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(gdpa(*out, "vkSetLatencyMarkerNV"));
        rx.timings = reinterpret_cast<PFN_vkGetLatencyTimingsNV>(gdpa(*out, "vkGetLatencyTimingsNV"));
        rx.wait = reinterpret_cast<PFN_vkWaitSemaphores>(gdpa(*out, "vkWaitSemaphoresKHR"));
        if (!rx.wait) rx.wait = reinterpret_cast<PFN_vkWaitSemaphores>(gdpa(*out, "vkWaitSemaphores"));
        const auto make_semaphore = reinterpret_cast<PFN_vkCreateSemaphore>(gdpa(*out, "vkCreateSemaphore"));
        if (!rx.set_mode || !rx.sleep || !rx.marker) {
            rx.extension = false;
            Log("reflex: the driver's low-latency functions did not answer; Reflex is greyed out");
        } else if (!reflex_by_game && reflex_timeline && rx.wait && make_semaphore) {
            VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            sci.pNext = &type;
            if (make_semaphore(*out, &sci, nullptr, &rx.sem) != VK_SUCCESS) rx.sem = VK_NULL_HANDLE;
        }
        Log("reflex: the driver's low-latency extension is on%s; switch %s", reflex_by_game ? " (the game asked for it itself)" : " (added by NeuralAlias)",
            g_reflex.load() == 0 ? "Off" : g_reflex.load() == 1 ? "On" : "On + Boost");
    } else if (inst->active) Log("reflex: this graphics card's driver does not offer the low-latency extension; Reflex is greyed out");
#endif
#define NA_LOAD(n) dd->d.n = reinterpret_cast<PFN_vk##n>(gdpa(*out, "vk" #n));
#define NA_LOAD2(n, alt)                                                                  \
    dd->d.n = reinterpret_cast<PFN_vk##n>(gdpa(*out, "vk" #n));                          \
    if (!dd->d.n) dd->d.n = reinterpret_cast<PFN_vk##n>(gdpa(*out, alt));
    NA_VK_DEVICE_FNS(NA_LOAD)
    NA_VK_DEVICE_FNS_ALIASED(NA_LOAD2)
    NA_VK_DEVICE_FNS_KHR(NA_LOAD)
#undef NA_LOAD
#undef NA_LOAD2
    if (!dd->d.CmdPushDescriptorSetKHR) dd->d.CmdPushDescriptorSetKHR = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(gdpa(*out, "vkCmdPushDescriptorSet"));
    if (!dd->d.CmdPushDescriptorSetWithTemplateKHR)
        dd->d.CmdPushDescriptorSetWithTemplateKHR = reinterpret_cast<PFN_vkCmdPushDescriptorSetWithTemplateKHR>(gdpa(*out, "vkCmdPushDescriptorSetWithTemplate"));
    if (dd->fsr && !dd->d.CmdSetFragmentShadingRateKHR) {
        dd->fsr = false;
        dd->fsr_why = "the driver's shading-rate function did not answer";
    }
    if (inst->active)
        Log("shading rate: %s", dd->fsr ? (fsr_game ? "the game switched block shading on itself; the shaders method can use it"
                                                    : "block shading is switched on for the shaders method (added by NeuralAlias)")
                                        : dd->fsr_why);
    if (!dd->d.CmdDrawIndirectCount) dd->d.CmdDrawIndirectCount = reinterpret_cast<PFN_vkCmdDrawIndirectCount>(gdpa(*out, "vkCmdDrawIndirectCountAMD"));
    if (!dd->d.CmdDrawIndexedIndirectCount)
        dd->d.CmdDrawIndexedIndirectCount = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(gdpa(*out, "vkCmdDrawIndexedIndirectCountAMD"));
    if (inst->GetPhysicalDeviceMemoryProperties) inst->GetPhysicalDeviceMemoryProperties(phys, &dd->mem);
    if (inst->GetPhysicalDeviceProperties) inst->GetPhysicalDeviceProperties(phys, &dd->props);
    dd->GetDeviceQueue2 = reinterpret_cast<PFN_vkGetDeviceQueue2>(gdpa(*out, "vkGetDeviceQueue2"));
    if (inst->GetPhysicalDeviceQueueFamilyProperties) {
        uint32_t n = 0;
        inst->GetPhysicalDeviceQueueFamilyProperties(phys, &n, nullptr);
        dd->families.resize(n);
        inst->GetPhysicalDeviceQueueFamilyProperties(phys, &n, dd->families.data());
        dd->families.resize(n);
    }
    if (inst->active) {
        Log("device: %s created%s", dd->props.deviceName, keep.empty() ? "" : " (with the extensions DLSS needs)");
        na::vkmenu::Services sv;
        sv.log = [](const char* line) { Log("%s", line); };
        sv.dlaa_on = [] { return g_user_on.load(std::memory_order_relaxed); };
        sv.set_dlaa_on = [](bool on) { g_user_on.store(on, std::memory_order_relaxed); LodRefresh(); };
        sv.picture = [] { return g_menu_picture.load(std::memory_order_relaxed); };
        sv.sharpness = [] { return static_cast<int>(g_sharpness.load(std::memory_order_relaxed)); };
        sv.set_sharpness = [](int percent) { g_sharpness.store(static_cast<uint32_t>(std::clamp(percent, 0, 100)), std::memory_order_relaxed); };
        sv.save = &SaveChoices;
        sv.fill = &MenuFill;
        sv.debug = &MenuDebug;
        sv.set_reflex = [](int mode) {
            if (mode < 0 || mode > 2) return;
            g_reflex.store(mode, std::memory_order_relaxed); // the next Present gives it to the driver: no restart
            SaveChoices();
            Log("menu: NVIDIA Reflex set to %s", mode == 0 ? "Off" : mode == 1 ? "On" : "On + Boost");
        };
        sv.paper_white = [] { return g_paper_white.load(); };
        sv.set_paper_white = [](int nits) { g_paper_white.store(std::clamp(nits,80,1000)); };
        sv.dlss_model = [] { return static_cast<int>(g_dlss_model.load(std::memory_order_relaxed)); };
        sv.set_dlss_model = [](int model) { if (na::vk::ModelOffered(model)) g_dlss_model.store(model, std::memory_order_relaxed); };
        sv.jitter_r2 = [] { return g_jitter_r2.load(std::memory_order_relaxed) != 0; };
        sv.set_jitter_r2 = [](bool r2) { g_jitter_r2.store(r2 ? 1u : 0u, std::memory_order_relaxed); };
        sv.set_level = [](int index) { MenuSetLevel(index); };
        sv.set_lod = [](int x100) { MenuSetLod(x100); };
        na::vkmenu::Configure(sv);
        na::vkmenu::Api api;
        const VkDevice made_device = *out;
        api.Load(made_device, [&](const char* name) { return gdpa(made_device, name); });
        api.memory = dd->mem;
        api.set_loader_data = set_loader_data;
        na::vkmenu::DeviceCreated(api);
    }
    std::unique_lock<std::shared_mutex> l(g_tables_mu);
    g_devices[Key(*out)] = std::move(dd);
    g_tables_epoch.fetch_add(1, std::memory_order_release);
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice_h(VkDevice device, const VkAllocationCallbacks* a)
{
    std::unique_ptr<DeviceData> dd;
    {
        std::unique_lock<std::shared_mutex> l(g_tables_mu);
        auto it = g_devices.find(Key(device));
        if (it == g_devices.end()) return;
        dd = std::move(it->second);
        g_devices.erase(it);
        g_tables_epoch.fetch_add(1, std::memory_order_release);
    }
    na::vkmenu::DeviceDestroyed(device);
    if (dd->reflex.sem) {
        if (const auto destroy = reinterpret_cast<PFN_vkDestroySemaphore>(dd->gdpa(device, "vkDestroySemaphore"))) destroy(device, dd->reflex.sem, nullptr);
        dd->reflex.sem = VK_NULL_HANDLE;
    }
    if (Host* h = dd->host.get()) {
        dd->d.DeviceWaitIdle(device);
        std::lock_guard<std::mutex> l(h->mu);
        h->dlss.Shutdown();
        SaveCaptured(*h, true);
        WorldRetireAll(*h);
        WorldFreeOld(*h, true);
        LodFreeOld(*dd, true);
        FreeSizedResources(*h);
        ReleaseRetired(*h, true); // the device is idle
        const DeviceDispatch& d = dd->d;
        if (h->ring_ptr) d.UnmapMemory(device, h->ring_mem);
        if (h->ring) d.DestroyBuffer(device, h->ring, nullptr);
        if (h->ring_mem) d.FreeMemory(device, h->ring_mem, nullptr);
        if (h->pool) d.DestroyDescriptorPool(device, h->pool, nullptr);
        if (h->sampler) d.DestroySampler(device, h->sampler, nullptr);
        if (h->motion_pipe) d.DestroyPipeline(device, h->motion_pipe, nullptr);
        if (h->copy_pipe) d.DestroyPipeline(device, h->copy_pipe, nullptr);
        if (h->sharp_pipe) d.DestroyPipeline(device, h->sharp_pipe, nullptr);
        if (h->sharp_pl) d.DestroyPipelineLayout(device, h->sharp_pl, nullptr);
        if (h->sharp_dsl) d.DestroyDescriptorSetLayout(device, h->sharp_dsl, nullptr);
        if (h->sharp_sm) d.DestroyShaderModule(device, h->sharp_sm, nullptr);
        if (h->motion_pl) d.DestroyPipelineLayout(device, h->motion_pl, nullptr);
        if (h->copy_pl) d.DestroyPipelineLayout(device, h->copy_pl, nullptr);
        if (h->motion_dsl) d.DestroyDescriptorSetLayout(device, h->motion_dsl, nullptr);
        if (h->copy_dsl) d.DestroyDescriptorSetLayout(device, h->copy_dsl, nullptr);
        if (h->motion_sm) d.DestroyShaderModule(device, h->motion_sm, nullptr);
        if (h->copy_sm) d.DestroyShaderModule(device, h->copy_sm, nullptr);
        if (h->fold_pipe) d.DestroyPipeline(device, h->fold_pipe, nullptr);
        if (h->fold_pl) d.DestroyPipelineLayout(device, h->fold_pl, nullptr);
        if (h->fold_dsl) d.DestroyDescriptorSetLayout(device, h->fold_dsl, nullptr);
        if (h->fold_sm) d.DestroyShaderModule(device, h->fold_sm, nullptr);
        Log("device: closed after %llu frames (delivered %llu)", static_cast<unsigned long long>(h->frame), static_cast<unsigned long long>(h->stats.delivered));
    }
    {
        std::lock_guard<std::mutex> l(g_cb_mu);
        for (auto it = g_cbs.begin(); it != g_cbs.end();)
            it = it->second->dev == dd.get() ? g_cbs.erase(it) : std::next(it);
        g_cb_epoch.fetch_add(1, std::memory_order_release);
    }
    na::vkcapture::Writer::Get().Drain();
    dd->d.DestroyDevice(device, a);
}

// ================================================================ proc addr
struct Hook { const char* name; PFN_vkVoidFunction fn; };
#define NA_HOOK(n) {"vk" #n, reinterpret_cast<PFN_vkVoidFunction>(&n##_h)}
#define NA_HOOK_ALT(alt, n) {alt, reinterpret_cast<PFN_vkVoidFunction>(&n##_h)}
const Hook kDeviceHooks[] = {
    NA_HOOK(DestroyDevice), NA_HOOK(CreateImage), NA_HOOK(DestroyImage), NA_HOOK(CreateImageView), NA_HOOK(DestroyImageView),
    NA_HOOK(CreateBuffer), NA_HOOK(DestroyBuffer), NA_HOOK(AllocateMemory), NA_HOOK(FreeMemory), NA_HOOK(MapMemory), NA_HOOK(UnmapMemory),
    NA_HOOK(BindBufferMemory), NA_HOOK(BindBufferMemory2), NA_HOOK_ALT("vkBindBufferMemory2KHR", BindBufferMemory2), NA_HOOK(CreateSampler), NA_HOOK(DestroySampler), NA_HOOK(CmdPushDescriptorSetKHR), NA_HOOK(CmdPushDescriptorSetWithTemplateKHR),
    NA_HOOK_ALT("vkCmdPushDescriptorSet", CmdPushDescriptorSetKHR), NA_HOOK_ALT("vkCmdPushDescriptorSetWithTemplate", CmdPushDescriptorSetWithTemplateKHR),
    NA_HOOK(CreateRenderPass), NA_HOOK(CreateRenderPass2), NA_HOOK_ALT("vkCreateRenderPass2KHR", CreateRenderPass2), NA_HOOK(DestroyRenderPass),
    NA_HOOK(CreateFramebuffer), NA_HOOK(DestroyFramebuffer), NA_HOOK(CreateGraphicsPipelines), NA_HOOK(DestroyPipeline),
    NA_HOOK(CreateDescriptorSetLayout), NA_HOOK(DestroyDescriptorSetLayout), NA_HOOK(AllocateDescriptorSets), NA_HOOK(FreeDescriptorSets),
    NA_HOOK(ResetDescriptorPool), NA_HOOK(DestroyDescriptorPool), NA_HOOK(UpdateDescriptorSets), NA_HOOK(CreateDescriptorUpdateTemplate),
    NA_HOOK_ALT("vkCreateDescriptorUpdateTemplateKHR", CreateDescriptorUpdateTemplate), NA_HOOK(DestroyDescriptorUpdateTemplate),
    NA_HOOK_ALT("vkDestroyDescriptorUpdateTemplateKHR", DestroyDescriptorUpdateTemplate), NA_HOOK(UpdateDescriptorSetWithTemplate),
    NA_HOOK_ALT("vkUpdateDescriptorSetWithTemplateKHR", UpdateDescriptorSetWithTemplate), NA_HOOK(CreateSwapchainKHR),
    NA_HOOK(AllocateCommandBuffers), NA_HOOK(FreeCommandBuffers), NA_HOOK(DestroyCommandPool), NA_HOOK(ResetCommandPool),
    NA_HOOK(ResetCommandBuffer), NA_HOOK(BeginCommandBuffer), NA_HOOK(EndCommandBuffer), NA_HOOK(CmdDispatch), NA_HOOK(CmdDispatchIndirect), NA_HOOK(CmdBeginRenderPass), NA_HOOK(CmdBeginRenderPass2),
    NA_HOOK_ALT("vkCmdBeginRenderPass2KHR", CmdBeginRenderPass2), NA_HOOK(CmdNextSubpass), NA_HOOK(CmdNextSubpass2),
    NA_HOOK_ALT("vkCmdNextSubpass2KHR", CmdNextSubpass2), NA_HOOK(CmdEndRenderPass), NA_HOOK(CmdEndRenderPass2),
    NA_HOOK_ALT("vkCmdEndRenderPass2KHR", CmdEndRenderPass2), NA_HOOK(CmdBeginRendering), NA_HOOK_ALT("vkCmdBeginRenderingKHR", CmdBeginRendering),
    NA_HOOK(CmdEndRendering), NA_HOOK_ALT("vkCmdEndRenderingKHR", CmdEndRendering), NA_HOOK(CmdBindPipeline), NA_HOOK(CmdSetViewport),
    NA_HOOK(CmdSetViewportWithCount), NA_HOOK_ALT("vkCmdSetViewportWithCountEXT", CmdSetViewportWithCount), NA_HOOK(CmdSetScissor),
    NA_HOOK(CmdSetScissorWithCount), NA_HOOK_ALT("vkCmdSetScissorWithCountEXT", CmdSetScissorWithCount), NA_HOOK(CmdClearAttachments),
    NA_HOOK(CmdBindDescriptorSets), NA_HOOK(CmdPushConstants), NA_HOOK(CmdDraw), NA_HOOK(CmdDrawIndexed), NA_HOOK(CmdDrawIndirect),
    NA_HOOK(CmdDrawIndexedIndirect), NA_HOOK(CmdDrawIndirectCount), NA_HOOK_ALT("vkCmdDrawIndirectCountKHR", CmdDrawIndirectCount),
    NA_HOOK_ALT("vkCmdDrawIndirectCountAMD", CmdDrawIndirectCount), NA_HOOK(CmdDrawIndexedIndirectCount),
    NA_HOOK_ALT("vkCmdDrawIndexedIndirectCountKHR", CmdDrawIndexedIndirectCount), NA_HOOK_ALT("vkCmdDrawIndexedIndirectCountAMD", CmdDrawIndexedIndirectCount),
    NA_HOOK(CmdPipelineBarrier), NA_HOOK(CmdPipelineBarrier2), NA_HOOK_ALT("vkCmdPipelineBarrier2KHR", CmdPipelineBarrier2), NA_HOOK(CmdCopyImage),
    NA_HOOK(CmdCopyImage2), NA_HOOK_ALT("vkCmdCopyImage2KHR", CmdCopyImage2), NA_HOOK(CmdBlitImage), NA_HOOK(CmdBlitImage2),
    NA_HOOK_ALT("vkCmdBlitImage2KHR", CmdBlitImage2), NA_HOOK(CmdResolveImage), NA_HOOK(CmdResolveImage2), NA_HOOK_ALT("vkCmdResolveImage2KHR", CmdResolveImage2),
    NA_HOOK(CmdCopyImageToBuffer), NA_HOOK(CmdCopyImageToBuffer2), NA_HOOK_ALT("vkCmdCopyImageToBuffer2KHR", CmdCopyImageToBuffer2),
    NA_HOOK(CmdClearDepthStencilImage), NA_HOOK(CmdCopyBuffer), NA_HOOK(CmdCopyBuffer2), NA_HOOK_ALT("vkCmdCopyBuffer2KHR", CmdCopyBuffer2),
    NA_HOOK(CmdUpdateBuffer), NA_HOOK(CmdExecuteCommands), NA_HOOK(QueueSubmit), NA_HOOK(QueueSubmit2), NA_HOOK_ALT("vkQueueSubmit2KHR", QueueSubmit2),
    NA_HOOK(QueuePresentKHR), NA_HOOK(DestroySwapchainKHR), NA_HOOK(GetDeviceQueue), NA_HOOK(GetDeviceQueue2),
#ifdef VK_NV_low_latency2
    NA_HOOK(SetLatencySleepModeNV), NA_HOOK(LatencySleepNV),
#endif
};
#undef NA_HOOK
#undef NA_HOOK_ALT

PFN_vkVoidFunction FindDeviceHook(const char* name)
{
    for (const Hook& h : kDeviceHooks)
        if (std::strcmp(h.name, name) == 0) return h.fn;
    return nullptr;
}

} // namespace

NA_VK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL NaVk_GetDeviceProcAddr(VkDevice device, const char* name)
{
    if (!name) return nullptr;
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&NaVk_GetDeviceProcAddr);
    DeviceData* dd = device ? DeviceOf(device) : nullptr;
    if (!dd) return nullptr;
    const PFN_vkVoidFunction next = dd->gdpa(device, name);
    if (!dd->inst || !dd->inst->active || !next) return next; // off: nothing of ours in the way
    if (PFN_vkVoidFunction h = FindDeviceHook(name)) return h;
    return next;
}

NA_VK_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL NaVk_GetInstanceProcAddr(VkInstance instance, const char* name)
{
    if (!name) return nullptr;
    if (std::strcmp(name, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&NaVk_GetInstanceProcAddr);
    if (std::strcmp(name, "vkCreateInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance_h);
    if (std::strcmp(name, "vkDestroyInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&DestroyInstance_h);
    if (std::strcmp(name, "vkCreateDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice_h);
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&NaVk_GetDeviceProcAddr);
    InstanceData* inst = instance ? InstanceOf(instance) : nullptr;
    if (!inst) return nullptr;
#if defined(_WIN32)
    if (inst->active && std::strcmp(name, "vkCreateWin32SurfaceKHR") == 0 && inst->gipa(instance, name))
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateWin32SurfaceKHR_h);
#endif
    if (inst->active)
        if (PFN_vkVoidFunction h = FindDeviceHook(name)) {
            // Device functions asked for through the instance: ours, if the driver has them.
            if (inst->gipa(instance, name)) return h;
        }
    return inst->gipa(instance, name);
}

// vk_layer.h already declares this one (extern "C", no dllexport), so MSVC
// refuses a dllexport redefinition (C2375); export it through the linker instead.
#if defined(_WIN32)
#if defined(_M_IX86)
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion=_vkNegotiateLoaderLayerInterfaceVersion@4")
#else
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion")
#endif
#define NA_VK_NEGOTIATE_EXPORT extern "C"
#else
#define NA_VK_NEGOTIATE_EXPORT NA_VK_EXPORT
#endif
NA_VK_NEGOTIATE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v)
{
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion >= 2) {
        v->pfnGetInstanceProcAddr = &NaVk_GetInstanceProcAddr;
        v->pfnGetDeviceProcAddr = &NaVk_GetDeviceProcAddr;
        v->pfnGetPhysicalDeviceProcAddr = nullptr;
        v->loaderLayerInterfaceVersion = 2;
    }
    return VK_SUCCESS;
}

NA_VK_EXPORT int NeuralAliasVk_GetStats(NaVkStats* out)
{
    if (!out || out->size != sizeof(NaVkStats)) return 0;
    const uint32_t size = out->size;
    std::memset(out, 0, sizeof(*out));
    out->size = size;
    out->dlss_built = na::vk::VkDlss::BuiltWithDlss();
    std::unique_lock<std::shared_mutex> l(g_tables_mu);
    for (auto& kv : g_devices) {
        Host* h = kv.second->host.get();
        if (!h) continue;
        std::lock_guard<std::mutex> l2(h->mu);
        *out = h->stats;
        out->size = size;
        out->samplers_biased = h->stats.samplers_biased;
    }
    out->active = Cfg().enabled;
    std::snprintf(out->log_path, sizeof(out->log_path), "%s", g_log_path_utf8.c_str());
    return 1;
}

NA_VK_EXPORT int NeuralAliasVk_MenuTest(int what, int a, int b, char* text, uint32_t text_size)
{
    return na::vkmenu::Test(what, a, b, text, text_size);
}
