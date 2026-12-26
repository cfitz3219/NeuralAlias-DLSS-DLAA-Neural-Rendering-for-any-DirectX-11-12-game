#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/latency/policy.hpp"
#include "host_dx12/latency/pcl_stats.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/adapters/tlou1/timing.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/overlay/screen_sync.hpp"
#include <wrl/client.h>
#include <dxgi.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <nvapi.h>
#include <mutex>
#include <atomic>
#include <intrin.h>
#include <deque>
#include <condition_variable>
#include "host_dx12/latency/frame_pacer.hpp"

namespace na::latency {
thread_local const void* pending_graphics_source = nullptr;
namespace {
using Query = void* (__cdecl*)(unsigned);
decltype(&NvAPI_D3D_SetSleepMode) set_mode = nullptr;
decltype(&NvAPI_D3D_GetSleepStatus) get_status = nullptr;
decltype(&NvAPI_D3D_GetLatency) get_latency = nullptr;
decltype(&NvAPI_D3D_Sleep) native_sleep = nullptr;
decltype(&NvAPI_D3D_SetLatencyMarker) native_marker = nullptr;
decltype(&NvAPI_D3D12_SetAsyncFrameMarker) async_marker = nullptr;
decltype(&NvAPI_D3D11_SetAsyncFrameMarker) async_marker11 = nullptr;
std::atomic<bool> sleep_observed{false}, marker_observed{false};
std::mutex audit_lock;
NativeAudit audit;
std::atomic<uint64_t> audit_dropped{0};
std::atomic<bool> ready{false};
std::mutex control, stats_lock;
Stats stats;
IUnknown* device_identity = nullptr; // identity only; never dereferenced outside Update/caller
NV_SET_SLEEP_MODE_PARAMS game_params{};
bool have_game_params = false;
int applied = -2;
bool applied_generic = false;
ULONGLONG last_poll = 0;
uint64_t last_native_frame = 0;
std::atomic<uint64_t> game_calls{0};
std::atomic<bool> external_owner{false};
std::atomic<unsigned> driver_refusals{0}; // status calls in a row the driver refused for this game's device
std::mutex engine_mutex;
Microsoft::WRL::ComPtr<ID3D12Device> engine_device;
EngineFrames engine_frames;
uint64_t engine_sleep_count = 0, engine_marker_count = 0, engine_errors = 0;
uint64_t last_sleep_frame = 0;
int32_t engine_result = -1;
std::atomic<bool> initialized{false};

// ---- Reflex timed at the game's Present (present_timed.hpp) ----
thread_local unsigned t_present_depth = 0; // only the outermost Present of a thread is the game's frame
thread_local IDXGISwapChain* t_game_chain = nullptr; // identities for this outer Present only
thread_local ID3D12CommandQueue* t_game_queue = nullptr;
thread_local uint64_t t_observe_frame = 0;
thread_local Submission t_shot{};
thread_local bool t_deferred = false, t_latest = false;
// Publish only after SIMULATION_START. Never send an input callback to an
// older frame or let a late sample cross the render boundary.
std::atomic<uint64_t> input_window{0}, late_window{0};
std::atomic<uint64_t> late_inputs{0};
std::mutex phase_lock;
uint64_t input_other_thread = 0;
struct Presented {
    uint64_t real = 0, generated = 0, real_ok = 0, generated_ok = 0;
    uint64_t async_ok = 0, async_failed = 0, real_id = 0, generated_id = 0;
    unsigned index = 0, generated_this_frame = 0;
} shown;
std::atomic<bool> present_allowed{true};    // [latency] present_timed, read at start
std::atomic<IUnknown*> present_owner{nullptr}; // identity only: the device timed at Present
std::mutex present_lock;                    // never held during the driver's Sleep
ChainBinding binding;
std::atomic<uint64_t> timing_generation{0};
PresentFrames present_frames;
FrameSignals signals;
RenderDeviceCheck render_check;
ProxyBudget proxy_budget;
uint64_t window_calls = 0, window_sleep_us = 0;
bool async_disabled = false;
int last_async_error = 0;
Microsoft::WRL::ComPtr<IUnknown> presentation_fallback;
Microsoft::WRL::ComPtr<ID3D11DeviceContext> game_context;
uint64_t input_samples = 0, render_boundaries = 0, render_misses = 0, device_fallbacks = 0;
const char* fallback_reason = "none"; // literal, guarded by present_lock
Microsoft::WRL::ComPtr<IUnknown> present_device;
HWND present_window = nullptr;
const char* present_kind = "none";
Timing present_timing = Timing::None;
const char* present_why = "Waiting for the game's first picture.";
uint64_t present_frame_count = 0, present_sleep_count = 0, present_error_count = 0;
int32_t present_last = -1;
Samples sleep_samples;
ModeLatency cpu_to_present; // wake from driver Sleep to next outer game Present entry (present_lock)
CompletedModes completed_modes; // protected by present_lock
// Driver reports by switch position (stats_lock).
ModeLatency by_mode;
Samples render_samples, gpu_frame_samples;
int last_polled_mode = -2;

RecentDelay::Settings ReadingSettings(int mode)
{
    const auto& st = settings::Get();
    const bool fg = st.fg_enabled.load() != 0;
    const auto choice = fg ? st.fg_mode.load() : 0u;
    return {mode, fg ? st.fg_multiplier.load() : 0u,
            st.nr_enabled.load(), st.j2_level_shown.load(), st.j2_upscaler.load(), timing_generation.load(),
            choice, choice ? st.fg_target_fps.load() : 0u};
}

uint64_t NowUs()
{
    static const int64_t frequency = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart ? f.QuadPart : 1; }();
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart / frequency * 1000000 + now.QuadPart % frequency * 1000000 / frequency);
}

} // namespace
#include "dx11_pacer.inl"
namespace {
// Use the bound chain's own rendering device. Keep the presentation path available for
// bridged games whose driver only supports Reflex on the device doing the final Present.
Microsoft::WRL::ComPtr<IUnknown> ResolveDevice(IDXGISwapChain* chain, const char** kind, HWND* window,
    Microsoft::WRL::ComPtr<IUnknown>& fallback, Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context)
{
    *kind = "none";
    DXGI_SWAP_CHAIN_DESC desc{};
    *window = SUCCEEDED(chain->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
    Microsoft::WRL::ComPtr<IUnknown> out;
    Microsoft::WRL::ComPtr<ID3D12Device> d12;
    Microsoft::WRL::ComPtr<ID3D11Device> d11;
    d12.Attach(na::on12::NativeProxyPresentationDevice(chain, d11.GetAddressOf()));
    if (d12) {
        // In a native DX11 game the proxy's DX12 device presents a copy. First try the
        // device that renders the game. Never put Sleep and its markers on different devices.
        if (d11) {
            d11->GetImmediateContext(&context);
            if (context && pacer_allowed.load()) {
                *kind = "d3d12_presenting_dx11"; out = d12; return out;
            }
            // The first GetSleepStatus can precede initialization of the mode.
            fallback = d12; *kind = "d3d11_render"; out = d11; return out;
        }
        *kind = "d3d12_presenting_dx11"; out = d12; return out;
    }
    if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
        *kind = "d3d12"; out = d12; return out;
    }
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&queue))) && queue) {
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
            *kind = "d3d12";
            out = d12;
            return out;
        }
    }
    if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&d11))) && d11) {
        d11->GetImmediateContext(&context);
        *kind = "d3d11"; out = d11;
    }
    return out;
}

