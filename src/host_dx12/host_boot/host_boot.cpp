#include "core/referee_camera_search.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/background/efficiency.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/j2/hud_unblend.hpp"
#include "host_dx12/diag/dred.hpp"
#include "host_dx12/diag/crash_note.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/overlay/usage_sampler.hpp"
#include "host_dx12/host_boot/process_log.hpp"
#include "host_dx12/nr/sl_consumer.hpp"
#include "host_dx12/adapters/tlou1/apply.hpp"
#include "host_dx12/adapters/tsushima/apply.hpp"
#include "host_dx12/adapters/unreal/cvar_probe.hpp"
#include "host_dx12/native_present/fullscreen_gate.hpp"
#include "host_dx12/sl_boundary/sl_boundary.hpp"
#include "host_dx12/adapters/unreal/screen_percentage.hpp"
#include "host_dx12/adapters/mode_control.hpp"
#include "host_dx12/host_boot/host_boot.hpp"
#include "host_dx12/capture/referee_route_a.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/gpu/card_listing.hpp"
#include "host_dx12/host_boot/session.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/native_hud.hpp"
#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/j2/projection_window.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/scale/live_driver.hpp"
#include "host_dx12/scale/native_control.hpp"
#include "host_dx12/scale/auto_scene.hpp"
#include "host_dx12/scale/settings_read_hook.hpp"
#include "host_dx12/native_present/size_probe.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <mutex>

#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/host_boot/game_adapter.h"
#include "host_dx12/ngx_observe/gpu_timing.hpp"
#include "host_dx12/ngx_observe/ngx_observe.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/overlay/na_style.hpp"
#include "host_dx12/overlay/overlay.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/overlay/route_a_panel.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/upscalers/ffx_intercept.hpp"
#include "host_dx12/upscalers/xess_intercept.hpp"
#include "host_dx12/observe/pipelines_ahead.hpp"
#include "host_dx12/observe/producers.hpp"

namespace na::host {
namespace {

std::mutex g_mutex;
Status g_status{};
HMODULE g_self = nullptr;
wchar_t g_ini[MAX_PATH] = {};
// G3-03: with [observe] producers=1, the game's first DXGI factory waits
// (bounded) until the init thread has installed the observation producers, so
// the game's device, heaps and resources are created under observation.
std::atomic<HANDLE> g_install_event{nullptr};  // manual reset; set once install was attempted
bool g_start_after_factory = false;            // set at DLL attachment before the exports are callable
std::once_flag g_factory_start;
std::atomic<DWORD> g_init_thread{0};
std::atomic<uint32_t> g_gate_expired{0};
thread_local unsigned t_internal_factory_depth = 0;
void signal_install_attempted()
{
    if (const HANDLE event = g_install_event.load(std::memory_order_acquire)) SetEvent(event);
}

// Optional worker-side startup diagnostics, including failures before Present.
void boot_log(const char* message)
{
    wchar_t path[MAX_PATH]{};
    wchar_t configured[MAX_PATH]{};
    GetPrivateProfileStringW(L"host", L"startup_log", L"", configured, MAX_PATH, g_ini);
    ProcessLogPath(path, MAX_PATH, configured);
    if (!path[0]) return;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"a") == 0 && file) {
        std::fprintf(file, "pid=%lu %s\n", GetCurrentProcessId(), message);
        std::fclose(file);
    }
}

void set_error(const char* text)
{
    boot_log(text);
    std::lock_guard<std::mutex> lock(g_mutex);
    strncpy_s(g_status.error, text, _TRUNCATE);
}

