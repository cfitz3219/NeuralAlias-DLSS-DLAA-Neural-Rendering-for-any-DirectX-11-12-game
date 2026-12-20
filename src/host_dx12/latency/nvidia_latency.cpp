#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/latency/policy.hpp"
#include "host_dx12/latency/pcl_stats.hpp"
#include "host_dx12/latency/frame_pacer.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/adapters/tlou1/timing.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include <wrl/client.h>
#include <dxgi.h>
#include <d3d11.h>
#include <nvapi.h>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <intrin.h>
#include "host_dx12/diag/event_log.hpp"
#include <d3d12.h>
#include <deque>
#include <thread>
#include <cstdio>

namespace na::latency {
namespace {
using Query = void* (__cdecl*)(unsigned);
decltype(&NvAPI_D3D_SetSleepMode) set_mode = nullptr;
decltype(&NvAPI_D3D_GetSleepStatus) get_status = nullptr;
decltype(&NvAPI_D3D_GetLatency) get_latency = nullptr;
decltype(&NvAPI_D3D_Sleep) native_sleep = nullptr;
decltype(&NvAPI_D3D_SetLatencyMarker) native_marker = nullptr;
using AsyncMarker11 = NvAPI_Status(__cdecl*)(IUnknown*, NV_ASYNC_FRAME_MARKER_PARAMS*);
AsyncMarker11 async_marker11 = nullptr; // NvAPI_D3D11_SetAsyncFrameMarker (driver 565+), may be absent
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
ULONGLONG last_poll = 0;
uint64_t last_native_frame = 0;
std::atomic<uint64_t> game_calls{0};
std::atomic<bool> external_owner{false};
std::mutex engine_mutex;
Microsoft::WRL::ComPtr<ID3D12Device> engine_device;
EngineFrames engine_frames;
uint64_t engine_sleep_count = 0, engine_marker_count = 0, engine_errors = 0;
uint64_t last_sleep_frame = 0;
int32_t engine_result = -1;
std::atomic<bool> initialized{false};
// Live comparison (frame_pacer.hpp AbTest): while it runs, the arm decides the driver's mode, not the menu.
std::atomic<int> mode_override{-100};
int RequestedMode() { const int o = mode_override.load(std::memory_order_acquire); return o != -100 ? o : settings::Get().reflex_mode.load(); }

// ---- Reflex timed at the game's Present (present_timed.hpp) ----
thread_local unsigned t_present_depth = 0; // only the outermost Present of a thread is the game's frame
std::atomic<bool> present_allowed{true};    // [latency] present_timed, read at start
std::atomic<IUnknown*> present_owner{nullptr}; // identity only: the device timed at Present
std::mutex present_lock;                    // never held during the driver's Sleep
ChainBinding binding;
PresentFrames present_frames;
Microsoft::WRL::ComPtr<IUnknown> present_device;
Microsoft::WRL::ComPtr<IUnknown> present_game11; // DX11 bridge: the game's own D3D11 device behind the presenter
Microsoft::WRL::ComPtr<IUnknown> last_timed;     // the device Reflex was last told about at Present
std::atomic<int> current_arm{-1};               // the live comparison's arm, readable without pacer_lock
uint64_t async_ok = 0, async_errors = 0; int32_t async_last = 0;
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

uint64_t NowUs()
{
    static const int64_t frequency = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart ? f.QuadPart : 1; }();
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart / frequency * 1000000 + now.QuadPart % frequency * 1000000 / frequency);
}

// The device the driver must be told about is the one that owns the swap chain the picture is shown
// with: the game's D3D12 device, NeuralAlias's D3D12 presentation of a DX11 game (the DX11 proxy chain:
// that queue waits on the game's DX11 work, so its frame ends when the game's frame ends), or the
// game's own D3D11 device when its chain was not taken over.
Microsoft::WRL::ComPtr<IUnknown> ResolveDevice(IDXGISwapChain* chain, const char** kind, HWND* window)
{
    *kind = "none";
    DXGI_SWAP_CHAIN_DESC desc{};
    *window = SUCCEEDED(chain->GetDesc(&desc)) ? desc.OutputWindow : nullptr;
    Microsoft::WRL::ComPtr<IUnknown> out;
    Microsoft::WRL::ComPtr<ID3D12Device> d12;
    d12.Attach(na::on12::NativeProxyPresentationDevice(chain));
    if (d12) { *kind = "d3d12_presenting_dx11"; out = d12; return out; }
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
    Microsoft::WRL::ComPtr<ID3D11Device> d11;
    if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&d11))) && d11) { *kind = "d3d11"; out = d11; }
    return out;
}