NvAPI_Status PresentMark(IUnknown* device, uint64_t frame, NV_LATENCY_MARKER_TYPE type)
{
    NV_LATENCY_MARKER_PARAMS p{}; p.version = NV_LATENCY_MARKER_PARAMS_VER;
    p.frameID = frame; p.markerType = type;
    pcl::Mark(static_cast<uint32_t>(type), frame);
    // No NVIDIA driver, or one that does not serve the card this game draws on (a PC with two cards: the driver
    // refused each of thousands of marks, and they cost the game's thread 1 to 3 ms a frame): PC Latency Stats only.
    return native_marker && driver_refusals.load(std::memory_order_relaxed) < 3 ? native_marker(device, &p) : NVAPI_OK;
}

NvAPI_Status BeginRender(IUnknown* device, uint64_t frame)
{
    auto result = PresentMark(device, frame, SIMULATION_END);
    return result == NVAPI_OK ? PresentMark(device, frame, RENDERSUBMIT_START) : result;
}

NativeCall BeginCall(IUnknown* device, void* caller) {
    LARGE_INTEGER qpc{}; QueryPerformanceCounter(&qpc);
    NativeCall c;
    c.device = reinterpret_cast<uintptr_t>(device);
    c.caller = reinterpret_cast<uintptr_t>(caller);
    c.thread = GetCurrentThreadId(); c.begin_qpc = qpc.QuadPart;
    return c;
}
void EndCall(uint32_t kind, NativeCall c, NvAPI_Status result) {
    LARGE_INTEGER qpc{}; QueryPerformanceCounter(&qpc);
    c.end_qpc = qpc.QuadPart; c.result = result;
    std::unique_lock<std::mutex> lock(audit_lock, std::try_to_lock);
    if (lock.owns_lock()) audit.Record(kind, c);
    else audit_dropped.fetch_add(1, std::memory_order_relaxed);
}
NvAPI_Status __cdecl ObserveSleep(IUnknown* device) {
    external_owner.store(true, std::memory_order_release);
    auto c = BeginCall(device, _ReturnAddress());
    const auto result = native_sleep(device);
    EndCall(NativeAudit::Sleep, c, result);
    return result;
}
NvAPI_Status __cdecl ObserveMarker(IUnknown* device, NV_LATENCY_MARKER_PARAMS* p) {
    external_owner.store(true, std::memory_order_release);
    auto c = BeginCall(device, _ReturnAddress());
    uint32_t kind = NativeAudit::Unknown;
    if (p && p->version == NV_LATENCY_MARKER_PARAMS_VER) {
        c.frame = p->frameID;
        const auto type = static_cast<uint32_t>(p->markerType);
        if (type < NativeAudit::Sleep) kind = type;
    }
    const auto result = native_marker(device, p); // identical arguments, exactly once
    EndCall(kind, c, result);
    return result;
}