DWORD WINAPI InitThread(LPVOID)
{
    g_init_thread.store(GetCurrentThreadId());
    InternalFactoryScope internal_graphics;
    struct Release { ~Release() { signal_install_attempted(); } } release; // every exit path
    wchar_t build[41]{};
    GetPrivateProfileStringW(L"host", L"build_commit", L"", build, ARRAYSIZE(build), g_ini);
    if (build[0]) {
        char line[64]{};
        std::snprintf(line, sizeof line, "NeuralAlias build %ls", build);
        boot_log(line);
    }
    boot_log("host init thread entered");
    if (g_start_after_factory) boot_log("host startup requested by DXGI factory creation");
    // Once hooks go in, this module must never unload.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       reinterpret_cast<LPCWSTR>(&InitThread), &pinned);
    {   // Hooking engine: MinHook unless the ini asks for Microsoft Detours (opt-in).
        wchar_t engine[32] = {};
        GetPrivateProfileStringW(L"hooking", L"engine", L"minhook", engine, 32, g_ini);
        if (lstrcmpiW(engine, L"detours") == 0 && !na::hooking::SetEngine(na::hooking::Engine::Detours))
            boot_log("hooking: Detours requested but not available; using MinHook");
    }
    if (!na::hooking::Initialize()) { set_error("hooking core failed to initialise"); return 0; }
    {
        char line[96];
        std::snprintf(line, sizeof line, "hooking: engine %s", na::hooking::EngineName());
        boot_log(line);
    }
    na::settings::SetIniPath(g_ini);
    na::settings::Load();
    // Shared capture storage policy and logging for both DirectX routes.
    na::capture::SetRetention(g_ini, [](const char* line) { na::eventlog::Emit("capture_retention", "%s", line); });
    // The combined package selects the native provider at presentation.
    // Older explicit DX11 packages still install their device hook here.
    na::trace::Start();
    na::on12::Start(g_ini, &boot_log);
    if (!na::gpu::InstallCardListing()) boot_log("card listing: D3D12CreateDevice could not be watched");
    na::host::StartSession();
    // Low Latency Frame Pacing for every DX11 and DX12 game on any graphics card (latency/present_timed.hpp,
    // dx11_pacer.inl). On NVIDIA the driver's low-latency functions are also reached before the game
    // creates its device, so a game's own Reflex calls are seen from its first call (then the game keeps
    // timing it and the switch is passed on). One live menu switch; [latency] present_timed=0 keeps
    // NeuralAlias from timing frames at Present for one game.
    na::latency::SetPresentTimingAllowed(GetPrivateProfileIntW(L"latency", L"present_timed", 1, g_ini) != 0);
    na::latency::Initialize();
    na::latency::SetPacerAllowed(GetPrivateProfileIntW(L"latency", L"frame_pacer", 1, g_ini) != 0);
    na::latency::SetRefreshHoldAllowed(GetPrivateProfileIntW(L"diagnostics", L"fg_refresh_hold", 1, g_ini) != 0);
    boot_log(na::latency::DriverReady() ? "low latency frame pacing: ready; NVIDIA driver reports available (a game's own Reflex keeps timing itself)"
                                        : "low latency frame pacing: ready on this graphics card (no NVIDIA driver: own card clock, no driver reports)");
    bool after_a_crash = false; // known here; settings::SafeStart() only once the game's renderer is up
    // DRED (Windows' own device-removed diagnostics): must be on before the game creates its
    // D3D12 device, which waits for this thread. Report beside the status log.
    {
        wchar_t dir[MAX_PATH];
        lstrcpynW(dir, g_ini, MAX_PATH);
        wchar_t custom[MAX_PATH] = {};
        if (GetPrivateProfileStringW(L"host", L"status_log", L"", custom, MAX_PATH, g_ini) > 0) lstrcpynW(dir, custom, MAX_PATH);
        for (int i = lstrlenW(dir) - 1; i >= 0; --i)
            if (dir[i] == L'\\' || dir[i] == L'/') { dir[i] = 0; break; }
        // Crash notes (diag/crash_note.hpp): a session before this one that did not end normally switches the
        // crash breadcrumbs on for this session, so a second crash is recorded in full for Report a Bug.
        const na::diag::crash_note::Previous previous = na::diag::crash_note::Start(dir, build);
        after_a_crash = previous.unclean;
        if (previous.unclean) {
            boot_log(previous.summary);
            na::eventlog::Emit("crash_guard", "%s", previous.summary);
            na::diag::crash_note::EmitPreviousToLog();
        }
        const bool page_faults = previous.unclean || GetPrivateProfileIntW(L"diagnostics", L"dred", 1, g_ini) != 0;
        const bool breadcrumbs = previous.unclean || GetPrivateProfileIntW(L"diagnostics", L"dred_breadcrumbs", 0, g_ini) == 1;
        boot_log(na::diag::EnableDred(page_faults, breadcrumbs, dir).c_str());
        na::diag::crumbs::SetEnabled(previous.unclean || GetPrivateProfileIntW(L"diagnostics", L"gpu_breadcrumbs", 0, g_ini) == 1);
    }
    const bool trace_startup = GetPrivateProfileIntW(L"diagnostics", L"startup_trace", 0, g_ini) == 1;
    const auto startup_checkpoint = [trace_startup](const char* step) {
        if (trace_startup) boot_log(step);
    };
    // P4-4 slider route (step 1): our menu's mode sets the game's render scale. The read hook
    // must be in before the game reads its settings file, so it goes in first. Opt-in per game
    // ([j2] read_hook=1, with J2 on); never in safe start. Its log beside the status log.
    const bool added_upscaling = na::settings::AddedUpscalingAllowed();
    const bool native_scale_asked = added_upscaling && GetPrivateProfileIntW(L"j2", L"native_scale", 0, g_ini) == 1;
    const bool read_hook_asked = added_upscaling && GetPrivateProfileIntW(L"j2", L"read_hook", 0, g_ini) == 1;
    // Smaller-window upscaling ([present] small_window, on unless set to 0; native_present/small_window.hpp): Quality and Performance tell
    // the game a smaller screen and DLSS upscales its whole frame at Present; a level that fails there goes to the Fold.
    // It runs on the render-small machinery below and is not behind the master switch that holds the older injected
    // upscaling modes off (Cort, 2026-12-20: "turn on upscaling to our new method").
    // A game that runs DLSS itself (Route A) keeps its own levels.
    const bool small_window_asked = !na::settings::SafeStart() && GetPrivateProfileIntW(L"present", L"small_window", 1, g_ini) == 1 &&
                                    GetPrivateProfileIntW(L"route_a", L"enabled", 0, g_ini) != 1;
    const bool render_small_asked = small_window_asked || (added_upscaling && GetPrivateProfileIntW(L"present", L"render_small", 0, g_ini) == 1);
    // Fullscreen gate test (test packages only): does a game in exclusive fullscreen or borderless draw at a
    // smaller size when every size answer agrees on a smaller screen from its first moment, and can it change
    // size live? Its own results file beside the status log. Not with render-small (that has its own screen). First, like the read hook:
    // most games measure the screen once, at start-up.
    // Level window test ([present] level_window_test=1, test packages only): the same start, then the menu's level
    // sets the size the game is told (DLAA full, Quality 0.667, Performance 0.5) with the Fold kept off.
    const bool level_window_test = !render_small_asked && GetPrivateProfileIntW(L"present", L"level_window_test", 0, g_ini) == 1;
    if (level_window_test || (!render_small_asked && GetPrivateProfileIntW(L"present", L"fullscreen_gate", 0, g_ini) == 1)) {
        wchar_t gate_path[MAX_PATH] = {}, custom[MAX_PATH] = {}, num[32] = {};
        lstrcpynW(gate_path, g_ini, MAX_PATH);
        if (GetPrivateProfileStringW(L"host", L"status_log", L"", custom, MAX_PATH, g_ini) > 0) lstrcpynW(gate_path, custom, MAX_PATH);
        for (int i = lstrlenW(gate_path) - 1; i >= 0; --i)
            if (gate_path[i] == L'\\' || gate_path[i] == L'/') { gate_path[i] = 0; break; }
        wchar_t name[64];
        swprintf_s(name, L"\\NeuralAlias-fullscreen-gate-%lu.txt", GetCurrentProcessId());
        if (lstrlenW(gate_path) + lstrlenW(name) < MAX_PATH) lstrcatW(gate_path, name); else gate_path[0] = 0;
        GetPrivateProfileStringW(L"present", L"gate_scale", L"0.667", num, 32, g_ini);
        const double gate_scale = _wtof(num);
        GetPrivateProfileStringW(L"present", L"gate_scale_live", L"0.5", num, 32, g_ini);
        const double gate_live = _wtof(num);
        if (level_window_test) {
            const bool on = na::native_present::gate::StartLevels(gate_path[0] ? gate_path : nullptr);
            na::settings::Get().level_window_test.store(on ? 1u : 0u);
            boot_log(on ? "level window test: on (the menu's level sets the window size the game is told: DLAA full screen, Quality 0.667, Performance 0.5; no block shading)"
                        : "level window test: FAILED to start");
        } else
        boot_log(na::native_present::gate::Start(gate_scale, gate_live, gate_path[0] ? gate_path : nullptr)
                     ? "fullscreen gate test: on (game told a smaller screen from now; exclusive fullscreen kept windowed)"
                     : "fullscreen gate test: FAILED to start");
    } else if ((!render_small_asked || small_window_asked) && !na::settings::SafeStart() &&
               GetPrivateProfileIntW(L"present", L"fullscreen_borderless", small_window_asked ? 1 : 0, g_ini) == 1) {
        // The smaller window needs it: in exclusive fullscreen the screen's mode is the game's, a game follows the size it
        // is told only as a desktop window over the monitor (as in the level window test), so it is on unless set to 0.
        boot_log(na::native_present::gate::EnableBorderless()
                     ? "fullscreen: preserve desktop mode for fullscreen requests, no size or focus test"
                     : "fullscreen: game module unavailable, using native mode");
    }
    if ((native_scale_asked || read_hook_asked) && GetPrivateProfileIntW(L"j2", L"enabled", 0, g_ini) == 1 &&
        !na::settings::SafeStart()) {
        wchar_t scale_log[MAX_PATH];
        lstrcpynW(scale_log, g_ini, MAX_PATH);
        for (int i = lstrlenW(scale_log) - 1; i >= 0; --i)
            if (scale_log[i] == L'\\' || scale_log[i] == L'/') { scale_log[i] = 0; break; }
        wchar_t custom[MAX_PATH] = {};
        if (GetPrivateProfileStringW(L"host", L"status_log", L"", custom, MAX_PATH, g_ini) > 0) {
            lstrcpynW(scale_log, custom, MAX_PATH);
            for (int i = lstrlenW(scale_log) - 1; i >= 0; --i)
                if (scale_log[i] == L'\\' || scale_log[i] == L'/') { scale_log[i] = 0; break; }
        }
        wchar_t name[64];
        swprintf_s(name, L"\\NeuralAlias-scale-%lu.log", GetCurrentProcessId());
        lstrcatW(scale_log, name);
        const int mode = static_cast<int>(na::settings::Get().j2_scale_mode.load());
        if(native_scale_asked){
            const bool ready=na::scale::native::Start(mode,scale_log);
            if(ready)na::j2::EnableNativeScaleBridge(true);
            boot_log(ready?"native scale: engine-owned settings control installed":"native scale: settings relationship unavailable; native DLAA retained");
        }else boot_log(na::scale::StartSliderRoute(mode, scale_log) ? "slider route: settings read hook installed" : "slider route: read hook failed");
    }
    // Pipelines built ahead (observe/pipelines_ahead.hpp), for every DirectX 12 game. Not after a crash.
    if (!after_a_crash && !na::settings::SafeStart() && GetPrivateProfileIntW(L"observe", L"producers", 0, g_ini) == 1 &&
        GetPrivateProfileIntW(L"diagnostics", L"pipelines_ahead", 1, g_ini) != 0)
        na::pipelines::Enable();
    // J2 DLAA reconstructs texture detail over frames: the game's mip-mapped
    // samplers sample one mip sharper (temporal-upscaler rule log2(render/display) - 1
    // = -1 at native). Configure before installing producer hooks, after the
    // previous-session marker is read. Normal DLAA targets the menu's Texture mip
    // bias choice (automatic = total -1); the old [j2] mip_bias key does not override it.
    if (GetPrivateProfileIntW(L"j2", L"enabled", 0, g_ini) == 1 && GetPrivateProfileIntW(L"observe", L"producers", 0, g_ini) == 1) {
        na::observe::SetSamplerMipBias(0.f); // defer the saved effect until renderer recovery is known
        // Live switching: the game's own root signatures and
        // pipelines are left as the game made them; twins carry the mip bias and anisotropic
        // filtering. [j2] mip_bias_live=0 turns it off. The saved choice's twins (and, for
        // render-small, the DLSS modes' automatic levels) are built as the game creates its
        // objects, before activation, so the saved choice works from the first frame it is
        // activated; any other choice is prepared in the background when picked.
        na::observe::SetSamplerMipBiasLiveEnabled(GetPrivateProfileIntW(L"j2", L"mip_bias_live", 1, g_ini) != 0);
        na::observe::SetSamplerMipPrewarm(GetPrivateProfileIntW(L"j2", L"mip_prewarm", 1, g_ini) != 0);
        if (!na::settings::SafeStart()) {
            auto& st = na::settings::Get();
            st.j2_mip_bias_x100.store(na::settings::DlaaMipBiasX100(st));
            const float user = na::settings::DlaaMipBias(st);
            float wanted[5] = {user, user, user, user, user};
            int n = 1;
            if (native_scale_asked || render_small_asked) {
                n=native_scale_asked?5:4;
                for (int m = 1; m < n; ++m) wanted[m] = na::j2::SmallMipBias(user, static_cast<float>(na::scale::FractionForMode(m)));
            }
            na::observe::SetSamplerMipLevelsWanted(wanted, n);
            // Anisotropic filtering is automatic (core/anisotropic_auto.hpp): twins built at
            // creation and new heap samplers follow the shared detector from the first sampler.
            na::observe::SetSamplerAfFollow(1);
        }
    }

    if (GetPrivateProfileIntW(L"overlay", L"enabled", 1, g_ini) == 1) {
        wchar_t wbuf[64] = {};
        GetPrivateProfileStringW(L"overlay", L"scale", L"1.25", wbuf, 64, g_ini);
        na::ui::SetScale(static_cast<float>(_wtof(wbuf)));
        char body[260] = {}, title[260] = {}, ini_a[MAX_PATH];
        WideCharToMultiByte(CP_ACP, 0, g_ini, -1, ini_a, MAX_PATH, nullptr, nullptr);
        GetPrivateProfileStringA("overlay", "font_body", "", body, sizeof(body), ini_a);
        GetPrivateProfileStringA("overlay", "font_title", "", title, sizeof(title), ini_a);
        na::ui::SetFontPaths(body, title);
        // Hidden while it is being built: menu=glass makes Home open the glass menu (overlay/glass).
        wchar_t menu[16] = {};
        GetPrivateProfileStringW(L"overlay", L"menu", GetPrivateProfileIntW(L"route_a", L"enabled", 0, g_ini) == 1 ? L"glass" : L"", menu, 16, g_ini);
        na::overlay::SetGlassMenu(_wcsicmp(menu, L"glass") == 0);
        // frost=0: the glass menu with plain glass and its designed colours (to compare the cost).
        na::overlay::SetLookingGlassAvailable(GetPrivateProfileIntW(L"overlay", L"looking_glass", 1, g_ini) != 0);
        na::overlay::SetGlassFrost(GetPrivateProfileIntW(L"overlay", L"frost", 1, g_ini) != 0);
    }
    // A61: Route A services for a DLSS game WITHOUT Streamline (the game loads
    // nvngx_dlss.dll itself and talks to the driver's NGX core directly). The
    // same steps the sl.interposer proxy takes, in the same order: hook the
    // NGX core before the game reaches it, watch for the core module, wire
    // the runtimes for Neural Rendering and Frame Generation, register the
    // Route A pages, enable the presenter. Off unless [route_a] enabled=1.
    // Read-only: does the NVIDIA driver force texture filtering over the game (and our 16x)?
    startup_checkpoint("startup: read anisotropic profile begin");
    na::fg::preset::ReadAnisoOverride();
    startup_checkpoint("startup: read anisotropic profile end");
    // NOTE: the route for games that already ship DLSS must be
    // explicitly disabled. It stays off unless [route_a] enabled=1; keep the default 0,
    // and no package or installer may write enabled=1.
    bool route_a = GetPrivateProfileIntW(L"route_a", L"enabled", 0, g_ini) == 1;
    bool route_a_started = false;
    if (route_a) {
        startup_checkpoint("startup: configure native DLSS sampler tracking begin");
        na::referee::route_a::Configure(g_ini);
        startup_checkpoint("startup: configure native DLSS sampler tracking end");
        // Driver profile writes are deferred until renderer persistence authority.
        startup_checkpoint("startup: read upscaler profile begin");
        na::fg::preset::ReadUpscalerOverrides(); // read-only: does the NVIDIA app force a DLSS preset?
        startup_checkpoint("startup: read upscaler profile end");
        // Game-facing Streamline boundary: observes the game's tags and its Present
        // into SL's swap-chain proxy (pass-through; consumers decide effects).
        // [sl_boundary] enabled=0 turns it off.
        if (GetPrivateProfileIntW(L"sl_boundary", L"enabled", 1, g_ini) == 1) {
            wchar_t slb_log[MAX_PATH] = {};
            wcsncpy_s(slb_log, na::settings::UserIniPath(), _TRUNCATE);
            if (wchar_t* slash = wcsrchr(slb_log, L'\\')) wcscpy_s(slash + 1, MAX_PATH - static_cast<size_t>(slash + 1 - slb_log), L"sl_boundary.log");
            else slb_log[0] = 0;
            // Keep the menu's presentation/queue observation after a crash too.
            // Safe-start still suppresses NR and saved FG-control requests.
            if(!na::settings::SafeStart())na::nr::slconsumer::Start();
            na::slb::Start(slb_log);
            // Saved request for the game's own frame generation (default: the game's setting).
            // Saved native-FG request is published by the qualified worker.
        }
        // One Apply across all resolution-control methods (learned per game).
        startup_checkpoint("startup: start native resolution control begin");
        na::mode::Start();
        startup_checkpoint("startup: start native resolution control end");
        // A native renderer may need to initialize the driver runtime itself.
        // The same module watcher handles attachment without an eager load.
        if (GetPrivateProfileIntW(L"observe", L"preload_ngx", 1, g_ini) != 0) {
            startup_checkpoint("startup: NGX core setup begin");
            const bool ngx_preloaded = na::ngx::PreloadAndHookNgxCore();
            startup_checkpoint(ngx_preloaded ? "startup: NGX core setup succeeded" : "startup: NGX core setup unavailable");
        } else {
            startup_checkpoint("startup: waiting for the game to load NGX");
        }

        bool sync_hook = GetPrivateProfileIntW(L"observe", L"sync_loader_hook", 0, g_ini) == 1;
        startup_checkpoint("startup: start NGX module watch begin");
        route_a_started = na::ngx::StartModuleWatch(sync_hook);
        startup_checkpoint(route_a_started ? "startup: NGX module watch started" : "startup: NGX module watch unavailable");
        na::nr::Runtime rt;
        if (na::ngx::GetRuntimeEntryPoints(&rt.create_feature, &rt.evaluate_feature, &rt.release_feature,
                                           &rt.allocate_parameters, &rt.destroy_parameters, &rt.get_capability_parameters)) {
            na::nr::SetRuntime(rt);
            na::fg::Runtime fr;
            fr.create_feature = rt.create_feature;
            fr.evaluate_feature = rt.evaluate_feature;
            fr.release_feature = rt.release_feature;
            fr.allocate_parameters = rt.allocate_parameters;
            fr.destroy_parameters = rt.destroy_parameters;
            fr.get_capability_parameters = rt.get_capability_parameters;
            na::fg::SetRuntime(fr);
        }
        na::ngx::SetDetailLogging(GetPrivateProfileIntW(L"observe", L"detail", 0, g_ini) == 1);
        na::gputime::SetEnabled(GetPrivateProfileIntW(L"observe", L"gpu_timing", 1, g_ini) == 1);
        startup_checkpoint("startup: register native DLSS controls begin");
        na::overlay::RegisterRouteAMenu();
        startup_checkpoint("startup: register native DLSS controls end");
        na::present::SetEnabled(GetPrivateProfileIntW(L"present", L"proxy", 1, g_ini) == 1);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_status.route_a_enabled = 1;
            g_status.route_a_started = route_a_started ? 1u : 0u;
            if (!route_a_started) strncpy_s(g_status.error, "NGX module watch failed to start", _TRUNCATE);
        }
    }
    // C7a: FSR 3.1+ (FidelityFX API) interception. Observing is on by default
    // (read-only: records what the game gives FSR); replacing FSR's output with
    // DLSS is opt-in via [fsr] replace=1. Off entirely with [fsr] enabled=0.
    if (GetPrivateProfileIntW(L"fsr", L"enabled", 1, g_ini) == 1) {
        na::ffx::SetMode(added_upscaling && !na::settings::SafeStart() && GetPrivateProfileIntW(L"fsr", L"replace", 0, g_ini) == 1 ? na::ffx::Mode::ReplaceWithDlss
                                                                                  : na::ffx::Mode::Observe);
        na::ffx::StartModuleWatch();
    }
    // C7b: XeSS interception, same policy ([xess] enabled / replace).
    if (GetPrivateProfileIntW(L"xess", L"enabled", 1, g_ini) == 1) {
        na::xess::SetMode(added_upscaling && !na::settings::SafeStart() && GetPrivateProfileIntW(L"xess", L"replace", 0, g_ini) == 1 ? na::xess::Mode::ReplaceWithDlss
                                                                                    : na::xess::Mode::Observe);
        na::xess::StartModuleWatch();
    }
    // Adapter phase 1: menu sections before the overlay starts.
    bool adapter_enabled = GetPrivateProfileIntW(L"adapter", L"enabled", 1, g_ini) == 1;
    bool prepared = adapter_enabled && na_adapter_prepare() != 0;
    boot_log(prepared ? "adapter prepared" : "adapter not prepared");
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.adapter_prepared = prepared ? 1u : 0u;
        strncpy_s(g_status.adapter_name, na_adapter_name(), _TRUNCATE);
    }
    char tag[32];
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        strncpy_s(tag, g_status.tag, _TRUNCATE);
    }
    {
        wchar_t status_path[MAX_PATH];
        lstrcpynW(status_path, g_ini, MAX_PATH);
        for (int i = lstrlenW(status_path) - 1; i >= 0; --i)
            if (status_path[i] == L'\\' || status_path[i] == L'/') { status_path[i] = 0; break; }
        lstrcatW(status_path, L"\\NeuralAliasHost-status.log");
        // The game folder may not be writable (Program Files): [host] status_log overrides.
        wchar_t custom[MAX_PATH] = {};
        if (GetPrivateProfileStringW(L"host", L"status_log", L"", custom, MAX_PATH, g_ini) > 0) lstrcpynW(status_path, custom, MAX_PATH);
        na::overlay::SetStatusLogPath(status_path, build); // A55
        na::overlay::SetMenuDiagnostics(GetPrivateProfileIntW(L"host", L"menu_diagnostics", 0, g_ini) == 1);
    }
    // C8: discovery observation producers (H1/H2). Off by default until a
    // consumer (A5 classifier) runs; [observe] producers=1 turns them on.
    const bool native11 = na::on12::NativeRoute();
    const bool dx12_producers = !native11 && GetPrivateProfileIntW(L"observe", L"producers", route_a ? 1 : 0, g_ini) == 1;
    na::observe::RequestInstall(dx12_producers);
    // Each route supplies scene inputs through its own observer.
    na::j2::SetEnabled(GetPrivateProfileIntW(L"j2", L"enabled", 0, g_ini) == 1 &&
                       (native11 || dx12_producers || na::on12::Automatic()));
    // Gap audit 2026-11-21 item 9: what the Referee's stage recovery established in earlier
    // launches of this game orders this launch's live attempts (never replaces them).
    // [referee] memory=0 switches it off.
    if (GetPrivateProfileIntW(L"referee", L"memory", 1, g_ini) != 0) na::referee::memory::Enable(&na::background::Submit);
    // Gap audit 2026-11-21 item 14: no executable name decides this. The relative
    // scene-camera decoder is offered to every translated DX11 game and accepts a
    // constant block only by its content (block size, scene extent and the
    // redundant pose fields, checked on every read), as native DX11 already does.
    na::j2::EnableRelativeSceneCamera(na::j2::Configured() &&
        GetPrivateProfileIntW(L"dx11on12", L"enabled", 0, g_ini) == 1);
    // P4-4 projection window ([j2] window=1): the no-slider route that windows J1's camera;
    // Layer2 stays off with it (both would change the scene's render size).
    // P4-4 render-small: the game renders its whole
    // frame at render size into the presenter's proxies; J2 upscales it at Present. Needs the
    // presenter and J2; the projection window and Layer2 stay off with it.
    // Scene-resource provision does not virtualize window/display geometry.
    // Retain full-size presentation proxies; J2 receives reduced companions
    // from its physical-input provider and writes back a native-size scene.
    const bool scene_asked = added_upscaling && !native_scale_asked && GetPrivateProfileIntW(L"present", L"scene_resources", 0, g_ini) == 1;
    const bool small_asked = !native_scale_asked && !scene_asked && render_small_asked;
    // Render-small needs the presenter, which Route A normally switches on. A game with
    // [route_a] enabled=0 (Anno) still gets it here; [present] proxy=0 keeps it off.
    // The smaller window also has the presenter when live Frame Generation will switch it on below (packages write
    // [present] proxy=0 and [fg] live=1).
    if ((small_asked || scene_asked) && !route_a && na::j2::Configured() &&
        (GetPrivateProfileIntW(L"present", L"proxy", 1, g_ini) == 1 || (small_window_asked && GetPrivateProfileIntW(L"fg", L"live", 0, g_ini) == 1)))
        na::present::SetEnabled(true);
    const bool render_small = small_asked && na::j2::Configured() && na::present::Enabled();
    if (small_asked && !render_small)
        boot_log(!na::j2::Configured() ? "render-small: requested but OFF ([j2] enabled=1 and [observe] producers=1 needed)"
                                       : "render-small: requested but OFF ([present] proxy=0)");
    na::j2::SetRenderSmall(render_small);
    if (small_window_asked) {
        const char* why_not = render_small ? nullptr : !na::j2::Configured() ? "NeuralAlias's own DLSS is not configured" : "the presenter is off ([present] proxy=0)";
        na::overlay::SetSmallWindowRoute(render_small, !native11, why_not);
        if (why_not) {
            char line[200];
            snprintf(line, sizeof line, "small window: requested but OFF (%s); the Fold carries Quality and Performance", why_not);
            boot_log(line);
        } else boot_log(native11 ? "small window: on (DX11): Quality and Performance tell the game a smaller screen; DLSS upscales at Present; Fold on failure"
                                 : "small window: on (DX12): Quality and Performance tell the game a smaller screen; DLSS upscales at Present; Fold on failure");
    }
    // NeuralAlias's own DLSS file: in a folder of its own beside NeuralAlias (NeuralAlias-DLSS), so a
    // package never replaces a file of the game's, and an old DLSS file a game ships beside its program
    // is not the one used (Crusader Kings III 2026-11-27: 2.4.0.0, which refuses DLAA on every frame).
    if (na::j2::Configured()) {
        wchar_t folder[MAX_PATH] = {}, file[MAX_PATH] = {};
        lstrcpynW(folder, g_ini, MAX_PATH);
        for (int i = lstrlenW(folder) - 1; i >= 0; --i)
            if (folder[i] == L'\\' || folder[i] == L'/') { folder[i] = 0; break; }
        if (lstrlenW(folder) + 40 < MAX_PATH) {
            lstrcatW(folder, L"\\NeuralAlias-DLSS");
            wsprintfW(file, L"%s\\nvngx_dlss.dll", folder);
            if (GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES) {
                na::dlss::SetOwnDlssFolder(folder);
                boot_log("DLSS file: NeuralAlias's own (folder NeuralAlias-DLSS beside NeuralAlias), searched before the game's folder");
            } else {
                boot_log("DLSS file: no NeuralAlias-DLSS folder with nvngx_dlss.dll beside NeuralAlias; the file beside the game's program is used");
            }
        }
    }
    // Route B live Frame Generation ([fg] live=1, 2026-11-26). The presenter serves the swap chain
    // from its creation so Off / x2 switches live with no restart (Off presents inline on the
    // game's thread); NVIDIA's file is read from [fg] search_path (read-only, never copied).
    if (GetPrivateProfileIntW(L"fg", L"live", 0, g_ini) == 1) {
        const char* refused = nullptr;
        if (route_a) refused = "this game runs DLSS itself (Route A)";
        else if (!na::j2::Configured()) refused = "NeuralAlias's own DLSS is not configured ([j2] enabled=1 and [observe] producers=1 needed)";
        else if ((small_asked && !small_window_asked) || scene_asked) refused = "render-small uses the presenter for scaling";
        // Smaller window: Frame Generation runs on top of it, on the full-size picture after the upscale at Present.
        if (refused) {
            char line[200];
            snprintf(line, sizeof line, "live frame generation: requested but OFF (%s)", refused);
            boot_log(line);
        } else {
            wchar_t folder[MAX_PATH] = {};
            GetPrivateProfileStringW(L"fg", L"search_path", L"", folder, MAX_PATH, g_ini);
            na::dlss::SetOwnSearchFolder(folder);
            na::fg::SetRuntimeFolder(folder);
            // Neural Rendering where NeuralAlias adds DLSS: the same NVIDIA runtime makes it, and it needs NVIDIA's
            // own file where that runtime looks (the search folder, NeuralAlias's DLSS folder or beside the game).
            // Without the file the menu does not offer it, and the log says where it was looked for.
            static bool nr_file_found = false;
            {
                wchar_t beside[MAX_PATH] = {};
                GetModuleFileNameW(nullptr, beside, MAX_PATH);
                if (wchar_t* slash = wcsrchr(beside, L'\\')) *slash = 0;
                const wchar_t* places[] = {folder, na::dlss::OwnDlssFolder(), beside};
                for (const wchar_t* place : places) {
                    if (!place || !place[0]) continue;
                    wchar_t file[MAX_PATH] = {};
                    swprintf_s(file, L"%s\\nvngx_dlssnr.dll", place);
                    if (GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES) { nr_file_found = true; break; }
                }
                boot_log(nr_file_found ? "neural rendering: NVIDIA's file nvngx_dlssnr.dll found; offered in the menu once the DLSS connection is made"
                                       : "neural rendering: NOT offered in the menu (nvngx_dlssnr.dll is not in [fg] search_path, NeuralAlias-DLSS or beside the game)");
            }
            na::dlss::SetOwnAttachedListener([](const na::dlss::Api& api) {
                if (nr_file_found) {
                    na::nr::Runtime nr;
                    nr.create_feature = api.create_feature;
                    nr.evaluate_feature = api.evaluate_feature;
                    nr.release_feature = api.release_feature;
                    nr.allocate_parameters = api.allocate_parameters;
                    nr.destroy_parameters = api.destroy_parameters;
                    nr.get_capability_parameters = api.get_capability_parameters;
                    na::nr::SetRuntime(nr);
                }
                na::fg::Runtime fr;
                fr.create_feature = api.create_feature;
                fr.evaluate_feature = api.evaluate_feature;
                fr.release_feature = api.release_feature;
                fr.allocate_parameters = api.allocate_parameters;
                fr.destroy_parameters = api.destroy_parameters;
                fr.get_capability_parameters = api.get_capability_parameters;
                na::fg::SetRuntime(fr);
            });
            wchar_t exe[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            const wchar_t* base = wcsrchr(exe, L'\\');
            base = base ? base + 1 : exe;
            wchar_t key[64] = {};
            wcsncpy_s(key, base, _TRUNCATE);
            if (wchar_t* dot = wcsrchr(key, L'.')) *dot = 0;
            na::settings::BindFrameGenerationToGame(key);
            na::present::SetEnabled(true);
            na::present::SetLiveFrameGeneration(true);
            // One presenter for both APIs: the HUD-free picture comes from the DX12 scene path (left in
            // RENDER_TARGET by the game's recording) or, on a DX11 proxy chain, from native11/hud_free
            // (a shared image, COMMON at rest).
            na::present::SetHudFreeProvider([](const char** why, D3D12_RESOURCE_STATES* state) -> ID3D12Resource* {
                if (na::on12::NativeRoute()) { if (state) *state = D3D12_RESOURCE_STATE_COMMON; return na::native11::hud_free::EffectsPicture(why); }
                if (state) *state = D3D12_RESOURCE_STATE_RENDER_TARGET;
                return na::j2::LiveHudFree(why);
            });
            na::present::SetHudCoverJudge([](uint64_t interface_px, uint64_t total_px, uint32_t frames) -> uint32_t {
                return na::on12::NativeRoute() ? na::native11::hud_free::JudgeCover(interface_px, total_px, frames)
                                               : na::j2::LiveHudJudgeCover(interface_px, total_px, frames);
            });
            na::j2::SetLiveFrameGeneration(true);
            char line[400], folder8[MAX_PATH] = {};
            WideCharToMultiByte(CP_UTF8, 0, folder, -1, folder8, sizeof folder8, nullptr, nullptr);
            snprintf(line, sizeof line, "live frame generation: ON (presenter from swap-chain creation; choice remembered for this game: %s; NVIDIA file folder: %s)",
                     na::settings::Get().fg_enabled.load() ? "x2" : "Off", folder8[0] ? folder8 : "(none given)");
            boot_log(line);
        }
    }
    na::capture::j2::SetFlatMapLightingTest(GetPrivateProfileIntW(L"diagnostics", L"flat_map_lighting_test", 0, g_ini) == 1);
    na::j2::compute_flow::SetKeepBindings(GetPrivateProfileIntW(L"diagnostics", L"keep_motion_bindings", 1, g_ini) != 0);
    na::native11::SetGpuFrameSplit(GetPrivateProfileIntW(L"diagnostics", L"dx11_gpu_frame_split", 1, g_ini) != 0);
    na::native11::SetQuickDrawRecords(GetPrivateProfileIntW(L"diagnostics", L"dx11_quick_draw_records", 1, g_ini) != 0);
    na::native11::SetProxyPresentClock(GetPrivateProfileIntW(L"diagnostics", L"dx11_proxy_present_clock", 1, g_ini) != 0);
    na::native11::SetLeanRecords(GetPrivateProfileIntW(L"diagnostics", L"dx11_lean_records", 1, g_ini) != 0);
    na::native11::SetLeanDrawEvents(GetPrivateProfileIntW(L"diagnostics", L"dx11_lean_draw_events", 1, g_ini) != 0);
    na::native11::SetRestWhileOff(GetPrivateProfileIntW(L"diagnostics", L"dx11_rest_while_off", 1, g_ini) != 0);
    const bool screen_pass_still = GetPrivateProfileIntW(L"diagnostics", L"screen_pass_still", 1, g_ini) != 0;
    na::native11::SetScreenPassStill(screen_pass_still);
    na::observe::SetScreenPassStill(screen_pass_still);
    na::native11::SetDrawRuns(GetPrivateProfileIntW(L"diagnostics", L"dx11_draw_runs", 1, g_ini) != 0);
    na::observe::SetDrawRuns(GetPrivateProfileIntW(L"diagnostics", L"dx12_draw_runs", 1, g_ini) != 0);
    na::referee::g_camera_search.enabled.store(GetPrivateProfileIntW(L"diagnostics", L"camera_endless_stop", 1, g_ini) != 0);
    na::native11::SetReplayNote(GetPrivateProfileIntW(L"diagnostics", L"dx11_replay_note", 1, g_ini) != 0);
    na::native11::SetCameraNarrow(GetPrivateProfileIntW(L"diagnostics", L"dx11_camera_narrow", 1, g_ini) != 0);
    na::native11::SetCameraNarrowRelative(GetPrivateProfileIntW(L"diagnostics", L"dx11_camera_narrow_relative", 1, g_ini) != 0);
    na::native11::SetCameraDeriveStandDown(GetPrivateProfileIntW(L"diagnostics", L"dx11_camera_derive_standdown", 1, g_ini) != 0);
    na::j2::EnableCameraInputDiagnostic(GetPrivateProfileIntW(L"diagnostics", L"camera_inputs", 0, g_ini) == 1);
    {const bool profile=GetPrivateProfileIntW(L"observe",L"profile_hooks",0,g_ini)==1;
     na::observe::SetHookProfiling(profile);
     if(profile||GetPrivateProfileIntW(L"observe",L"usage_log",0,g_ini)==1)na::usage::Start(profile||GetPrivateProfileIntW(L"observe",L"usage_gpu_counters",0,g_ini)==1);} // CPU/GPU usage + busiest threads in the status log; cheap (5 s background sample), so test packages keep it on with profile_hooks=0
    // Read-only size-query probe: which window/monitor/display-mode/DXGI
    // output calls the game uses to learn a size. Changes no answer. [present] size_probe=1.
    if (GetPrivateProfileIntW(L"present", L"size_probe", 0, g_ini) == 1)
        boot_log(na::native_present::InstallSizeProbe() ? "size probe: installed" : "size probe: FAILED to install");
    if (render_small) {
        boot_log(na::native_present::InstallSizeHooks() ? "render-small: size hooks installed" : "render-small: size hooks FAILED");
        // One virtual screen in every window mode: the monitor/display/DXGI-output answers
        // the game uses in borderless and fullscreen are scaled with its client size.
        if (!na::native_present::SizeProbeInstalled())
            boot_log(na::native_present::InstallSizeProbe() ? "render-small: virtual screen hooks installed" : "render-small: virtual screen hooks FAILED");
        // Four finite, GPU-checked methods. Old manual HUD preferences do not
        // choose the renderer or disable DLSS. Exhaustion leaves ordinary DLSS.
        if(GetPrivateProfileIntW(L"present",L"hud_separation",1,g_ini)!=0){
            na::j2::native_hud::Install();
            na::j2::native_hud::SetAutomatic(true);
        }
        na::j2::SetHudMaskEnabled(false); // temporal protection is not verified separation
        boot_log(na::j2::native_hud::Automatic()?"render-small: automatic HUD methods; ordinary DLSS on exhaustion":"render-small: HUD separation disabled by ini; ordinary DLSS unchanged");
        // Ultra Performance is not offered with render-small (the HUD would be drawn at 33%).
        if (na::settings::Get().j2_scale_mode.load() > 3) na::settings::Get().j2_scale_mode.store(3);
        const int small_mode = static_cast<int>(na::settings::Get().j2_scale_mode.load());
        const float small_f = small_mode > 0 && small_mode <= 4 ? static_cast<float>(na::scale::FractionForMode(small_mode)) : 1.f;
        // Comparison mode: DLAA also runs at Present (full-size proxies), not inside the frame.
        const bool present_dlaa = GetPrivateProfileIntW(L"present", L"present_dlaa", 0, g_ini) == 1;
        na::present::SetPresentDlaa(present_dlaa);
        if (present_dlaa) boot_log("render-small: DLAA runs at Present too ([present] present_dlaa=1)");
        // Native start: the game is first told its real size and runs native
        // DLAA; the controller asks for the mode's size once a scene has been seen, and applies the
        // mode only when the game's scene follows. A game that ignores the request never shows a crop.
        na::present::SetRenderScale(1.f, &na::overlay::UpscaleAtPresent, nullptr); // DX12 or DX11 route, by the game's API
        char small_line[128];
        std::snprintf(small_line, sizeof small_line, "render-small: enabled (mode %d, scale %.3f requested after start; native DLAA until the game follows)", small_mode, small_f);
        boot_log(small_line);
    }
    const bool projection_window = added_upscaling && !native_scale_asked && !render_small && !scene_asked && na::j2::Configured() && GetPrivateProfileIntW(L"j2", L"window", 0, g_ini) == 1;
    na::j2::SetProjectionWindow(projection_window);
    na::j2::SetProjectionWindowScissor(GetPrivateProfileIntW(L"j2", L"window_scissor", 1, g_ini) != 0);
    if (projection_window) { na::j2::InstallProjectionWindowScissor(); boot_log("projection window: enabled"); }
    const bool legacy_scene = scene_asked || GetPrivateProfileIntW(L"layer2", L"enabled", 0, g_ini) == 1;
    // Drawing the world small on DX12 (the level route, first choice on every level as on DX11) is part of the
    // levels every added-DLSS game gets; it is not behind the master switch that holds the older injected
    // upscaling modes off. Until 2026-12-02 it was, so no DX12 game ever got it: the Fold carried every level
    // and Balanced stayed greyed out. [scale] world_small=0 keeps it off for one game.
    const bool world_small_dx12 = !legacy_scene && !route_a && GetPrivateProfileIntW(L"scale", L"world_small", 1, g_ini) != 0;
    const bool scene_resources = (added_upscaling || world_small_dx12) && !native11 && !native_scale_asked && !render_small &&
        !projection_window && na::j2::Configured() && (legacy_scene || !route_a);
    if (scene_resources && !legacy_scene) boot_log("world drawn small (DX12): on; the Fold carries a level while the world cannot be drawn small");
    na::scale::ConfigureAutomaticScene(scene_resources, !legacy_scene);
    if(scene_resources && legacy_scene){
        na::present::SetPresentDlaa(false);
        na::present::SetRenderScale(1.f,nullptr,nullptr);
        boot_log("scene-resources: reduced scene companions; native presentation; no virtual window resize or second Present DLAA");
    }
    if (na::j2::Configured()) {
        if (!added_upscaling) boot_log("added upscaling: held off");
        na::overlay::RegisterLiveDlaaMenu();
    }
    na::j2::flow::SetEnabled(na::j2::Configured());
    if(na::settings::SafeStart())na::j2::SetPaused(true);
    na::background::Start(); // two below-normal workers, never hardware_concurrency
    na::observe::SetBackgroundSubmitter(&na::background::Submit); // mip/AF variant compiles share the pool
    // DLSS features made off the frame (a level change): that thread's D3D12 work is ours, never the game's.
    na::dlss::SetBackgroundThreadInit([] { static thread_local na::observe::HostWorkScope own; (void)own; });
    na::dlss::SetOwnSubmit([](ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
        return na::observe::ExecuteHostCommands(queue, count, lists);
    });
    bool started = na::overlay::StartCore(tag, nullptr);
    signal_install_attempted(); // producers were installed (or could not be) inside Start
    boot_log(started ? "core attached" : "core attachment failed");
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.host_started = started ? 1u : 0u;
    }
    if (!started) set_error("core attachment failed; independent observation continues");
    const bool want_menu=GetPrivateProfileIntW(L"overlay",L"enabled",1,g_ini)==1;
    bool menu_started=false;
    if(started && want_menu)for(unsigned attempt=0;attempt<3;++attempt){
        menu_started=na::overlay::StartMenu() || menu_started;
        if(na::overlay::GetStats().input_hooks==8)break;
        if(attempt<2)Sleep(50); // init worker only, not Present
    }
    boot_log(menu_started ? "menu enabled" : "menu unavailable/disabled; core readiness is independent");
    // Engine scans must not delay the first factory/queue capture. Applying a
    // quality setting still requires an explicit user request.
    if(route_a){
        if(GetPrivateProfileIntW(L"unreal",L"probe",1,g_ini)==1)na::unreal::StartCvarProbe();
        na::unreal::ConfigureScreenPercentage(GetPrivateProfileIntW(L"unreal",L"screen_percentage",1,g_ini)==1,
                                             na::settings::SafeStart());
        na::tlou1::InitializeApply();
        na::tsushima::InitializeApply();
    }
    if (route_a) { // A61: the DLSS call log beside the ini, as the sl proxy writes it
        wchar_t log_path[MAX_PATH], configured[MAX_PATH] = {};
        GetPrivateProfileStringW(L"observe", L"log", L"", configured, MAX_PATH, g_ini);
        if (configured[0]) {
            lstrcpynW(log_path, configured, MAX_PATH);
        } else {
            lstrcpynW(log_path, g_ini, MAX_PATH);
            for (int i = lstrlenW(log_path) - 1; i >= 0; --i)
                if (log_path[i] == L'\\' || log_path[i] == L'/') { log_path[i] = 0; break; }
            lstrcatW(log_path, L"\\NeuralAliasHost-observe.log");
        }
        wchar_t process_path[MAX_PATH]{};
        if(ProcessLogPath(process_path,MAX_PATH,log_path))na::ngx::StartLogger(process_path);
    }
    // Adapter phase 2: subscriptions and registry after the host owns Execute/discovery.
    if (prepared && started) {
        bool ok = na_adapter_start() != 0;
        boot_log(ok ? "adapter started" : "adapter start failed");
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.adapter_started = ok ? 1u : 0u;
        if (!ok) strncpy_s(g_status.error, "adapter start failed; host runs without it", _TRUNCATE);
    }
    if(g_gate_expired.load())boot_log("early factory gate expired; objects created before attachment require late queue evidence");
    {std::lock_guard<std::mutex> lock(g_mutex);g_status.init_complete=1;}
    na::host::RunSessionWorker([]{na::host::ActivateSavedRequests(g_ini);});
    return 0;
}