NvAPI_Status PresentMark(IUnknown* device, uint64_t frame, NV_LATENCY_MARKER_TYPE type)
{
    NV_LATENCY_MARKER_PARAMS p{}; p.version = NV_LATENCY_MARKER_PARAMS_VER;
    p.frameID = frame; p.markerType = type;
    return native_marker(device, &p);
}

// NVIDIA's call for a frame shown somewhere other than the device's own Present (here: the D3D12 presenter).
void AsyncPresentMark(IUnknown* device, uint64_t frame, NV_LATENCY_MARKER_TYPE type);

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
    if (device_identity != dev) { device_identity = dev; applied = -2; last_native_frame = 0; }
    game_params = *params; have_game_params = true;
    const int requested = RequestedMode();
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
    // Never load a game-directory nvapi proxy or alter system-wide profiles.
    HMODULE module = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return;
    auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(module, "nvapi_QueryInterface")));
    if (!query) return;
    auto init = reinterpret_cast<decltype(&NvAPI_Initialize)>(query(0x0150e828));
    if (!init || init() != NVAPI_OK) return;
    auto target = query(0xac1ca9e0);
    get_status = reinterpret_cast<decltype(get_status)>(query(0xaef96ca1));
    get_latency = reinterpret_cast<decltype(get_latency)>(query(0x1a587f9c));
    if (!target || !get_status) return;
    if (!hooking::HookFunction(target, reinterpret_cast<void*>(&SetMode), reinterpret_cast<void**>(&set_mode))) return;
    if (auto sleep_target = query(0x852cd1d2))
        sleep_observed.store(hooking::HookFunction(sleep_target, reinterpret_cast<void*>(&ObserveSleep), reinterpret_cast<void**>(&native_sleep)));
    async_marker11 = reinterpret_cast<AsyncMarker11>(query(0x59c2c510));
    if (auto marker_target = query(0xd9984c05))
        marker_observed.store(hooking::HookFunction(marker_target, reinterpret_cast<void*>(&ObserveMarker), reinterpret_cast<void**>(&native_marker)));
    // The module and hooking session intentionally live until process exit.
    ready.store(true, std::memory_order_release);
}
bool DriverReady() { return ready.load(std::memory_order_acquire) && set_mode && native_sleep && native_marker; }
void SetPresentTimingAllowed(bool allowed) { present_allowed.store(allowed, std::memory_order_release); }
namespace { void UpdateDevice(IUnknown* device, HWND window, bool from_present); }
void Update(IUnknown* device, HWND window) { UpdateDevice(device, window, false); }
namespace {
void UpdateDevice(IUnknown* device, HWND window, bool from_present) {
    if (!settings::EffectsReady() || !device || !ready.load(std::memory_order_acquire)) return;
    // While Reflex is timed at Present, that device is the one the driver is told about; another caller
    // (the presenter on another queue) must not move the mode to a second device every frame.
    if (!from_present) { IUnknown* owner = present_owner.load(std::memory_order_acquire); if (owner && owner != device) return; }
    std::unique_lock<std::mutex> lock(control, std::try_to_lock);
    if (!lock.owns_lock()) return;
    const auto now = GetTickCount64();
    const int requested = RequestedMode();
    const bool new_device = device_identity != device;
    if (new_device) {
        device_identity = device; applied = -2; have_game_params = false; last_poll = 0; last_native_frame = 0;
    }
    Stats s;
    { std::lock_guard<std::mutex> read(stats_lock); s = stats; }
    if (new_device) {
        std::lock_guard<std::mutex> out(stats_lock);
        by_mode = {}; render_samples = {}; gpu_frame_samples = {};
        s.latency_polls = 0; s.latency_result = -1; last_polled_mode = -2;
    }
    s.available = 1;
    if (requested != applied) {
        if (requested < 0 && !have_game_params) applied = requested;
        else {
            NV_SET_SLEEP_MODE_PARAMS p = have_game_params ? game_params : NV_SET_SLEEP_MODE_PARAMS{};
            p.version = NV_SET_SLEEP_MODE_PARAMS_VER;
            p = ModeRequest(p, requested);
            s.set_result = set_mode(device, &p);
            // Retry a failure at the next settings change/device, not every frame.
            applied = requested;
        }
        last_poll = 0;
    }
    if (!last_poll || now - last_poll >= 1000) {
        last_poll = now;
        NV_GET_SLEEP_STATUS_PARAMS p{}; p.version = NV_GET_SLEEP_STATUS_PARAMS_VER;
        s.query_result = get_status(device, &p); s.status_valid = s.query_result == NVAPI_OK;
        s.foreground = window && GetForegroundWindow() == window;
        s.low_latency = s.status_valid && p.bLowLatencyMode;
        s.game_sleep = s.status_valid && p.bUseGameSleep;
        s.fullscreen_vrr = s.status_valid && s.foreground && p.bFsVrr;
        s.vsync_override = s.status_valid && p.bCplVsyncOn;
        s.independent_flip = s.status_valid && p.bFullscreenIFlip;
        s.native_samples = 0; s.native_render_ms = 0;
        if (get_latency) {
            NV_LATENCY_RESULT_PARAMS result{}; result.version = NV_LATENCY_RESULT_PARAMS_VER;
            ++s.latency_polls;
            s.latency_result = get_latency(device, &result);
            if (s.latency_result == NVAPI_OK) {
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
                        if (own_frames) by_mode.Add(completed.Find(r.frameID), ms);
                        else if (attribute) by_mode.Add(mode, ms);
                    }
                }
                last_native_frame = newest;
                if (s.native_samples) s.native_render_ms /= static_cast<float>(s.native_samples);
            }
        }
    }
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

