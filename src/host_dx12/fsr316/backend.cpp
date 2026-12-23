#include "host_dx12/fsr316/backend.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/dlss/light_pass.hpp"
#include "api/include/dx12/ffx_api_dx12.h"
#include "upscalers/include/ffx_upscale.h"
#include "framegeneration/include/ffx_framegeneration.h"

#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace na::fsr316 {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
struct Api {
    PfnFfxQuery query{};
    PfnFfxCreateContext create{};
    PfnFfxDestroyContext destroy{};
    PfnFfxConfigure configure{};
    PfnFfxDispatch dispatch{};
};

// AMD's files are looked for beside this module only, even when the game or another plugin ships FSR.
std::wstring beside(const wchar_t* file)
{
    static const int anchor = 0;
    HMODULE host{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &host)) return {};
    wchar_t path[32768];
    const DWORD count = GetModuleFileNameW(host, path, static_cast<DWORD>(std::size(path)));
    if (!count || count >= std::size(path)) return {};
    std::wstring full(path, count);
    const auto end = full.find_last_of(L"\\/");
    if (end == std::wstring::npos) return {};
    full.resize(end + 1);
    full += L"fsr316\\";
    full += file;
    return full;
}

Api load(const wchar_t* file)
{
    const std::wstring full = beside(file);
    if (full.empty()) return {};
    HMODULE module = LoadLibraryExW(full.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return {};
    Api api{};
    // Use a void pointer between FARPROC and the exact AMD function type (/W4).
    auto entry = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(module, name)); };
    api.query = reinterpret_cast<PfnFfxQuery>(entry("ffxQuery"));
    api.create = reinterpret_cast<PfnFfxCreateContext>(entry("ffxCreateContext"));
    api.destroy = reinterpret_cast<PfnFfxDestroyContext>(entry("ffxDestroyContext"));
    api.configure = reinterpret_cast<PfnFfxConfigure>(entry("ffxConfigure"));
    api.dispatch = reinterpret_cast<PfnFfxDispatch>(entry("ffxDispatch"));
    if (!api.query || !api.create || !api.destroy || !api.configure || !api.dispatch) { FreeLibrary(module); return {}; }
    return api; // one process-lifetime reference, including while GPU work retires
}
const Api& sr() { static const Api api = load(L"amd_fidelityfx_upscaler_dx12.dll"); return api; }
const Api& fgapi() { static const Api api = load(L"amd_fidelityfx_framegeneration_dx12.dll"); return api; }