bool StartWorker()
{
    if (na::on12::AutomaticRequested(g_ini) || GetPrivateProfileIntW(L"native11", L"enabled", 0, g_ini) == 1 ||
        ((GetPrivateProfileIntW(L"observe", L"producers", 0, g_ini) == 1 ||
          GetPrivateProfileIntW(L"route_a", L"enabled", 0, g_ini) == 1) &&
         GetPrivateProfileIntW(L"observe", L"early_install", 1, g_ini) == 1))
        g_install_event.store(CreateEventW(nullptr, TRUE, FALSE, nullptr), std::memory_order_release);
    HANDLE thread = CreateThread(nullptr, 0, &InitThread, nullptr, 0, nullptr);
    if (!thread) {
        signal_install_attempted();
        return false;
    }
    CloseHandle(thread);
    return true;
}

} // namespace

void NotifyProcessExit() { na::diag::crash_note::CleanExit(); na::background::RequestStop();na::observe::SetProcessExiting(); }

bool StartFromIni(HMODULE self, const wchar_t* ini_name, const char* default_tag, Bootstrap bootstrap)
{
    g_self = self;
    wchar_t dir[MAX_PATH] = {};
    if (!GetModuleFileNameW(self, dir, MAX_PATH)) return false;
    for (int i = lstrlenW(dir) - 1; i >= 0; --i)
        if (dir[i] == L'\\' || dir[i] == L'/') { dir[i] = 0; break; }
    wsprintfW(g_ini, L"%s\\%s", dir, ini_name);
    if (GetFileAttributesW(g_ini) == INVALID_FILE_ATTRIBUTES) return false;
    if (GetPrivateProfileIntW(L"host", L"enabled", 0, g_ini) != 1) return false;
    // Before any of our threads starts: they ask for the efficiency cores (background/efficiency.hpp) unless this is off.
    na::background::SetEfficiencyCores(GetPrivateProfileIntW(L"diagnostics", L"background_efficiency_cores", 1, g_ini) != 0);
    wchar_t expected_exe[MAX_PATH]{};
    if (GetPrivateProfileStringW(L"host", L"executable", L"", expected_exe, MAX_PATH, g_ini)) {
        wchar_t process_path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, process_path, MAX_PATH);
        if (!length || length >= MAX_PATH) return false;
        const wchar_t* basename = process_path;
        for (const wchar_t* p = process_path; *p; ++p)
            if (*p == L'\\' || *p == L'/') basename = p + 1;
        if (lstrcmpiW(basename, expected_exe) != 0) return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_status.host_enabled = 1;
        char tag_a[32] = {};
        wchar_t tag_w[32] = {};
        GetPrivateProfileStringW(L"host", L"tag", L"", tag_w, 32, g_ini);
        if (tag_w[0]) WideCharToMultiByte(CP_ACP, 0, tag_w, -1, tag_a, 32, nullptr, nullptr);
        strncpy_s(g_status.tag, tag_a[0] ? tag_a : (default_tag ? default_tag : "HOST"), _TRUNCATE);
    }
    // Creating a thread triggers the EXE's TLS callbacks before InitThread itself runs.
    // At process startup those callbacks can use CRT locks that do not exist yet.
    // Protect startup imports even with a legacy installer INI containing an explicit 0.
    // Only a dynamically loaded proxy can opt into the older no-factory bootstrap.
    g_start_after_factory = bootstrap == Bootstrap::StartupImport ||
        (bootstrap == Bootstrap::DynamicLoad && GetPrivateProfileIntW(L"host", L"start_after_factory", 1, g_ini) != 0);
    return g_start_after_factory || StartWorker();
}