namespace {
void AsyncPresentMark(IUnknown* device, uint64_t frame, NV_LATENCY_MARKER_TYPE type)
{
    NV_ASYNC_FRAME_MARKER_PARAMS p{}; p.version = NV_ASYNC_FRAME_MARKER_PARAMS_VER;
    p.frameID = frame; p.markerType = type; p.presentFrameID = frame;
    const NvAPI_Status r = async_marker11(device, &p);
    std::lock_guard<std::mutex> lock(present_lock);
    if (r == NVAPI_OK) ++async_ok; else { ++async_errors; async_last = r; }
}
} // namespace

// ---- Frame Pacer prototype and the live comparison with Reflex (frame_pacer.hpp) ----
// Only active while [latency] ab_test_seconds is set: the arms take turns and each frame is measured
// the same way, by NeuralAlias's own clock: frame start (after every wait) to the card finishing it.
namespace {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
thread_local uint64_t t_pacer_frame = 0;   // the frame whose Present runs on this thread
thread_local uint64_t t_blocked_us = 0;    // time blocked handing that picture over
thread_local bool t_card_marked = false;   // its card work was marked by the DX11 proxy copy
thread_local IDXGISwapChain* t_pacer_chain = nullptr;
std::atomic<bool> pacer_test_on{false};
// The Frame Pacer as the real low-latency setting: a DX11 game shown through our D3D12 presenter, with the
// menu's low-latency switch on and no Reflex of the game's own. Reflex is then left off on the presenter
// (it cannot see the game's work there; live test 2026-12-19) so only one thing paces the frame.
std::atomic<bool> pacer_allowed{true}, pacer_live{false};
bool PacerOn() { return pacer_test_on.load(std::memory_order_acquire) || pacer_live.load(std::memory_order_acquire); }
struct FrameRecord { uint64_t id = 0, start_us = 0, entry_us = 0, done_us = 0, window = 0; Arm arm = Arm::Off; bool counted = false; };
std::mutex pacer_lock; // never held during a wait
std::array<FrameRecord, 128> records{};
PacerRule rule;
AbTest ab;
uint64_t pacer_last_start = 0, pacer_last_return = 0, resolved_upto = 0, pacer_signature = 0;
float pacer_applied = 0, last_queue = 0;
Microsoft::WRL::ComPtr<ID3D12Fence> own_fence; // DX12 games: signalled on the game's queue after its Present
ID3D12Device* own_fence_device = nullptr;
uint64_t own_fence_value = 0;
struct PendingCard { Microsoft::WRL::ComPtr<ID3D12Fence> fence; uint64_t value = 0, id = 0; };
std::mutex watch_lock;
std::condition_variable watch_cv;
std::deque<PendingCard> watch;
std::atomic<bool> watcher_started{false};
std::atomic<uint64_t> watch_dropped{0}, watch_timeouts{0}, watch_done{0};

// The card clock: one thread waits for each frame's fence in order and stamps the moment it completed.
void CardWatcher()
{
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        PendingCard p;
        {
            std::unique_lock<std::mutex> lock(watch_lock);
            watch_cv.wait(lock, [] { return !watch.empty(); });
            p = std::move(watch.front()); watch.pop_front();
        }
        if (!ev || !p.fence) continue;
        if (p.fence->GetCompletedValue() < p.value) {
            if (FAILED(p.fence->SetEventOnCompletion(p.value, ev)) || WaitForSingleObject(ev, 1000) != WAIT_OBJECT_0) {
                watch_timeouts.fetch_add(1, std::memory_order_relaxed);
                CloseHandle(ev); ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); // a late signal must not end the next wait
                continue;
            }
        }
        const uint64_t now = NowUs();
        std::lock_guard<std::mutex> lock(pacer_lock);
        auto& r = records[p.id % records.size()];
        if (r.id == p.id && !r.done_us) { r.done_us = now; watch_done.fetch_add(1, std::memory_order_relaxed); }
    }
}
void WatchCard(ID3D12Fence* fence, uint64_t value, uint64_t id)
{
    if (!watcher_started.exchange(true)) std::thread(CardWatcher).detach();
    std::lock_guard<std::mutex> lock(watch_lock);
    if (watch.size() >= 64) { watch.pop_front(); watch_dropped.fetch_add(1, std::memory_order_relaxed); }
    PendingCard p; p.fence = fence; p.value = value; p.id = id;
    watch.push_back(std::move(p));
    watch_cv.notify_one();
}
// A wait that ends on time: a high-resolution timer for most of it, then a short spin.
void PreciseWait(float ms)
{
    if (!(ms > 0.05f)) return;
    const uint64_t until = NowUs() + static_cast<uint64_t>(ms * 1000.f);
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
        const uint64_t now = NowUs();
        if (now >= until) return;
        const uint64_t left = until - now;
        if (timer && left > 700) {
            LARGE_INTEGER due{}; due.QuadPart = -static_cast<LONGLONG>((left - 500) * 10);
            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) { WaitForSingleObject(timer, 100); continue; }
        }
        if (!timer && left > 2000) { Sleep(1); continue; }
        YieldProcessor();
    }
}
int ArmMode(Arm a) { return a == Arm::Reflex || a == Arm::ReflexGame ? 1 : 0; }
uint64_t WorkloadSignature()
{
    const auto& st = settings::Get();
    return (uint64_t(st.fg_enabled.load()) << 40) ^ (uint64_t(st.fg_multiplier.load()) << 32) ^ (uint64_t(st.nr_enabled.load()) << 24) ^
           (uint64_t(st.j2_level_shown.load()) << 8) ^ uint64_t(st.j2_upscaler.load());
}
const char* PhaseName(PacerRule::Phase p) { return p == PacerRule::Phase::Probe ? "measuring" : p == PacerRule::Phase::Run ? "waiting" : "resting"; }