uint64_t find316(const Api& api, ID3D12Device* device, ffxStructType_t type)
{
    if (!api.query || !device) return 0;
    ffxQueryDescGetVersions versions{};
    versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    versions.device = device;
    versions.createDescType = type;
    uint64_t count = 0;
    versions.outputCount = &count;
    std::array<uint64_t, 32> ids{};
    std::array<const char*, 32> names{};
    if (api.query(nullptr, &versions.header) != FFX_API_RETURN_OK || !count || count > ids.size()) return 0;
    const uint64_t capacity = count;
    versions.versionIds = ids.data();
    versions.versionNames = names.data();
    if (api.query(nullptr, &versions.header) != FFX_API_RETURN_OK || count > capacity) return 0;
    for (size_t i = 0; i < count; ++i)
        if (names[i] && std::strcmp(names[i], "3.1.6") == 0 &&
            static_cast<uint32_t>(ids[i]) == FFX_UPSCALER_MAKE_VERSION(3, 1, 6)) return ids[i];
    return 0;
}
bool create316(const Api& api, ID3D12Device* device, ffxApiHeader& desc, ffxContext* out)
{
    const uint64_t id = find316(api, device, desc.type);
    if (!id) return false;
    ffxOverrideVersion pin{{FFX_API_DESC_TYPE_OVERRIDE_VERSION, nullptr}, id};
    ffxCreateBackendDX12Desc backend{};
    backend.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, &pin.header};
    backend.device = device;
    desc.pNext = &backend.header;
    const auto result = api.create(out, &desc, nullptr);
    desc.pNext = nullptr;
    if (result != FFX_API_RETURN_OK || !*out) return false;
    ffxQueryGetProviderVersion actual{};
    actual.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (api.query(out, &actual.header) == FFX_API_RETURN_OK && actual.versionId == id &&
        actual.versionName && std::strcmp(actual.versionName, "3.1.6") == 0) {
        const auto luid = device->GetAdapterLuid();
        na::eventlog::Emit("fsr316", "context=%s version=%s provider=%016llx adapter=%08x:%08x",
            desc.type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE ? "upscale" : "framegeneration",
            actual.versionName, static_cast<unsigned long long>(actual.versionId),
            static_cast<unsigned>(luid.HighPart), static_cast<unsigned>(luid.LowPart));
        return true;
    }
    api.destroy(out, nullptr);
    *out = nullptr;
    return false;
}
bool hardware(ID3D12Device* d)
{
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_2};
    return d && SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) &&
           sm.HighestShaderModel >= D3D_SHADER_MODEL_6_2;
}
// VARIANT: upscaler/light-pass-on-slow-chips (dlss/light_pass.hpp). FSR is timed on the graphics card, on the frames the
// player sees anyway. Where it takes longer than kTooSlowMs, the light pass takes over with no restart: the choice is
// one more bit of the feature's flags, so the backend makes and retires features for it as for any other change.
constexpr uint32_t kLightFlag = 1u << 30;  // no bit of AMD's
constexpr double kTooSlowMs = 6.0;         // a quarter of a frame at 40 fps
constexpr uint32_t kSkipped = 16, kTimed = 32; // evaluations: the first ones run while the chip is still waking up
struct Size {
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
    bool operator==(const Size& o) const { return rw == o.rw && rh == o.rh && ow == o.ow && oh == o.oh; }
    // FSR's cost against its cost at full size: its last pass works at the output size, whatever the scene's.
    double Share() const { return 0.54 + 0.46 * (double(rw) * rh) / (double(ow) * oh); }
};
struct Speeds {
    struct Entry { Size size; double ms = 0; };
    std::mutex m;
    std::vector<Entry> known;
    const void* device = nullptr; // identity only
    double tick_ms = 0;
    bool ready = false;  // the light pass's program is compiled
    bool broken = false; // this device cannot run it
};
Speeds& speeds() { static Speeds& s = *new Speeds; return s; } // its thread may outlive main's statics
std::atomic<uint32_t> g_light_choice{0};
std::atomic<bool> g_light_running{false};

// FSR's own time on this size, in milliseconds; 0 = not known. Under speeds().m.
double expected(const Speeds& s, const Size& size)
{
    double ms = 0;
    for (const auto& e : s.known) {
        if (e.size == size) return e.ms;
        if (e.size.ow == size.ow && e.size.oh == size.oh) {
            const double told = e.ms * size.Share() / e.size.Share();
            if (told > 1.15 * kTooSlowMs) ms = told; // clearly too slow: not tried first. Anything else is measured.
        }
    }
    return ms;
}
bool light_for(const dlss::EvalDesc& d)
{
    const uint32_t choice = g_light_choice.load(std::memory_order_relaxed);
    auto& s = speeds();
    std::lock_guard<std::mutex> lock(s.m);
    if (choice == 1 || s.broken) return false;
    return choice == 2 || (s.ready && expected(s, {d.render_w, d.render_h, d.out_w, d.out_h}) > kTooSlowMs);
}
void timed(const Size& size, double ms)
{
    auto& s = speeds();
    std::unique_lock<std::mutex> lock(s.m);
    if (s.known.size() > 32) s.known.clear();
    s.known.push_back({size, ms});
    const bool slow = ms > kTooSlowMs, prepare = slow && !s.ready;
    lock.unlock();
    na::eventlog::Emit("fsr316", "FSR takes %.1f ms on this card at %ux%u -> %ux%u: %s", ms, size.rw, size.rh, size.ow, size.oh,
                       slow ? "too slow, the light pass takes over" : "it stays");
    if (!prepare) return;
    try {
        std::thread([] { // compiled beside the game: it takes over once it is ready
            const bool ok = dlss::light::Prepare();
            auto& at = speeds();
            std::lock_guard<std::mutex> l(at.m);
            (ok ? at.ready : at.broken) = true;
        }).detach();
    } catch (...) {}
}

struct Timer {
    static constexpr uint32_t kRing = 16; // evaluations before a slot is read: more than are on the card at once
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> back;
    volatile uint64_t* ticks = nullptr;
    uint32_t next = 0, seen = 0, count = 0;
    double sum = 0;
    bool tried = false, open = false;