NvAPI_Status __cdecl SetMode(IUnknown* dev, NV_SET_SLEEP_MODE_PARAMS* params) {
    if (!params || params->version != NV_SET_SLEEP_MODE_PARAMS_VER) return set_mode(dev, params);
    std::lock_guard<std::mutex> lock(control);
    game_calls.fetch_add(1);
    if (device_identity != dev) {
        device_identity = dev; applied = -2; last_native_frame = 0; last_poll = 0;
        ++timing_generation;
    }
    pacer_route.store(false); // game has taken control
    driver_released.store(false);
    game_params = *params; have_game_params = true; applied_generic = false;
    const int requested = settings::Get().reflex_mode.load();
    const bool effects_ready=settings::EffectsReady();
    auto selected = effects_ready?ModeRequest(*params, requested):*params;
    const auto result = set_mode(dev, &selected);
    applied = effects_ready && result == NVAPI_OK ? requested : -2;
    { std::lock_guard<std::mutex> out(stats_lock); stats.set_result = result; }
    return result;
}
}
void Initialize() {
    if (initialized.exchange(true)) return; // the DXGI host and the Streamline proxy may both start it
    // Low Latency Frame Pacing runs on every graphics card: the module is ready with or without the
    // NVIDIA driver. The driver's functions only add its own latency reports and a game's own Reflex.
    struct Ready { ~Ready() { ready.store(true, std::memory_order_release); } } mark_ready;
    // Never load a game-directory nvapi proxy or alter system-wide profiles.
    HMODULE module = NA_LOADED(LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (!module) return;
    auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(module, "nvapi_QueryInterface")));
    if (!query) return;
    auto init = reinterpret_cast<decltype(&NvAPI_Initialize)>(query(0x0150e828));
    if (!init || !NA_CALL_OK("nvapi", init())) return;
    async_marker = reinterpret_cast<decltype(async_marker)>(query(0x13c98f73));
    async_marker11 = reinterpret_cast<decltype(async_marker11)>(query(0x59c2c510));
    auto target = query(0xac1ca9e0);
    get_status = reinterpret_cast<decltype(get_status)>(query(0xaef96ca1));
    get_latency = reinterpret_cast<decltype(get_latency)>(query(0x1a587f9c));
    if (!target || !get_status) return;
    if (!hooking::HookFunction(target, reinterpret_cast<void*>(&SetMode), reinterpret_cast<void**>(&set_mode))) return;
    if (auto sleep_target = query(0x852cd1d2))
        sleep_observed.store(hooking::HookFunction(sleep_target, reinterpret_cast<void*>(&ObserveSleep), reinterpret_cast<void**>(&native_sleep)));
    if (auto marker_target = query(0xd9984c05))
        marker_observed.store(hooking::HookFunction(marker_target, reinterpret_cast<void*>(&ObserveMarker), reinterpret_cast<void**>(&native_marker)));
    // The module and hooking session intentionally live until process exit.
}
bool DriverServes() { return DriverReady() && driver_refusals.load() < 3; }
bool DriverReady() { return ready.load(std::memory_order_acquire) && set_mode && native_sleep && native_marker; }
void SetPresentTimingAllowed(bool allowed) { present_allowed.store(allowed, std::memory_order_release); }
namespace { void UpdateDevice(IUnknown* device, HWND window, bool from_present, bool menu_open); }
void Update(IUnknown* device, HWND window, bool menu_open) { UpdateDevice(device, window, false, menu_open); }
namespace {
void UpdateDevice(IUnknown* device, HWND window, bool from_present, bool menu_open) {
    if (!settings::EffectsReady() || !device || !ready.load(std::memory_order_acquire)) return;
    // Let the outer game Present own the mode and the poll once per frame. A worker or the
    // DX11 bridge must not move the mode to another device or poll on a second thread.
    if (!from_present && present_owner.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lock(control, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (!set_mode || !get_status) {
        // Any other graphics card: no driver mode to set or confirm. The pacer is free to run.
        if (from_present) driver_released.store(UsesFramePacer());
        std::lock_guard<std::mutex> out(stats_lock);
        stats.available = 1;
        return;
    }
    const auto now = GetTickCount64();
    const int requested = SelectedMode();
    // NeuralAlias never turns on the driver's own low-latency mode: Low Latency Frame Pacing is ours,
    // the same on every card. Only a game's own Reflex (have_game_params) gets the switch passed on.
    const int driver_mode = have_game_params ? requested : (requested >= 0 ? 0 : requested);
    const bool new_device = device_identity != device;
    if (new_device) {
        device_identity = device; applied = -2; have_game_params = false; last_poll = 0; last_native_frame = 0;
        ++timing_generation;
    }
    Stats s;
    { std::lock_guard<std::mutex> read(stats_lock); s = stats; }
    if (new_device) {
        std::lock_guard<std::mutex> out(stats_lock);
        by_mode = {}; render_samples = {}; gpu_frame_samples = {};
        s.latency_polls = s.latency_polls_ok = 0; s.latency_result = -1; last_polled_mode = -2;
    }
    const auto current = ReadingSettings(requested);
    if (new_device || !(s.recent.settings == current)) {
        uint64_t last_started = 0;
        if (present_owner.load(std::memory_order_acquire) == device) {
            std::lock_guard<std::mutex> read(present_lock);
            last_started = present_frames.frame;
        }
        s.recent.Restart(current, last_started);
        s.last_gameplay = s.recent; // pending, preserving the matching Off reading
    }
    if (menu_open) s.recent.primed = false; // even when Home opens and closes between polls
    s.available = 1;
    const bool generic = from_present && !have_game_params && !external_owner.load() && !tlou1::TimingAttached();
    if (requested != applied || generic != applied_generic) {
        applied_generic = generic;
        s.overlap_mode = 0;
        s.overlap_result = -1;
        if (from_present) {
            std::lock_guard<std::mutex> reset(present_lock);
            render_check.ResetEvidence();
            window_calls = window_sleep_us = 0;
            sleep_samples = {};
        }
        if (requested < 0 && !have_game_params) applied = requested;
        else {
            NV_SET_SLEEP_MODE_PARAMS p = have_game_params ? game_params : NV_SET_SLEEP_MODE_PARAMS{};
            p.version = NV_SET_SLEEP_MODE_PARAMS_VER;
            p = SubmissionMode(p, driver_mode, generic);
            s.overlap_mode = generic && driver_mode > 0 ? 1u : 0u;
            s.set_result = set_mode(device, &p);
            s.overlap_result = s.overlap_mode ? s.set_result : -1;
            if (s.overlap_mode && s.set_result != NVAPI_OK) {
                p.bUseMinQueueTime = false;
                s.set_result = set_mode(device, &p);
                s.overlap_mode = 0;
            }
            // A foreground status disagreement gets one delayed retry below.
            applied = requested;
        }
        last_poll = 0;
    }
    if (!last_poll || now - last_poll >= 500u) {
        const bool regular_poll = last_poll != 0;
        bool matched = false;
        last_poll = now;
        NV_GET_SLEEP_STATUS_PARAMS p{}; p.version = NV_GET_SLEEP_STATUS_PARAMS_VER;
        s.query_result = get_status(device, &p); s.status_valid = s.query_result == NVAPI_OK;
        if (s.status_valid) driver_refusals.store(0);
        else if (driver_refusals.load() < 3 && driver_refusals.fetch_add(1) == 2)
            na::eventlog::Emit("frame_pacer", "the NVIDIA driver does not answer for this game's graphics card (status %d); frame pacing runs without it", s.query_result);
        s.foreground = window && GetForegroundWindow() == window;
        s.low_latency = s.status_valid && p.bLowLatencyMode;
        s.game_sleep = s.status_valid && p.bUseGameSleep;
        s.sleep_interval_us = s.status_valid ? p.sleepIntervalUs : 0;
        s.fullscreen_vrr = s.status_valid && s.foreground && p.bFsVrr;
        if (from_present) display_now.vrr.store(s.fullscreen_vrr != 0);
        s.vsync_override = s.status_valid && p.bCplVsyncOn;
        s.independent_flip = s.status_valid && p.bFullscreenIFlip;
        s.native_samples = 0; s.native_render_ms = 0;
        s.gpu_active_count = s.driver_present_count = 0;
        s.gpu_active_ms = s.driver_present_ms = 0;
        if (get_latency) {
            NV_LATENCY_RESULT_PARAMS result{}; result.version = NV_LATENCY_RESULT_PARAMS_VER;
            ++s.latency_polls;
            s.latency_result = get_latency(device, &result);
            const bool collect = s.recent.BeginPoll(s.latency_result == NVAPI_OK, s.foreground && !menu_open);
            if (s.latency_result == NVAPI_OK) {
                ++s.latency_polls_ok;
                uint64_t newest = last_native_frame;
                // Frames reported in the first poll after the switch moved may still belong to the old
                // position: they are counted for nothing, so each position's figure is its own.
                const int mode = requested < 0 ? 0 : (std::min)(requested, 2);
                const bool attribute = last_polled_mode == mode;
                last_polled_mode = mode;
                CompletedModes completed;
                const bool own_frames = present_owner.load(std::memory_order_acquire) == device;
                if (own_frames) { std::lock_guard<std::mutex> read(present_lock); completed = completed_modes; }
                std::lock_guard<std::mutex> out(stats_lock);
                for (const auto& r : result.frameReport) {
                    float ms = 0;
                    if (r.frameID > last_native_frame && NativeDuration(r.simStartTime, r.gpuRenderEndTime, ms)) {
                        ++s.native_samples; s.native_render_ms += ms; newest = (std::max)(newest, r.frameID);
                        render_samples.Add(ms);
                        if (r.gpuFrameTimeUs && r.gpuFrameTimeUs < 1000000) gpu_frame_samples.Add(static_cast<float>(r.gpuFrameTimeUs) / 1000.f);
                        const int frame_mode = own_frames ? completed.Find(r.frameID) : (attribute ? mode : -1);
                        if (own_frames && frame_mode >= 0) matched = true;
                        by_mode.Add(frame_mode, ms);
                        if (frame_mode == mode) {
                            if (r.gpuActiveRenderTimeUs && r.gpuActiveRenderTimeUs < 1000000) {
                                ++s.gpu_active_count;
                                s.gpu_active_ms += static_cast<float>(r.gpuActiveRenderTimeUs) / 1000.f;
                            }
                            float blocked = 0;
                            if (NativeDuration(r.presentStartTime, r.presentEndTime, blocked)) {
                                ++s.driver_present_count;
                                s.driver_present_ms += blocked;
                            }
                        }
                        if (collect && (!own_frames || !completed.Menu(r.frameID))) {
                            float input_ms = 0;
                            if (own_frames && r.inputSampleTime >= r.simStartTime && r.inputSampleTime <= r.simEndTime)
                                NativeDuration(r.inputSampleTime, r.gpuRenderEndTime, input_ms);
                            s.recent.Add(r.frameID, frame_mode, ms, input_ms, completed.Generated(r.frameID));
                        }
                    }
                }
                if (s.gpu_active_count) s.gpu_active_ms /= static_cast<float>(s.gpu_active_count);
                if (s.driver_present_count) s.driver_present_ms /= static_cast<float>(s.driver_present_count);
                last_native_frame = newest;
                if (s.native_samples) s.native_render_ms /= static_cast<float>(s.native_samples);
            }
            const bool confirmed = s.foreground && s.set_result == NVAPI_OK && s.status_valid &&
                                   (s.low_latency != 0) == (driver_mode > 0);
            s.recent.FinishPoll(now, confirmed);
            if (s.recent.confirmed && !s.recent.mixed) s.last_gameplay = s.recent;
        }
        if (from_present) {
            const bool ok = s.status_valid && (requested < 0 || (s.set_result == NVAPI_OK &&
                            (s.low_latency != 0) == (driver_mode > 0)));
            bool retry = false;
            {
                std::lock_guard<std::mutex> read(present_lock);
                if (device == present_device.Get()) {
                    const bool pacing = RenderDeviceCheck::Pacing(driver_mode > 0, s.game_sleep != 0,
                        s.sleep_interval_us, window_calls, window_sleep_us);
                    window_calls = window_sleep_us = 0;
                    if (regular_poll) {
                        render_check.Poll(ok, requested >= 0 && s.foreground, requested == 0 || !get_latency || matched || pacing);
                        retry = !ok && render_check.disagreements == 1 && !have_game_params;
                    }
                    if (presentation_fallback && render_check.failed) {
                        fallback_reason = !s.status_valid ? "status_failed" : s.set_result != NVAPI_OK ?
                            "mode_failed" : !ok ? "mode_unconfirmed" : "no_frame_reports";
                    }
                    if (!regular_poll || (!ok && render_check.disagreements <= 3 && s.foreground) || (presentation_fallback && render_check.empty))
                        na::eventlog::Emit("reflex_device", "device=%s mode=%d set=%d status=%d on=%u sleep=%u interval_us=%u pacing=%u foreground=%u matched=%d disagreement=%u empty=%u retry=%d",
                                          present_kind, requested, s.set_result, s.query_result, s.low_latency, s.game_sleep,
                                          s.sleep_interval_us, pacing ? 1u : 0u, s.foreground, matched ? 1 : 0, render_check.disagreements, render_check.empty, retry ? 1 : 0);
                }
            }
            if (retry && !external_owner.load()) {
                NV_SET_SLEEP_MODE_PARAMS retry_mode{};
                retry_mode.version = NV_SET_SLEEP_MODE_PARAMS_VER;
                retry_mode = ModeRequest(retry_mode, driver_mode);
                // A mode the driver did not confirm gets a standard-mode retry.
                s.set_result = set_mode(device, &retry_mode);
                s.overlap_mode = 0;
            }
        }
    }
    if (from_present) driver_released.store(UsesFramePacer() && generic &&
        (!DriverServes() || (s.status_valid && s.set_result == NVAPI_OK && !s.low_latency)));
    s.game_mode_calls = game_calls.load();
    if (tlou1::TimingAttached()) {
        Microsoft::WRL::ComPtr<ID3D12Device> d12; // the engine adapter's games are DX12
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d12)))) {
            std::lock_guard<std::mutex> engine(engine_mutex);
            if (engine_device.Get() != d12.Get()) { engine_device = d12; engine_frames = {}; last_sleep_frame = 0; }
        }
    }
    { std::lock_guard<std::mutex> out(stats_lock); stats = s; }
}
} // namespace
Stats GetStats() {
    Stats s;
    { std::lock_guard<std::mutex> lock(stats_lock); s = stats; }
    // The menu can redraw before the first Present with the new settings.
    const auto current = ReadingSettings(SelectedMode());
    if (!(s.recent.settings == current)) {
        s.recent.Restart(current, 0);
        s.last_gameplay = s.recent;
    }
    { std::lock_guard<std::mutex> lock(audit_lock); s.audit = audit; }
    s.sleep_observer = sleep_observed.load(); s.marker_observer = marker_observed.load();
    s.audit_dropped = audit_dropped.load(std::memory_order_relaxed);
    s.pcl_available = pcl::Available(); s.engine_attached = tlou1::TimingAttached(); s.external_owner = external_owner.load();
    { std::lock_guard<std::mutex> lock(engine_mutex);
      s.engine_available = engine_device && native_sleep && native_marker && !s.external_owner;
      s.engine_sleep = engine_sleep_count; s.engine_markers = engine_marker_count;
      s.engine_complete = engine_frames.complete; s.engine_rejected = engine_frames.rejected;
      s.engine_errors = engine_errors; s.engine_last_result = engine_result; }
    { std::lock_guard<std::mutex> lock(present_lock);
      s.timing = present_timing; s.timing_why = present_why; s.present_device = present_kind;
      s.present_frames = present_frame_count; s.present_sleeps = present_sleep_count; s.present_errors = present_error_count;
      s.present_result = present_last; s.chain_switches = binding.switches;
      s.input_other_thread = input_other_thread; s.late_input_frames = late_inputs.load();
      s.actual_real = shown.real; s.actual_generated = shown.generated;
      s.accepted_real = shown.real_ok; s.accepted_generated = shown.generated_ok;
      s.async_result = last_async_error;
      s.async_marks = shown.async_ok; s.async_errors = shown.async_failed;
      s.last_real_frame = shown.real_id; s.last_generated_frame = shown.generated_id;
      s.last_generated_index = shown.index;
      s.input_samples = input_samples; s.render_boundaries = render_boundaries;
      s.render_misses = render_misses; s.device_fallbacks = device_fallbacks;
      s.fallback_reason = fallback_reason;
      for (int m = 0; m < 3; ++m) {
          s.cpu_to_present_ms[m] = cpu_to_present.Mean(m);
          s.cpu_to_present_frames[m] = cpu_to_present.Frames(m);
      }
      const auto slept = sleep_samples.Read(); s.sleep_ms = slept.mean; s.sleep_p95 = slept.p95; }
    { std::lock_guard<std::mutex> lock(stats_lock);
      s.render_p95 = render_samples.Read().p95; s.gpu_frame_ms = gpu_frame_samples.Read().mean;
      for (int m = 0; m < 3; ++m) { s.mode_ms[static_cast<size_t>(m)] = by_mode.Mean(m); s.mode_frames[static_cast<size_t>(m)] = by_mode.Frames(m); } }
    return s;
}