// Frame n's Present returned (before the driver's Sleep). Returns the pacer's wait for the next frame
// (0 outside the pacer arm), and the window that just ended, if any.
float PacerFrameEnd(uint64_t frame, uint64_t return_us, uint64_t blocked_us, Arm* ended, ArmStats* ended_stats, bool* switched)
{
    std::lock_guard<std::mutex> lock(pacer_lock);
    *switched = ab.Tick(return_us, ended, ended_stats);
    if (*switched) {
        mode_override.store(ArmMode(ab.arm), std::memory_order_release);
        current_arm.store(static_cast<int>(ab.arm), std::memory_order_release);
        rule.Reset("new arm; measuring with no wait");
    }
    const uint64_t sig = WorkloadSignature();
    if (sig != pacer_signature) { pacer_signature = sig; rule.Reset(); }
    auto& r = records[frame % records.size()];
    PacerInput in;
    if (r.id == frame && r.start_us && r.entry_us >= r.start_us && pacer_last_return && return_us > pacer_last_return) {
        in.game_ms = static_cast<float>(r.entry_us - r.start_us) / 1000.f;
        in.stuck_ms = static_cast<float>(blocked_us) / 1000.f;
        in.interval_ms = static_cast<float>(return_us - pacer_last_return) / 1000.f;
        in.wait_ms = pacer_applied;
    }
    pacer_last_return = return_us;
    // Frames the card has finished, oldest first: queue in front of the card at hand-over, card time
    // when it went straight from one frame to the next, and the delay each arm is judged by.
    bool queued = false;
    if (resolved_upto + records.size() / 2 < frame) resolved_upto = frame - records.size() / 2;
    for (uint64_t id = resolved_upto + 1; id <= frame; ++id) {
        const auto& cur = records[id % records.size()];
        const auto& prev = records[(id - 1) % records.size()];
        if (cur.id != id) { resolved_upto = id; continue; }
        if (!cur.done_us) break;
        resolved_upto = id;
        if (cur.counted && cur.start_us && cur.done_us > cur.start_us) ab.AddDelay(cur.arm, cur.window, static_cast<float>(cur.done_us - cur.start_us) / 1000.f);
        if (prev.id != id - 1 || !prev.done_us) continue;
        last_queue = prev.done_us > cur.entry_us ? static_cast<float>(prev.done_us - cur.entry_us) / 1000.f : 0.f;
        queued = last_queue > 0;
        if (queued && cur.done_us > prev.done_us) in.card_ms = static_cast<float>(cur.done_us - prev.done_us) / 1000.f;
    }
    in.queue_ms = last_queue;
    if (!(in.interval_ms > 0)) return 0;
    if (ab.Counting(return_us)) ab.AddFrame(in, queued);
    const bool live = !ab.Enabled() && pacer_live.load(std::memory_order_acquire);
    if (!live && ab.arm != Arm::Pacer) return 0;
    return rule.Next(in);
}
} // namespace