    bool Make(ID3D12Device* device)
    {
        if (tried) return ticks != nullptr;
        tried = true;
        const D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kRing * 2, 0};
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = kRing * 2 * sizeof(uint64_t);
        b.Height = b.DepthOrArraySize = b.MipLevels = 1;
        b.SampleDesc.Count = 1;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;
        if (FAILED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&heap))) ||
            FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back))) ||
            FAILED(back->Map(0, nullptr, &mapped))) return false;
        std::memset(mapped, 0, kRing * 2 * sizeof(uint64_t));
        ticks = static_cast<volatile uint64_t*>(mapped);
        return true;
    }
    // Before FSR's own commands. The slot's last use is long finished: its time is taken first.
    void Begin(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Size& size)
    {
        open = false;
        double tick_ms = 0;
        {
            auto& s = speeds();
            std::lock_guard<std::mutex> lock(s.m);
            if (s.broken || s.tick_ms <= 0) return;
            for (const auto& e : s.known) if (e.size == size) return; // measured already
            tick_ms = s.tick_ms;
        }
        if (!Make(device)) return;
        const uint32_t at = next * 2;
        const uint64_t from = ticks[at], to = ticks[at + 1];
        ticks[at] = ticks[at + 1] = 0;
        if (from && to > from && ++seen > kSkipped) { sum += double(to - from) * tick_ms; ++count; }
        if (count >= kTimed) {
            timed(size, sum / count);
            seen = count = 0;
            sum = 0;
            return;
        }
        list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, at);
        open = true;
    }
    void End(ID3D12GraphicsCommandList* list)
    {
        if (!open) return;
        const uint32_t at = next * 2;
        list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, at + 1);
        list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, at, 2, back.Get(), at * sizeof(uint64_t));
        next = (next + 1) % kRing;
        open = false;
    }
};
struct History {
    ffxContext ctx{};
    void* light = nullptr; // set: this feature is the light pass
    ComPtr<ID3D12Device> device;
    Size size;
    Timer timer;
    Clock::time_point last{};
};
}
void SetLightChoice(uint32_t choice) { g_light_choice.store(choice > 2 ? 0 : choice, std::memory_order_relaxed); }
bool LightRunning() { return g_light_running.load(std::memory_order_relaxed); }
bool TooSlowHere()
{
    auto& s = speeds();
    std::lock_guard<std::mutex> lock(s.m);
    for (const auto& e : s.known) if (e.ms > kTooSlowMs) return !s.broken;
    return false;
}
void NoteQueue(ID3D12CommandQueue* queue, ID3D12Device* device)
{
    auto& s = speeds();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.device == device && s.tick_ms > 0) return;
    UINT64 hz = 0;
    if (FAILED(queue->GetTimestampFrequency(&hz)) || !hz) return;
    if (s.device != device) { s.known.clear(); s.broken = false; }
    s.device = device;
    s.tick_ms = 1000.0 / double(hz);
}
bool Installed()
{
    const std::wstring file = beside(L"amd_fidelityfx_upscaler_dx12.dll");
    if (file.empty()) return false;
    const DWORD attributes = GetFileAttributesW(file.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}
bool Card(ID3D12Device* device, bool* nvidia, bool* software)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (!device || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) || FAILED(adapter->GetDesc1(&desc))) return false;
    if (nvidia) *nvidia = desc.VendorId == 0x10de;
    if (software) *software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    return true;
}
bool SelectFor(ID3D12Device* device)
{
    bool nvidia = false, software = false;
    return Card(device, &nvidia, &software) && !software && !nvidia;
}
bool ProbeUpscale(ID3D12Device* d)
{
    return hardware(d) && find316(sr(), d, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) != 0;
}
bool ProbeGeneration(ID3D12Device* d)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R16G16B16A16_UNORM, {}, {}};
    return hardware(d) && SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) &&
           (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) &&
           find316(fgapi(), d, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION) != 0;
}

uint64_t EstimateGenerationMemory(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    const auto surface = ffxApiGetSurfaceFormatDX12(format);
    if (surface == FFX_API_SURFACE_FORMAT_UNKNOWN) return 0;
    const auto& api = fgapi();
    const uint64_t id = find316(api, device, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION);
    if (!id) return 0;

    ffxOverrideVersion pin{{FFX_API_DESC_TYPE_OVERRIDE_VERSION, nullptr}, id};
    FfxApiEffectMemoryUsage usage{};
    ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 estimate{};
    estimate.header = {FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2, &pin.header};
    estimate.device = device;
    estimate.displaySize = estimate.maxRenderSize = {width, height}; // budget for Native AA as well
    estimate.backBufferFormat = surface;
    estimate.gpuMemoryUsageFrameGeneration = &usage;
    return api.query(nullptr, &estimate.header) == FFX_API_RETURN_OK ? usage.totalUsageInBytes : 0;
}