void NoteGameQueue(IDXGISwapChain* chain, ID3D12CommandQueue* queue)
{
    if (t_present_depth != 1 || t_game_chain != chain) return;
    t_game_queue = queue;
    // Native DX12: the card-done time of this frame, on the queue that presents it, before its Present.
    if (card_source.load() == CardSource::Queue12) StampQueue12(queue);
}

namespace {
void SignalError(NvAPI_Status result)
{
    std::lock_guard<std::mutex> lock(present_lock);
    ++present_error_count;
    present_last = result;
    if (presentation_fallback) { render_check.failed = true; fallback_reason = "marker_failed"; }
}

// A game may poll on a separate input thread. Serialize the two boundary
// markers, but never block an input thread, hold present_lock across NVAPI,
// or let a poll that lost a race attach to the next frame.
void ObservePhase(bool input, uint64_t frame)
{
    if (!frame || external_owner.load() || tlou1::TimingAttached()) return;
    std::unique_lock<std::mutex> phase(phase_lock, std::defer_lock);
    if (input) { if (!phase.try_lock()) return; }
    else phase.lock();
    Microsoft::WRL::ComPtr<IUnknown> device;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (present_timing != Timing::Present || !present_frames.open || !present_device) return;
        if (input ? !signals.Input(frame) : !signals.Render(frame)) return;
        input_window.store(0);
        if (!input && !signals.sampled) late_window.store(frame);
        device = present_device;
    }
    const auto result = input ? PresentMark(device.Get(), frame, INPUT_SAMPLE) : BeginRender(device.Get(), frame);
    if (result != NVAPI_OK) {
        if (!input) SignalError(result);
        else { std::lock_guard<std::mutex> lock(present_lock); ++present_error_count; present_last = result; }
        return;
    }
    if (input) pcl::Sample(frame);
    std::lock_guard<std::mutex> lock(present_lock);
    if (input) {
        ++input_samples;
        if (t_observe_frame != frame) ++input_other_thread;
    } else ++render_boundaries;
}
}