void ConfigurePacerTest(unsigned seconds)
{
    if (!seconds) return;
    std::lock_guard<std::mutex> lock(pacer_lock);
    ab.window_us = static_cast<uint64_t>((std::max)(seconds, 6u)) * 1000000ull;
    mode_override.store(ArmMode(ab.arm), std::memory_order_release);
    current_arm.store(static_cast<int>(ab.arm), std::memory_order_release);
    pacer_test_on.store(true, std::memory_order_release);
}
void SetPacerAllowed(bool allowed) { pacer_allowed.store(allowed, std::memory_order_release); }
void NoteBlocked(uint64_t us) { if (t_present_depth && t_pacer_frame) t_blocked_us += us; }
void MarkCardWork(ID3D12Fence* fence, uint64_t value)
{
    if (!t_present_depth || !t_pacer_frame || !fence || !PacerOn()) return;
    t_card_marked = true;
    WatchCard(fence, value, t_pacer_frame);
}
int PacerStatusLine(char* out, size_t size)
{
    if (!PacerOn() || !size) return 0;
    std::lock_guard<std::mutex> lock(pacer_lock);
    int n = 0;
    if (!ab.Enabled()) {
        n = snprintf(out, size, "frame_pacer live=1 (low latency on, DX11 game through the D3D12 presenter; Reflex left off there)");
        if (n > 0 && size_t(n) < size)
            n += snprintf(out + n, size - size_t(n), " | rule{phase=%s wait_ms=%.2f scale=%.2f guard_cuts=%llu interval0_ms=%.2f card_ms=%.2f game_ms=%.2f door=%u engaged=%llu rested=%llu not_movable=%llu resets=%llu why=\"%s\"}\r\n",
                          PhaseName(rule.phase), rule.wait, rule.scale, static_cast<unsigned long long>(rule.guard_cuts), rule.interval0, rule.card, rule.game, rule.door_on ? 1u : 0u,
                          static_cast<unsigned long long>(rule.engaged), static_cast<unsigned long long>(rule.rested), static_cast<unsigned long long>(rule.not_movable),
                          static_cast<unsigned long long>(rule.resets), rule.why);
        return n;
    }
    n = snprintf(out, size, "frame_pacer_ab arm=%s window=%llu window_s=%llu", ArmName(ab.arm), static_cast<unsigned long long>(ab.window_id),
                 static_cast<unsigned long long>(ab.window_us / 1000000));
    for (unsigned a = 0; a < static_cast<unsigned>(Arm::Count) && n > 0 && size_t(n) < size; ++a) {
        const auto& t = ab.total[a];
        const auto d = t.delay_recent.Read();
        n += snprintf(out + n, size - size_t(n), " | %s{windows=%llu frames=%llu fps=%.1f delay_ms=%.2f delay_p95=%.2f stuck_ms=%.2f wait_ms=%.2f game_ms=%.2f queued_pct=%.0f}",
                      ArmName(static_cast<Arm>(a)), static_cast<unsigned long long>(t.windows), static_cast<unsigned long long>(t.frames), t.Fps(), t.Delay(), d.p95,
                      t.Mean(t.stuck_ms), t.Mean(t.wait_ms), t.Mean(t.game_ms), t.frames ? 100.0 * double(t.queued_frames) / double(t.frames) : 0.0);
    }
    if (n > 0 && size_t(n) < size) {
        uint64_t ok = 0, bad = 0; int32_t last = 0; bool has11 = false; const char* kind = "none";
        { std::lock_guard<std::mutex> p(present_lock); ok = async_ok; bad = async_errors; last = async_last; has11 = present_game11 != nullptr; kind = present_kind; }
        n += snprintf(out + n, size - size_t(n), " | reflex_game{device=%s bridge=%s async_marker=%s ok=%llu errors=%llu last=%d}", has11 ? "game_d3d11" : "same_as_reflex", kind,
                      async_marker11 ? "yes" : "absent", static_cast<unsigned long long>(ok), static_cast<unsigned long long>(bad), last);
    }
    if (n > 0 && size_t(n) < size)
        n += snprintf(out + n, size - size_t(n), " | rule{phase=%s wait_ms=%.2f scale=%.2f guard_cuts=%llu interval0_ms=%.2f card_ms=%.2f game_ms=%.2f door=%u engaged=%llu rested=%llu not_movable=%llu hitches=%llu resets=%llu why=\"%s\"} card_clock{done=%llu timeouts=%llu dropped=%llu}\r\n",
                      PhaseName(rule.phase), rule.wait, rule.scale, static_cast<unsigned long long>(rule.guard_cuts), rule.interval0, rule.card, rule.game, rule.door_on ? 1u : 0u, static_cast<unsigned long long>(rule.engaged),
                      static_cast<unsigned long long>(rule.rested), static_cast<unsigned long long>(rule.not_movable), static_cast<unsigned long long>(rule.hitches),
                      static_cast<unsigned long long>(rule.resets), rule.why, static_cast<unsigned long long>(watch_done.load()),
                      static_cast<unsigned long long>(watch_timeouts.load()), static_cast<unsigned long long>(watch_dropped.load()));
    return n;
}

