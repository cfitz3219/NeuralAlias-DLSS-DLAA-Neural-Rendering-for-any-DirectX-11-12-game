#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/latency/policy.hpp"
#include "host_dx12/latency/pcl_stats.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/adapters/tlou1/timing.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include <wrl/client.h>
#include <dxgi.h>
#include <d3d11.h>
#include <nvapi.h>
#include <mutex>
#include <atomic>
#include <intrin.h>

namespace na::latency {
namespace {
using Query = void* (__cdecl*)(unsigned);
decltype(&NvAPI_D3D_SetSleepMode) set_mode = nullptr;
decltype(&NvAPI_D3D_GetSleepStatus) get_status = nullptr;
decltype(&NvAPI_D3D_GetLatency) get_latency = nullptr;
decltype(&NvAPI_D3D_Sleep) native_sleep = nullptr;
decltype(&NvAPI_D3D_SetLatencyMarker) native_marker = nullptr;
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

// ---- Reflex timed at the game's Present (present_timed.hpp) ----
thread_local unsigned t_present_depth = 0; // only the outermost Present of a thread is the game's frame
std::atomic<bool> present_allowed{true};    // [latency] present_timed, read at start
std::atomic<IUnknown*> present_owner{nullptr}; // identity only: the device timed at Present
std::mutex present_lock;                    // never held during the driver's Sleep
ChainBinding binding;
std::atomic<uint64_t> timing_generation{0};
PresentFrames present_frames;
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
    return {mode, st.fg_enabled.load() ? st.fg_multiplier.load() : 0u,
            st.nr_enabled.load(), st.j2_level_shown.load(), st.j2_upscaler.load(), timing_generation.load()};
}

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
    game_params = *params; have_game_params = true;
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
    const int requested = settings::Get().reflex_mode.load();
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
            const bool collect = s.recent.BeginPoll(s.latency_result == NVAPI_OK);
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
                        by_mode.Add(frame_mode, ms);
                        if (collect) s.recent.Add(r.frameID, frame_mode, ms);
                    }
                }
                last_native_frame = newest;
                if (s.native_samples) s.native_render_ms /= static_cast<float>(s.native_samples);
            }
            s.recent.FinishPoll(now, s.set_result == NVAPI_OK && s.status_valid &&
                                    (s.low_latency != 0) == (requested > 0));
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
    // The menu can redraw before the first Present with the new settings.
    const auto current = ReadingSettings(settings::Get().reflex_mode.load());
    if (!(s.recent.settings == current)) s.recent.Restart(current, 0);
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

PresentToken GamePresentBegin(IDXGISwapChain* chain, UINT flags)
{
    PresentToken token;
    if (t_present_depth++ != 0) return token; // DXGI's or another layer's Present inside the game's: not a new frame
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
    {
        std::lock_guard<std::mutex> lock(present_lock);
        bool rebound = false;
        if (!binding.Accept(reinterpret_cast<uintptr_t>(chain), NowUs(), &rebound)) return token; // another window's chain
        if (rebound || present_timing != timing) ++timing_generation;
        present_timing = timing; present_why = why;
        token.binding_generation = binding.switches;
        if (rebound) { cpu_to_present = {}; completed_modes = {}; sleep_samples = {}; present_frames.Reset(); }
        resolve = rebound || !present_device;
    }
    if (resolve) { // the chain's own calls (our hooks among them) never run under present_lock
        const char* kind = "none";
        HWND found = nullptr;
        auto resolved = ResolveDevice(chain, &kind, &found);
        std::lock_guard<std::mutex> lock(present_lock);
        if (binding.switches != token.binding_generation) return token;
        present_device = std::move(resolved); present_kind = kind; present_window = found;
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
        const int mode = settings::Get().reflex_mode.load();
        float ms = 0;
        if (present_frames.CpuTimeToPresent(NowUs(), mode, ms)) {
            cpu_to_present.Add(mode, ms);
            token.frame_mode = mode;
        }
        frame = present_frames.Present();
    }
    UpdateDevice(device.Get(), window, true); // the mode on this device: applied on a device or switch change only
    if (frame) {
        NvAPI_Status r = PresentMark(device.Get(), frame, RENDERSUBMIT_END);
        if (r == NVAPI_OK) r = PresentMark(device.Get(), frame, PRESENT_START);
        if (r != NVAPI_OK) { std::lock_guard<std::mutex> lock(present_lock); ++present_error_count; present_last = r; }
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
    // The game's next frame begins now. With Reflex on, the driver holds the game's thread here until the
    // graphics card is about to need that frame, so the frame is made from the newest input instead of
    // waiting in line. With Reflex off the call returns at once (NVIDIA asks for it either way, so the
    // driver keeps measuring and Off can be compared with On).
    const uint64_t before = NowUs();
    const NvAPI_Status result = native_sleep(device);
    const uint64_t wake = NowUs();
    const float slept_ms = static_cast<float>(wake - before) / 1000.f;
    uint64_t next = 0;
    {
        std::lock_guard<std::mutex> lock(present_lock);
        if (token.binding_generation != binding.switches || present_device.Get() != device || present_timing != Timing::Present) return;
        ++present_sleep_count; present_last = result;
        if (result != NVAPI_OK) ++present_error_count;
        if (end_result != NVAPI_OK) { ++present_error_count; present_last = end_result; }
        else if (token.frame_mode == settings::Get().reflex_mode.load()) completed_modes.Record(token.frame, token.frame_mode);
        sleep_samples.Add(slept_ms);
        if (!present_frames.open) {
            next = present_frames.Start(wake, settings::Get().reflex_mode.load());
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