bool InputWindowOpen() { return input_window.load() || late_window.load(); }
void GameInputRead()
{
    if (t_present_depth) return;
    const auto frame = input_window.load();
    if (frame) ObservePhase(true, frame);
    else if (late_window.load() && late_window.exchange(0)) ++late_inputs;
}

void FirstGameSubmission()
{
    if (t_present_depth) return;
    pending_graphics_source = nullptr;
    ObservePhase(false, t_observe_frame);
}

bool DeferProxyWait(IDXGISwapChain* chain)
{
    // Keep Off and On on the same side of the wait for a fair comparison.
    if (t_present_depth != 1 || t_game_chain != chain || external_owner.load()) return false;
    t_deferred = true;
    return true;
}

void ScreenStatistics(HRESULT hr, const DXGI_FRAME_STATISTICS& st)
{
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    const int64_t at = hr == S_OK ? st.SyncQPCTime.QuadPart : 0;
    const uint64_t sync_us = at > 0 && f.QuadPart ? uint64_t(at / f.QuadPart * 1000000 + at % f.QuadPart * 1000000 / f.QuadPart) : 0;
    std::lock_guard lock(screen_lock);
    const auto before = screen_watch.kind;
    screen_watch.Sample(NowUs(), hr == S_OK, st.SyncRefreshCount, st.PresentCount, sync_us, display_now.hz.load(), display_now.max_hz.load());
    if (screen_watch.kind != before)
        na::eventlog::Emit("screen_refresh", "%s: the screen refreshed %.1f times and showed %.1f pictures a second (Windows reports %.0f Hz, maximum %.0f, NVIDIA driver says variable=%d)",
                           screen_watch.Name(), screen_watch.refreshed, screen_watch.shown, screen_watch.hz, screen_watch.top, int(display_now.vrr.load()));
}
namespace {
std::atomic<bool> hold_allowed{true};
std::atomic<uint64_t> hold_interval_us{0}, hold_seen_us{0}, hold_now_us{0};
std::atomic<uint64_t> hold_frames{0}, hold_waits{0}, hold_wait_us{0};
std::atomic<uint32_t> hold_steps{0};
std::atomic<float> hold_ceiling{0.f};
thread_local RefreshHold t_hold;
bool ScreenFollowsGame() {
    std::lock_guard lock(screen_lock);
    return screen_watch.Holds(NowUs(), display_now.vrr.load());
}
// The game's next real frame: not before the screen has room for it (and for its generated pictures).
void HoldForRefresh()
{
    uint64_t interval = hold_interval_us.load(std::memory_order_acquire);
    const uint64_t now = NowUs();
    // No group shown for a quarter second (menu, pause, Frame Generation off, a cut): nothing to hold for.
    if (now - hold_seen_us.load(std::memory_order_acquire) > 250000) interval = 0;
    const bool synced = CanPace() && ScreenSynced();
    const bool plain = !interval && synced && !settings::Get().fg_enabled.load();
    if (synced && !queued_to_presenter && t_game_chain) { // only the thread presenting this frame polls the chain
        thread_local uint64_t read_at = 0;
        if (now - read_at >= 200000) {
            read_at = now;
            DXGI_FRAME_STATISTICS st{};
            const HRESULT hr = t_game_chain->GetFrameStatistics(&st);
            ScreenStatistics(hr, st);
        }
    }
    if (plain && ScreenFollowsGame()) {
        // Frame Generation off, on a variable-refresh screen with V-Sync on: the game itself stays just under
        // the screen's limit, where a finished frame is shown at once instead of queueing for a refresh.
        const float hz = display_now.Limit();
        interval = RefreshHold::IntervalUs(1, hz, true);
        hold_steps.store(1, std::memory_order_relaxed);
        hold_ceiling.store(RefreshHold::CeilingFps(hz, true), std::memory_order_relaxed);
    }
    hold_now_us.store(interval, std::memory_order_relaxed);
    if (!interval || !hold_allowed.load(std::memory_order_acquire)) {
        t_hold = {};
        return;
    }
    const uint64_t until = t_hold.Start(now, interval);
    hold_frames.fetch_add(1, std::memory_order_relaxed);
    if (until <= now + 50) return;
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */, TIMER_ALL_ACCESS);
        ~Timer() { if (h) CloseHandle(h); }
    };
    thread_local Timer timer;
    for (;;) {
        const uint64_t t = NowUs();
        if (t >= until) break;
        const uint64_t left = until - t;
        if (timer.h && left > 550) {
            LARGE_INTEGER due{};
            due.QuadPart = -LONGLONG((left - 300) * 10);
            if (SetWaitableTimerEx(timer.h, &due, 0, nullptr, nullptr, nullptr, 0)) { WaitForSingleObject(timer.h, DWORD(left / 1000 + 2)); continue; }
        }
        if (!timer.h && left > 2000) Sleep(1);
        else YieldProcessor();
    }
    hold_waits.fetch_add(1, std::memory_order_relaxed);
    hold_wait_us.fetch_add(NowUs() - now, std::memory_order_relaxed);
}
} // namespace
void SetRefreshHoldAllowed(bool allowed) { hold_allowed.store(allowed, std::memory_order_release); }
void FrameGenGroupShown(unsigned pictures_per_real_frame, float display_hz)
{
    bool vrr = false;
    if (pictures_per_real_frame) {
        std::lock_guard lock(screen_lock);
        vrr = screen_watch.Holds(NowUs(), display_now.vrr.load());
        display_hz = screen_watch.FixedLimit(display_hz);
    }
    const uint64_t interval = RefreshHold::IntervalUs(pictures_per_real_frame, display_hz, vrr);
    hold_interval_us.store(interval, std::memory_order_release);
    hold_steps.store(pictures_per_real_frame, std::memory_order_relaxed);
    hold_ceiling.store(RefreshHold::CeilingFps(display_hz, vrr), std::memory_order_relaxed);
    if (interval) hold_seen_us.store(NowUs(), std::memory_order_release);
}
int RefreshHoldStatusLine(char* line, size_t size)
{
    const uint64_t interval = hold_now_us.load(), frames = hold_frames.load(), waits = hold_waits.load(), us = hold_wait_us.load();
    if (!frames && !interval) return 0;
    return snprintf(line, size, "fg_refresh_hold allowed=%u x=%u ceiling_fps=%.1f real_interval_ms=%.3f frames=%llu held=%llu mean_hold_ms=%.3f\r\n",
        hold_allowed.load() ? 1u : 0u, hold_steps.load(), hold_ceiling.load(), double(interval) / 1000.0,
        static_cast<unsigned long long>(frames), static_cast<unsigned long long>(waits), waits ? double(us) / 1000.0 / double(waits) : 0.0);
}