PresentToken GamePresentBegin(IDXGISwapChain* chain, UINT flags)
{
    PresentToken token;
    if (t_present_depth++ != 0) return token; // DXGI's or another layer's Present inside the game's: not a new frame
    const uint64_t entry_us = NowUs();
    t_pacer_frame = 0; t_blocked_us = 0; t_card_marked = false; t_pacer_chain = nullptr;
    // Reflex's Present-end sleep is a CPU wait, even if DXGI itself returns immediately.
    if (!chain || (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT)) ||
        !ready.load(std::memory_order_acquire)) return token;
    TimingFacts facts;
    facts.driver = set_mode && native_sleep && native_marker;
    facts.game_calls = external_owner.load(std::memory_order_acquire);
    facts.engine = tlou1::TimingAttached();
    facts.allowed = present_allowed.load(std::memory_order_acquire);
    facts.effects = settings::EffectsReady();
    const char* why = "";
    const Timing timing = ChooseTiming(facts, &why);
    Microsoft::WRL::ComPtr<IUnknown> device;
    HWND window = nullptr;
    uint64_t frame = 0;
    bool resolve = false;
    bool live_changed = false;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        bool rebound = false;
        if (!binding.Accept(reinterpret_cast<uintptr_t>(chain), NowUs(), &rebound)) return token; // another window's chain
        present_timing = timing; present_why = why;
        token.binding_generation = binding.switches;
        if (rebound) { cpu_to_present = {}; completed_modes = {}; sleep_samples = {}; present_frames.Reset(); }
        resolve = rebound || !present_device;
    }
    if (resolve) { // the chain's own calls (our hooks among them) never run under present_lock
        const char* kind = "none";
        HWND found = nullptr;
        auto resolved = ResolveDevice(chain, &kind, &found);
        Microsoft::WRL::ComPtr<ID3D11Device> game11;
        game11.Attach(na::on12::NativeProxyGameDevice(chain));
        std::lock_guard<std::mutex> lock(present_lock);
        if (binding.switches != token.binding_generation) return token;
        present_device = std::move(resolved); present_kind = kind; present_window = found;
        present_game11 = game11;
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
        if (!pacer_test_on.load(std::memory_order_acquire)) {
            // Low latency on a DX11 game through the bridge: the pacer, not Reflex on the presenter.
            const bool live = pacer_allowed.load(std::memory_order_acquire) && present_game11 && settings::Get().reflex_mode.load() >= 1;
            if (live != pacer_live.load(std::memory_order_relaxed)) {
                pacer_live.store(live, std::memory_order_release);
                mode_override.store(live ? 0 : -100, std::memory_order_release);
                live_changed = true; // the rule is reset below, outside present_lock (pacer_lock is taken first elsewhere)
            }
        }
        device = present_device; window = present_window;
        if (present_game11 && current_arm.load(std::memory_order_acquire) == static_cast<int>(Arm::ReflexGame)) device = present_game11;
        present_owner.store(device.Get(), std::memory_order_release);
        const int mode = RequestedMode();
        float ms = 0;
        if (present_frames.CpuTimeToPresent(NowUs(), mode, ms)) {
            cpu_to_present.Add(mode, ms);
            token.frame_mode = mode;
        }
        frame = present_frames.Present();
    }
    if (live_changed) {
        std::lock_guard<std::mutex> pl(pacer_lock);
        rule.Reset(pacer_live.load() ? "low latency switched on; measuring with no wait" : "low latency switched off");
    }
    // Moving Reflex to another device: the one left behind is switched off first, so only one is ever paced.
    if (last_timed && last_timed.Get() != device.Get()) {
        std::lock_guard<std::mutex> lock(control);
        NV_SET_SLEEP_MODE_PARAMS p = have_game_params ? game_params : NV_SET_SLEEP_MODE_PARAMS{};
        p.version = NV_SET_SLEEP_MODE_PARAMS_VER;
        p = ModeRequest(p, 0);
        set_mode(last_timed.Get(), &p);
    }
    last_timed = device;
    UpdateDevice(device.Get(), window, true); // the mode on this device: applied on a device or switch change only
    const bool game11_timed = present_game11 && device.Get() == present_game11.Get();
    if (frame) {
        NvAPI_Status r = PresentMark(device.Get(), frame, RENDERSUBMIT_END);
        if (r == NVAPI_OK) r = PresentMark(device.Get(), frame, PRESENT_START);
        // The picture is really shown by the D3D12 presenter: tell the game's device where that happens.
        if (game11_timed && async_marker11) AsyncPresentMark(device.Get(), frame, OUT_OF_BAND_PRESENT_START);
        if (r != NVAPI_OK) { std::lock_guard<std::mutex> lock(present_lock); ++present_error_count; present_last = r; }
    }
    if (frame && PacerOn()) {
        std::lock_guard<std::mutex> lock(pacer_lock);
        auto& r = records[frame % records.size()];
        r = {}; r.id = frame; r.start_us = pacer_last_start; r.entry_us = entry_us; r.arm = ab.arm; r.window = ab.window_id; r.counted = ab.Counting(entry_us);
        t_pacer_frame = frame; t_pacer_chain = chain;
    }
    token.timed = true; token.frame = frame; token.device = std::move(device);
    return token;
}