bool FactoryStartupDeferred() { return g_start_after_factory; }

void StartAfterFactory()
{
    if (IsInternalGraphicsCall()) return;
    std::call_once(g_factory_start, [] { StartWorker(); });
    WaitForObserveInstall();
}

void WaitForObserveInstall()
{
    const HANDLE event = g_install_event.load(std::memory_order_acquire);
    if (!event || t_internal_factory_depth) return;
    // The init thread's own setup creates factories through this proxy.
    const DWORD init = g_init_thread.load();
    if (init && init == GetCurrentThreadId()) return;
    // Bounded: if the init thread cannot progress (e.g. the caller holds the
    // loader lock), the game continues and early objects stay PREEXISTING.
    const ULONGLONG began = GetTickCount64();
    const bool expired = WaitForSingleObject(event, 3000) == WAIT_TIMEOUT;
    if (expired) g_gate_expired.fetch_add(1);
    if (const ULONGLONG waited = GetTickCount64() - began; expired || waited >= 50)
        na::eventlog::Emit("startup", "the game waited %llu ms for our start%s", static_cast<unsigned long long>(waited), expired ? " and went on without it" : "");
}

InternalFactoryScope::InternalFactoryScope() { ++t_internal_factory_depth; }
InternalFactoryScope::~InternalFactoryScope() { --t_internal_factory_depth; }
bool IsInternalGraphicsCall() { return t_internal_factory_depth != 0; }

Status GetStatus()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto status=g_status;status.early_gate_expired=g_gate_expired.load();return status;
}

} // namespace na::host