// Only a successful handoff to the fixed, tear-free presentation worker
// can replace the bridge's private latency wait. The game still owns any
// waitable object it requested itself. Consume the budget to avoid carryover.
void LatestFrameQueued(IDXGISwapChain* chain)
{
    if (t_present_depth == 1 && t_game_chain == chain && t_deferred) t_latest = true;
}

Submission TakeSubmission(IDXGISwapChain* chain)
{
    if (t_present_depth != 1 || t_game_chain != chain || !t_shot.frame) return {};
    auto shot = t_shot;
    t_shot = {};
    if (external_owner.load() || tlou1::TimingAttached()) return {};
    Microsoft::WRL::ComPtr<IUnknown> device;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (!shot.Current(timing_generation.load()) || !present_device || present_timing != Timing::Present) return {};
        device = present_device;
    }
    // Include the bridge copy and reconstruction/generation submissions in
    // the render phase. Close it before DXGI or before publishing the job.
    const auto status = PresentMark(device.Get(), shot.frame, RENDERSUBMIT_END);
    if (status != NVAPI_OK) SignalError(status); // a report is missing; the frame itself is still paced
    return shot;
}

void MarkPresentation(Submission shot, ID3D12CommandQueue* private_queue, unsigned index, bool end, HRESULT result, bool worker)
{
    if (!shot.Current(timing_generation.load()) || external_owner.load() || tlou1::TimingAttached()) return;
    Microsoft::WRL::ComPtr<IUnknown> device;
    PacerMark(shot, end, result, worker);
    bool queue_mark = false, renderer_mark = false;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (present_timing != Timing::Present || !shot.Current(timing_generation.load()) || !present_device) return;
        device = present_device;
        // Only the DX12 owner may tag its dedicated DX12 queue. Never tag
        // the bridge queue with IDs owned by a DX11 renderer.
        // Use the regular PRESENT pair for the real frame, including
        // on the worker. Only intermediates are out of band.
        queue_mark = index && worker && private_queue && async_marker && !presentation_fallback && !async_disabled;
        renderer_mark = index && worker && presentation_fallback && async_marker11 && !async_disabled;
    }
    const auto type = index ? (end ? OUT_OF_BAND_PRESENT_END : OUT_OF_BAND_PRESENT_START)
                            : (end ? PRESENT_END : PRESENT_START);
    NvAPI_Status status = NVAPI_ERROR;
    if (queue_mark || renderer_mark) {
        NV_ASYNC_FRAME_MARKER_PARAMS p{};
        p.version = NV_ASYNC_FRAME_MARKER_PARAMS_VER;
        p.frameID = shot.frame;
        // SetAsyncFrameMarker already selects the asynchronous path. The
        // driver accepts PRESENT_START/END here on both APIs. The distinct
        // OUT_OF_BAND values are for PCL and the regular marker fallback.
        p.markerType = end ? PRESENT_END : PRESENT_START;
        status = renderer_mark ? async_marker11(device.Get(), &p) : async_marker(private_queue, &p);
        if (status == NVAPI_OK) pcl::Mark(static_cast<uint32_t>(type), shot.frame);
    }
    const auto async_result = status;
    const bool async_ok = status == NVAPI_OK;
    if (!async_ok) status = PresentMark(device.Get(), shot.frame, type);
    std::lock_guard<std::mutex> lock(present_lock);
    if (!shot.Current(timing_generation.load())) return;
    if (queue_mark || renderer_mark) {
        if (async_ok) ++shown.async_ok;
        else { ++shown.async_failed; last_async_error = async_result; async_disabled = true; }
    }
    if (status != NVAPI_OK) {
        ++present_error_count; present_last = status;
        if (!index && presentation_fallback) { render_check.failed = true; fallback_reason = "present_marker_failed"; }
    }
    if (!end) return;
    if (index) {
        if (shown.generated_id != shot.frame) shown.generated_this_frame = 0;
        ++shown.generated; shown.generated_id = shot.frame; shown.index = index;
        if (result == S_OK) { ++shown.generated_ok; ++shown.generated_this_frame; }
    } else {
        ++shown.real; shown.real_id = shot.frame;
        if (result == S_OK) {
            ++shown.real_ok;
            proxy_budget.Presented();
            if (status == NVAPI_OK && shot.mode == SelectedMode())
                completed_modes.Record(shot.frame, shot.mode, shown.generated_id == shot.frame ? shown.generated_this_frame : 0, shot.menu);
        }
        shown.generated_this_frame = 0;
    }
}