fg::RuntimeFile GenerationFile()
{
    static const auto loaded = [] {
        fg::RuntimeFile file{};
        const auto dispatch = fgapi().dispatch;
        file.loaded = dispatch != nullptr;
        HMODULE module{};
        if (dispatch && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                          reinterpret_cast<LPCWSTR>(dispatch), &module)) {
            wchar_t path[32768];
            const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
            if (length && length < std::size(path))
                WideCharToMultiByte(CP_UTF8, 0, path, -1, file.path, static_cast<int>(sizeof file.path), nullptr, nullptr);
        }
        return file;
    }();
    auto file = loaded;
    if (dlss::Fsr316GenerationAvailable()) strcpy_s(file.version, "3.1.6");
    return file;
}
const char* ValidatePlanes(ID3D12Device* device, const dlss::EvalDesc& d)
{
    const auto fits = [device](ID3D12Resource* r, uint32_t w, uint32_t h, bool writable) {
        if (!r) return false;
        const auto desc = r->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
            desc.SampleDesc.Count != 1 || desc.Width < w || desc.Height < h ||
            ffxApiGetSurfaceFormatDX12(desc.Format) == FFX_API_SURFACE_FORMAT_UNKNOWN ||
            (writable ? !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) :
                        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0)) return false;
        ComPtr<ID3D12Device> owner;
        return SUCCEEDED(r->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == device;
    };
    if (d.output == d.color || d.output == d.depth || d.output == d.motion ||
        d.output == d.exposure || d.output == d.bias_current_color || !fits(d.output, d.out_w, d.out_h, true))
        return "FSR needs a separate writable output of the display size.";
    if (!fits(d.color, d.render_w, d.render_h, false) || !fits(d.depth, d.render_w, d.render_h, false) ||
        !fits(d.motion, d.mv_display_res ? d.out_w : d.render_w, d.mv_display_res ? d.out_h : d.render_h, false))
        return "FSR is waiting for matching scene colour, depth and motion on the effects device.";
    if ((d.exposure && !fits(d.exposure, 1, 1, false)) ||
        (d.bias_current_color && !fits(d.bias_current_color, d.render_w, d.render_h, false)))
        return "FSR's optional exposure or reactive mask belongs to a different frame layout.";
    return nullptr;
}
uint32_t UpscaleFlags(const dlss::EvalDesc& d)
{
    uint32_t f = FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    if (d.hdr) f |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (d.infinite_depth) f |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    if (d.depth_inverted) f |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
    if (d.mv_display_res) f |= FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
    if (d.mv_jittered) f |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    if (!d.exposure) f |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (light_for(d)) f |= kLightFlag;
    return f;
}
void* CreateUpscale(ID3D12Device* device, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t flags)
{
    if (flags & kLightFlag) {
        auto* history = new (std::nothrow) History;
        if (history && (history->light = dlss::light::Create(device, ow, oh)) != nullptr) {
            na::eventlog::Emit("fsr316", "light pass made for %ux%u -> %ux%u", rw, rh, ow, oh);
            return history;
        }
        delete history;
        flags &= ~kLightFlag; // FSR goes on, and the pass is not asked for again
        auto& s = speeds();
        std::lock_guard<std::mutex> lock(s.m);
        s.broken = true;
    }
    ffxCreateContextDescUpscale d{};
    d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    d.maxRenderSize = {rw, rh}; d.maxUpscaleSize = {ow, oh}; d.flags = flags;
    auto* history = new (std::nothrow) History;
    if (history && create316(sr(), device, d.header, &history->ctx)) { history->device = device; return history; }
    delete history;
    return nullptr;
}
void DestroyUpscale(void* handle)
{
    auto* h = static_cast<History*>(handle);
    if (!h) return;
    if (h->light) dlss::light::Destroy(h->light);
    else sr().destroy(&h->ctx, nullptr);
    delete h;
}
bool Optimal(uint32_t w, uint32_t h, dlss::Quality q, dlss::OptimalSettings* out)
{
    if (!out || !w || !h) return false;
    float ratio = 1.0f;
    switch (q) {
    case dlss::Quality::DLAA: break;
    case dlss::Quality::MaxQuality: ratio = 1.5f; break;
    case dlss::Quality::Balanced: ratio = 1.7f; break;
    case dlss::Quality::MaxPerformance: ratio = 2.0f; break;
    case dlss::Quality::UltraPerformance: ratio = 3.0f; break;
    default: return false;
    }
    const auto rw = std::max(1u, static_cast<uint32_t>(std::lround(w / ratio)));
    const auto rh = std::max(1u, static_cast<uint32_t>(std::lround(h / ratio)));
    *out = {true, rw, rh, rw, rh, rw, rh};
    return true;
}
bool Upscale(void* handle, ID3D12GraphicsCommandList* list, const dlss::EvalDesc& d, bool reset)
{
    auto& h = *static_cast<History*>(handle);
    g_light_running.store(h.light != nullptr, std::memory_order_relaxed);
    if (h.light) return dlss::light::Record(h.light, list, d, reset);
    ffxDispatchDescUpscale u{};
    u.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    u.commandList = list;
    u.color = ffxApiGetResourceDX12(d.color);
    u.depth = ffxApiGetResourceDX12(d.depth);
    u.motionVectors = ffxApiGetResourceDX12(d.motion);
    u.output = ffxApiGetResourceDX12(d.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    u.exposure = ffxApiGetResourceDX12(d.exposure);
    u.reactive = ffxApiGetResourceDX12(d.bias_current_color);
    u.renderSize = {d.render_w, d.render_h}; u.upscaleSize = {d.out_w, d.out_h};
    u.jitterOffset = {d.jitter_x, d.jitter_y}; u.motionVectorScale = {d.mv_scale_x, d.mv_scale_y};
    const auto now = Clock::now();
    u.frameTimeDelta = h.last == Clock::time_point{} ? 16.667f :
        std::clamp(std::chrono::duration<float, std::milli>(now - h.last).count(), 0.1f, 1000.f);
    u.reset = reset; u.preExposure = d.pre_exposure;
    u.cameraNear = d.camera_near; u.cameraFar = d.camera_far; u.cameraFovAngleVertical = d.vertical_fov;
    u.viewSpaceToMetersFactor = 1.f;
    // The host runs NeuralAlias Sharpening on the reconstructed scene.
    const Size size{d.render_w, d.render_h, d.out_w, d.out_h};
    if (!(size == h.size)) { h.size = size; h.timer.seen = h.timer.count = 0; h.timer.sum = 0; }
    h.timer.Begin(h.device.Get(), list, size);
    if (sr().dispatch(&h.ctx, &u.header) != FFX_API_RETURN_OK) return false;
    h.timer.End(list);
    h.last = now;
    return true;
}

// Variant fg/fsr-made-beside-the-game. Making AMD's frame-generation provider on the frame held the game's thread
// 2.8 s when Frame Generation was switched on (Stellaris, Dec 21).
struct Generation::Creation {
    enum State : int { Making, Made, Failed, GivenUp };
    std::atomic<int> state{Making};
    void* context = nullptr; // read by the owner only once Made
};
namespace {
struct Starting { std::mutex m; std::condition_variable done; bool busy = false; };
Starting& starting() { static Starting& s = *new Starting; return s; } // never destroyed: its thread may outlive main's statics
struct StartingEnds {
    ~StartingEnds()
    {
        auto& s = starting();
        { std::lock_guard<std::mutex> lock(s.m); s.busy = false; }
        s.done.notify_all();
    }
};
} // namespace
bool GenerationStarting() { auto& s = starting(); std::lock_guard<std::mutex> lock(s.m); return s.busy; }
bool WaitGenerationStarted(uint32_t timeout_ms)
{
    auto& s = starting();
    std::unique_lock<std::mutex> lock(s.m);
    return s.done.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&s] { return !s.busy; });
}
Generation::Begin Generation::Start(ID3D12Device* device, const fg::FrameInfo& f, uint32_t max_w, uint32_t max_h, uint32_t format, uint32_t flags)
{
    ffxCreateContextDescFrameGeneration d{};
    d.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    d.flags = flags; d.displaySize = {f.width, f.height}; d.maxRenderSize = {max_w, max_h};
    d.backBufferFormat = format;
    {
        auto& s = starting();
        std::lock_guard<std::mutex> lock(s.m);
        if (s.busy) return Begin::Waiting;
        s.busy = true;
    }
    try {
        auto creation = std::make_shared<Creation>();
        std::thread([creation, d, keep = ComPtr<ID3D12Device>(device)]() mutable {
            const StartingEnds ends{}; // after everything below, an unwanted provider's release included
            const ComPtr<ID3D12Device> held = std::move(keep); // let go before that
            dlss::BackgroundThreadInit(); // our own D3D12 work, not the game's
            const auto began = Clock::now();
            void* made = nullptr;
            const bool ok = create316(fgapi(), held.Get(), d.header, &made);
            creation->context = made;
            int expected = Creation::Making;
            const bool wanted = creation->state.compare_exchange_strong(expected, ok ? Creation::Made : Creation::Failed);
            if (!wanted && ok) fgapi().destroy(&made, nullptr); // switched off or resized meanwhile: nothing ever used it
            na::eventlog::Emit("fsr316", "Frame Generation provider %s beside the game in %.0f ms%s", ok ? "made" : "NOT made",
                               std::chrono::duration<double, std::milli>(Clock::now() - began).count(), wanted ? "" : " (no longer wanted)");
        }).detach();
        making_ = std::move(creation);
    } catch (...) { const StartingEnds ends{}; return Begin::Failed; }
    return Begin::Started;
}