void GamePresentEnd(const PresentToken& token)
{
    struct Leave { ~Leave() { if (t_present_depth) --t_present_depth; } } leave;
    if (!token.timed || !token.device) return;
    IUnknown* device = token.device.Get();
    const auto end_result = token.frame ? PresentMark(device, token.frame, PRESENT_END) : NVAPI_OK;
    if (token.frame && async_marker11) {
        bool game11 = false;
        { std::lock_guard<std::mutex> lock(present_lock); game11 = present_game11 && present_game11.Get() == device; }
        if (game11) AsyncPresentMark(device, token.frame, OUT_OF_BAND_PRESENT_END);
    }
    float pacer_wait = 0;
    const bool pacing = token.frame && t_pacer_frame == token.frame && PacerOn();
    if (pacing) {
        const uint64_t return_us = NowUs();
        // A DX12 game: mark the end of its frame's card work on its own queue (a DX11 game's proxy copy did it).
        if (!t_card_marked && t_pacer_chain) {
            Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
            Microsoft::WRL::ComPtr<ID3D12Device> d12;
            if (SUCCEEDED(t_pacer_chain->GetDevice(IID_PPV_ARGS(&queue))) && queue && SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
                if (own_fence_device != d12.Get()) {
                    own_fence.Reset(); own_fence_value = 0; own_fence_device = d12.Get();
                    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&own_fence));
                }
                if (own_fence && SUCCEEDED(queue->Signal(own_fence.Get(), ++own_fence_value))) WatchCard(own_fence.Get(), own_fence_value, token.frame);
            }
        }
        Arm ended = Arm::Off; ArmStats st; bool switched = false;
        pacer_wait = PacerFrameEnd(token.frame, return_us, t_blocked_us, &ended, &st, &switched);
        if (switched && st.frames)
            na::eventlog::Emit("frame_pacer_ab", "window_end arm=%s frames=%llu fps=%.1f delay_ms=%.2f (%llu) stuck_ms=%.2f wait_ms=%.2f game_ms=%.2f queued_pct=%.0f",
                               ArmName(ended), static_cast<unsigned long long>(st.frames), st.Fps(), st.Delay(), static_cast<unsigned long long>(st.delay_frames),
                               st.Mean(st.stuck_ms), st.Mean(st.wait_ms), st.Mean(st.game_ms), 100.0 * double(st.queued_frames) / double(st.frames));
        t_pacer_frame = 0; t_pacer_chain = nullptr;
    }
    // The game's next frame begins now. With Reflex on, the driver holds the game's thread here until the
    // graphics card is about to need that frame, so the frame is made from the newest input instead of
    // waiting in line. With Reflex off the call returns at once (NVIDIA asks for it either way, so the
    // driver keeps measuring and Off can be compared with On).
    const uint64_t before = NowUs();
    const NvAPI_Status result = native_sleep(device);
    const float slept_ms = static_cast<float>(NowUs() - before) / 1000.f;
    // The pacer's wait: after the driver's (which does nothing in the pacer's turn), before the next frame.
    if (pacer_wait > 0) { const uint64_t w0 = NowUs(); PreciseWait(pacer_wait); pacer_wait = static_cast<float>(NowUs() - w0) / 1000.f; }
    const uint64_t wake = NowUs();
    if (pacing) { std::lock_guard<std::mutex> lock(pacer_lock); pacer_last_start = wake; pacer_applied = pacer_wait; }
    uint64_t next = 0;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (token.binding_generation != binding.switches || (present_device.Get() != device && present_game11.Get() != device) || present_timing != Timing::Present) return;
        ++present_sleep_count; present_last = result;
        if (result != NVAPI_OK) ++present_error_count;
        if (end_result != NVAPI_OK) { ++present_error_count; present_last = end_result; }
        else if (token.frame_mode == RequestedMode()) completed_modes.Record(token.frame, token.frame_mode);
        sleep_samples.Add(slept_ms);
        if (!present_frames.open) {
            next = present_frames.Start(wake, RequestedMode());
            ++present_frame_count;
        }
    }
    if (!next) return;
    // NeuralAlias cannot see where the game's simulation ends inside its frame: the whole frame up to its
    // Present is reported as render submission, which is where the driver measures the CPU's part.
    auto marker_result = PresentMark(device, next, SIMULATION_START);
    if (marker_result == NVAPI_OK) marker_result = PresentMark(device, next, SIMULATION_END);
    if (marker_result == NVAPI_OK) marker_result = PresentMark(device, next, RENDERSUBMIT_START);
    if (marker_result != NVAPI_OK) {
        std::lock_guard<std::mutex> lock(present_lock);
        ++present_error_count; present_last = marker_result;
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