PresentToken GamePresentBegin(IDXGISwapChain* chain, UINT flags, bool menu_open)
{
    PresentToken token;
    if (t_present_depth++ != 0) return token; // DXGI's or another layer's Present inside the game's: not a new frame
    queued_to_presenter = false;
    local_frame = direct_begin = 0;
    const uint64_t entry = NowUs();
    t_game_chain = nullptr;
    t_game_queue = nullptr;
    t_shot = {};
    t_deferred = t_latest = false;
    // Reflex's Present-end sleep is a CPU wait, even if DXGI itself returns immediately.
    if (!chain || (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT)) ||
        !ready.load(std::memory_order_acquire)) return token;
    TimingFacts facts;
    facts.driver = set_mode && native_sleep && native_marker; // an NVIDIA driver answered (optional)
    facts.game_calls = external_owner.load(std::memory_order_acquire);
    facts.engine = tlou1::TimingAttached();
    facts.allowed = present_allowed.load(std::memory_order_acquire);
    facts.effects = settings::EffectsReady();
    const char* why = "";
    const Timing timing = ChooseTiming(facts, &why);
    Microsoft::WRL::ComPtr<IUnknown> device;
    HWND window = nullptr;
    uint64_t frame = 0;
    bool resolve = false, close_simulation = false;
    std::unique_lock<std::mutex> phase(phase_lock);
    {
        std::lock_guard<std::mutex> lock(present_lock);
        bool rebound = false;
        if (!binding.Accept(reinterpret_cast<uintptr_t>(chain), NowUs(), &rebound)) return token; // another window's chain
        input_window.store(0);
        late_window.store(0);
        if (rebound || present_timing != timing) {
            ++timing_generation; signals = {}; proxy_budget = {}; async_disabled = false;
        }
        if (rebound || timing != Timing::Present) {
            pacer_route.store(false);
            driver_released.store(false);
        }
        present_timing = timing; present_why = why;
        token.binding_generation = binding.switches;
        if (rebound) { std::lock_guard<std::mutex> watch(screen_lock); screen_watch = {}; }
        if (rebound) { cpu_to_present = {}; completed_modes = {}; sleep_samples = {}; present_frames.Reset(); }
        resolve = timing == Timing::Present && (rebound || !present_device);
        if (rebound && !resolve) {
            present_device.Reset(); presentation_fallback.Reset(); game_context.Reset();
            present_kind = "none";
        }
    }
    phase.unlock();
    if (resolve) { // the chain's own calls (our hooks among them) never run under present_lock
        const char* kind = "none";
        HWND found = nullptr;
        Microsoft::WRL::ComPtr<IUnknown> fallback;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        auto resolved = ResolveDevice(chain, &kind, &found, fallback, context);
        if (resolved) pcl::Initialize();
        const bool can_stamp11 = context && strcmp(kind, "d3d11") == 0 && CanStamp11(resolved.Get());
        std::lock_guard<std::mutex> lock(present_lock);
        if (binding.switches != token.binding_generation) return token;
        present_device = std::move(resolved); present_kind = kind; present_window = found;
        display_now.window.store(found);
        // Low Latency Frame Pacing on every route: the DX11 proxy reads the card from its copy,
        // a native DX12 chain from our fence on the game's queue, a plain DX11 chain from our
        // fence on the game's immediate context (needs ID3D11Device5).
        CardSource source = CardSource::None;
        if (!fallback && context && strcmp(kind, "d3d12_presenting_dx11") == 0) source = CardSource::ProxyCopy;
        else if (strcmp(kind, "d3d12") == 0) source = CardSource::Queue12;
        else if (can_stamp11) source = CardSource::Context11;
        card_source.store(source);
        card_kind_now.store(kind);
        pacer_route.store(pacer_allowed.load() && source != CardSource::None);
        presentation_fallback = std::move(fallback); game_context = std::move(context);
        render_check = {};
        fallback_reason = "none";
        present_frames.Reset();
    }
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (binding.switches != token.binding_generation) return token;
        if (timing != Timing::Present || !present_device) {
            if (timing == Timing::Present && !present_device) {
                present_timing = Timing::None; present_why = "Presentation device unavailable.";
            }
            present_frames.Reset();
            present_owner.store(nullptr, std::memory_order_release);
            return token;
        }
        device = present_device; window = present_window;
        present_owner.store(device.Get(), std::memory_order_release);
        const int mode = SelectedMode();
        float ms = 0;
        if (present_frames.CpuTimeToPresent(NowUs(), mode, ms)) {
            cpu_to_present.Add(mode, ms);
            token.frame_mode = mode;
        }
        frame = present_frames.Present();
        close_simulation = signals.Close();
        if (close_simulation) ++render_misses;
    }
    pending_graphics_source = nullptr;
    t_game_chain = chain;
    UpdateDevice(device.Get(), window, true, menu_open); // the mode on this device: applied on a device or switch change only
    if (frame) {
        NvAPI_Status r = close_simulation ? BeginRender(device.Get(), frame) : NVAPI_OK;
        if (r != NVAPI_OK) SignalError(r); // a report is missing; the frame itself is still paced
        t_shot = {frame, timing_generation.load(), token.frame_mode, menu_open};
    }
    PacerBegin(t_shot, window, entry);
    if (local_frame && card_source.load() == CardSource::Context11) {
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        { std::lock_guard<std::mutex> lock(present_lock); context = game_context; }
        StampContext11(context.Get()); // the game's frame is fully submitted: its Present is next
    }
    token.timed = true; token.frame = frame; token.device = std::move(device);
    return token;
}