bool Generation::Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const fg::FrameInfo& f,
                        const fg::EvalInputs& in, ID3D12Resource* depth, ID3D12Resource* motion,
                        ID3D12Resource* output, bool reset, bool* show, const char** why)
{
    *show = false;
    if (pending_) { *why = "FSR Frame Generation is waiting for its previous submission."; return false; }
    if (failure_ && !retry_) { *why = failure_; return false; }
    if (!output || !depth || !motion || !f.queue || !f.width || !f.height ||
        in.depth_base_x || in.depth_base_y || in.mv_base_x || in.mv_base_y) {
        *why = "FSR Frame Generation needs aligned depth, motion and an output on the presenting queue."; return false;
    }
    const auto fmt = ffxApiGetSurfaceFormatDX12(f.format);
    if (fmt == FFX_API_SURFACE_FORMAT_UNKNOWN || output->GetDesc().Format != f.format ||
        ((in.out_w != f.width || in.out_h != f.height) && fg::MatchInputs(f, in) != fg::InputMatch::ScaledScene)) {
        *why = "FSR Frame Generation is waiting for matching input and presentation extents and formats."; return false;
    }
    uint32_t flags = 0;
    if (f.hdr) flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
    if (in.infinite_depth) flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
    if (in.depth_inverted) flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    if (in.mv_jittered) flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    // Another scene size inside what the provider was made for (a level, a game that changes its own) keeps the provider.
    const bool changed = in.render_w > max_w_ || in.render_h > max_h_ || ow_ != f.width || oh_ != f.height ||
                         flags_ != flags || format_ != fmt || queue_ != f.queue;
    const uint32_t grown_w = ow_ == f.width && oh_ == f.height ? (std::max)(max_w_, in.render_w) : in.render_w;
    const uint32_t grown_h = ow_ == f.width && oh_ == f.height ? (std::max)(max_h_, in.render_h) : in.render_h;
    if ((context_ || making_) && (changed || failure_) && !Shutdown()) {
        *why = "FSR Frame Generation is waiting for the previous GPU work to finish.";
        return false;
    }
    if (making_) {
        const int state = making_->state.load(std::memory_order_acquire);
        if (state == Creation::Making) { *why = "FSR Frame Generation is starting; real frames are shown meanwhile."; return false; }
        if (state == Creation::Made) context_ = making_->context;
        making_.reset();
        if (!context_) {
            *why = failure_ = "FSR Frame Generation could not create the pinned 3.1.6 frame-generation provider."; return false;
        }
        reset = true;
    } else if (!context_) {
        failure_ = nullptr; retry_ = false; // asked for again after a provider that was not made
        const Begin begun = Start(device, f, grown_w, grown_h, fmt, flags);
        if (begun == Begin::Failed) {
            *why = failure_ = "FSR Frame Generation could not start its own thread."; return false;
        }
        *why = "FSR Frame Generation is starting; real frames are shown meanwhile.";
        if (begun == Begin::Waiting) return false; // asked again next frame, with what is wanted then
        max_w_ = grown_w; max_h_ = grown_h; ow_ = f.width; oh_ = f.height;
        flags_ = flags; format_ = fmt; queue_ = f.queue;
        return false;
    }
    reset = reset || last_frame_ == UINT64_MAX || f.frame_id != last_frame_ + 1 || rw_ != in.render_w || rh_ != in.render_h;
    if (in.camera_free && in.engine_frame && last_source_ && in.engine_frame != last_source_ + 1) reset = true;
    ffxConfigureDescFrameGeneration cfg{};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    cfg.frameGenerationEnabled = true;
    cfg.generationRect = {0, 0, static_cast<int32_t>(f.width), static_cast<int32_t>(f.height)};
    cfg.frameID = f.frame_id;
    if (fgapi().configure(&context_, &cfg.header) != FFX_API_RETURN_OK) {
        *why = "FSR Frame Generation rejected manual presentation configuration."; return false;
    }
    ffxDispatchDescFrameGenerationPrepareV2 prep{};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prep.commandList = list; prep.renderSize = {in.render_w, in.render_h}; prep.frameID = f.frame_id;
    prep.jitterOffset = {in.jitter_x, in.jitter_y}; prep.motionVectorScale = {in.mv_scale_x, in.mv_scale_y};
    prep.depth = ffxApiGetResourceDX12(depth); prep.motionVectors = ffxApiGetResourceDX12(motion);
    prep.frameTimeDelta = f.base_frame_ms > 0.f ? f.base_frame_ms : 16.667f;
    prep.reset = reset; prep.viewSpaceToMetersFactor = 1.f;
    prep.cameraNear = in.camera_near; prep.cameraFar = in.camera_far; prep.cameraFovAngleVertical = in.vertical_fov;
    if (in.camera_valid) {
        std::copy_n(in.camera.position, 3, prep.cameraPosition); std::copy_n(in.camera.up, 3, prep.cameraUp);
        std::copy_n(in.camera.right, 3, prep.cameraRight); std::copy_n(in.camera.forward, 3, prep.cameraForward);
    }
    pending_ = list; // even a failed dispatch may have recorded GPU commands
    if (fgapi().dispatch(&context_, &prep.header) != FFX_API_RETURN_OK) {
        *why = failure_ = "FSR Frame Generation rejected depth or motion preparation.";
        return false;
    }
    ffxDispatchDescFrameGeneration gen{};
    gen.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    gen.commandList = list; gen.frameID = f.frame_id; gen.reset = reset; gen.generationRect = cfg.generationRect;
    // The Route B presenter supplies its HUD-free image and pastes the HUD once afterwards.
    gen.presentColor = ffxApiGetResourceDX12(f.color);
    gen.outputs[0] = ffxApiGetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    gen.numGeneratedFrames = 1;
    gen.backbufferTransferFunction = !f.hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB :
        (f.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ);
    gen.minMaxLuminance[0] = f.min_luminance;
    gen.minMaxLuminance[1] = f.max_luminance;
    if (fgapi().dispatch(&context_, &gen.header) != FFX_API_RETURN_OK) {
        *why = failure_ = "FSR Frame Generation rejected interpolation.";
        return false;
    }
    last_frame_ = f.frame_id;
    rw_ = in.render_w; rh_ = in.render_h;
    last_source_ = in.engine_frame;
    *show = !reset; // the first frame after a cut seeds the next pair
    *why = reset ? "FSR Frame Generation is collecting the first real frame." : "FSR Frame Generation is active.";
    return true;
}
void Generation::Submitted(ID3D12GraphicsCommandList* list, ID3D12Fence* fence, uint64_t value)
{
    if (!pending_ || pending_ != list) return;
    pending_ = nullptr;
    if (!fence || !value || value == UINT64_MAX) {
        failure_ = "FSR Frame Generation could not track its GPU submission.";
        value = UINT64_MAX;
    }
    if (fence) fence->AddRef();
    if (fence_) fence_->Release();
    fence_ = fence; fence_value_ = value;
}
bool Generation::Shutdown()
{
    if (pending_) return false;
    if (fence_value_) {
        if (!fence_) return false;
        const auto completed = fence_->GetCompletedValue();
        if (completed != UINT64_MAX && completed < fence_value_) return false;
    }
    if (making_ && making_->state.exchange(Creation::GivenUp, std::memory_order_acq_rel) == Creation::Made)
        fgapi().destroy(&making_->context, nullptr); // else its own thread lets it go
    if (context_) fgapi().destroy(&context_, nullptr);
    if (fence_) fence_->Release();
    *this = Generation{};
    return true;
}
} // namespace na::fsr316