void GamePresentEnd(const PresentToken& token)
{
    struct Leave { ~Leave() { if (t_present_depth) --t_present_depth; } } leave;
    if (!token.timed || !token.device || external_owner.load() || tlou1::TimingAttached()) return;
    IUnknown* device = token.device.Get();
    // Actual completion belongs to DXGI. A failed enqueue must not create
    // a phantom Present or a comparable timing sample.
    if (t_shot.frame) (void)TakeSubmission(t_game_chain);
    Microsoft::WRL::ComPtr<IUnknown> replacement;
    HWND window = nullptr;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (token.binding_generation != binding.switches || present_device.Get() != device || present_timing != Timing::Present) return;
        if (presentation_fallback && render_check.failed) {
            ++timing_generation;
            render_check = {};
            proxy_budget = {}; async_disabled = false;
            replacement = std::move(presentation_fallback);
            present_device = replacement; present_kind = "d3d12_presenting_dx11"; window = present_window;
            present_owner.store(replacement.Get(), std::memory_order_release);
            ++device_fallbacks;
            signals = {}; completed_modes = {}; cpu_to_present = {}; sleep_samples = {};
        }
    }
    if (replacement) {
        {
            std::lock_guard<std::mutex> lock(control);
            if (device_identity == device && applied > 0 && !external_owner.load()) {
                NV_SET_SLEEP_MODE_PARAMS p = have_game_params ? game_params : NV_SET_SLEEP_MODE_PARAMS{};
                p.version = NV_SET_SLEEP_MODE_PARAMS_VER;
                if (set_mode) set_mode(device, &p);
            }
        }
        device = replacement.Get();
        UpdateDevice(device, window, true, true); // Device handoff is never a gameplay sample.
    }
    // Let the driver schedule the next frame before input. NVIDIA also
    // requests one Sleep in Off mode, where a driver limiter may still wait.
    const uint64_t before = NowUs();
    // Any other card: there is no driver Sleep; the pacer and the refresh hold below are the whole wait.
    const NvAPI_Status result = native_sleep && driver_refusals.load() < 3 ? native_sleep(device) : NVAPI_OK;
    const uint64_t driver_us = NowUs() - before;
    const float slept_ms = static_cast<float>(driver_us) / 1000.f;
    // Both budgets run against the same queue drain. Any remaining proxy
    // wait finishes before the next simulation and input, outside our locks.
    if (t_deferred) {
        bool due = false;
        {
            std::lock_guard<std::mutex> lock(present_lock);
            due = token.binding_generation == binding.switches && device == present_device.Get() && proxy_budget.Take();
        }
        if (due && !t_latest) na::on12::ConsumeDeferredLatency(t_game_chain);
    }
    // The screen's ceiling first (DX11 and DX12 alike; under fixed Frame Generation low latency on or off);
    // the pacer's own wait then only uses what is left of its budget, so the two never add up.
    HoldForRefresh();
    if (local_frame) PacerWait(token.frame, before);
    local_frame = 0;
    const uint64_t wake = NowUs();
    uint64_t next = 0;
    bool split = false;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (token.binding_generation != binding.switches || present_device.Get() != device || present_timing != Timing::Present) return;
        ++present_sleep_count; present_last = result;
        if (result != NVAPI_OK) {
            ++present_error_count;
            if (presentation_fallback) { render_check.failed = true; fallback_reason = "sleep_failed"; }
        }
        sleep_samples.Add(slept_ms);
        if (result == NVAPI_OK && native_sleep) { ++window_calls; window_sleep_us += driver_us; }
        if (!present_frames.open) {
            next = present_frames.Start(wake, SelectedMode());
            t_observe_frame = next;
            pending_graphics_source = game_context ? static_cast<const void*>(game_context.Get()) : t_game_queue;
            split = signals.Begin(next, pending_graphics_source != nullptr);
            ++present_frame_count;
        }
    }
    if (!next) return;
    // Until this thread demonstrates a matching render boundary retain the Present fallback.
    auto marker_result = PresentMark(device, next, SIMULATION_START);
    if (marker_result == NVAPI_OK && !split) marker_result = BeginRender(device, next);
    if (marker_result != NVAPI_OK) SignalError(marker_result);
    else if (split) {
        std::lock_guard<std::mutex> lock(present_lock);
        if (present_frames.open && present_frames.frame == next && signals.waiting)
            input_window.store(next);
    }
}
void EngineBegin(uint64_t frame) {
    if (!frame || !ready.load(std::memory_order_acquire) || external_owner.load() || !native_sleep || !native_marker) return;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    { std::lock_guard<std::mutex> lock(engine_mutex);
      if (!engine_device || frame <= last_sleep_frame) return;
      last_sleep_frame = frame; device = engine_device; }
    if (!device) return;
    // The driver may wait here. Never hold a lock required by the presentation
    // worker: it must remain able to finish the preceding frame.
    const auto result = native_sleep(device.Get()); // required even with mode Off
    { std::lock_guard<std::mutex> lock(engine_mutex);
      ++engine_sleep_count; engine_result = result; if (result != NVAPI_OK) ++engine_errors; }
    EngineMark(frame, Phase::Simulation);
}
void EngineMark(uint64_t frame, Phase phase) {
    if (!frame || !ready.load(std::memory_order_acquire) || external_owner.load() || !native_marker) return;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    { std::lock_guard<std::mutex> lock(engine_mutex);
      if (!engine_device || !engine_frames.Accept(frame, phase)) return;
      device = engine_device; }
    constexpr NV_LATENCY_MARKER_TYPE types[] = {SIMULATION_START, INPUT_SAMPLE, SIMULATION_END, RENDERSUBMIT_START, RENDERSUBMIT_END, PRESENT_START, PRESENT_END};
    NV_LATENCY_MARKER_PARAMS p{}; p.version = NV_LATENCY_MARKER_PARAMS_VER;
    p.frameID = frame; p.markerType = types[static_cast<unsigned>(phase)];
    pcl::Mark(static_cast<uint32_t>(p.markerType), frame);
    if (phase == Phase::Input && pcl::Sample(frame)) {
        NV_LATENCY_MARKER_PARAMS flash = p; flash.markerType = TRIGGER_FLASH;
        native_marker(device.Get(), &flash);
    }
    const auto result = native_marker(device.Get(), &p);
    { std::lock_guard<std::mutex> lock(engine_mutex);
      ++engine_marker_count; engine_result = result; if (result != NVAPI_OK) ++engine_errors; }
}
void GeneratedPresent(uint64_t frame, bool end) {
    if (!frame || !ready.load(std::memory_order_acquire) || external_owner.load() || !native_marker) return;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    { std::lock_guard<std::mutex> lock(engine_mutex); device = engine_device; }
    if (!device) return;
    NV_LATENCY_MARKER_PARAMS p{}; p.version = NV_LATENCY_MARKER_PARAMS_VER; p.frameID = frame;
    p.markerType = end ? OUT_OF_BAND_PRESENT_END : OUT_OF_BAND_PRESENT_START;
    pcl::Mark(static_cast<uint32_t>(p.markerType), frame);
    const auto result = native_marker(device.Get(), &p);
    { std::lock_guard<std::mutex> lock(engine_mutex); engine_result = result; if (result != NVAPI_OK) ++engine_errors; }
}
}
