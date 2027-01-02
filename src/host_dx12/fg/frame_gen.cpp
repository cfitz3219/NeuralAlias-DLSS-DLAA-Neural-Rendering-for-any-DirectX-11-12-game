#include "core/picture_handover.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/history.hpp"
#include "host_dx12/fsr316/backend.hpp"
#include "host_dx12/depth_format.hpp"
#include "host_dx12/fg/motion_prep.hpp"
#include "host_dx12/fg/hdr10.hpp"
#include <memory>
#include "core/live_frame_gen.hpp"
#include "core/picture_stamp.hpp"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "host_dx12/settings.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/vram_ledger.hpp"

#include <string>

#pragma comment(lib, "version.lib")

#if defined(NA_HAVE_NGX_SDK)
#pragma warning(push, 3)
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>
#pragma warning(pop)
#endif

using Microsoft::WRL::ComPtr;

namespace na::fg {
namespace {

constexpr uint32_t kFeatureFrameGeneration = 11; // NVSDK_NGX_Feature_FrameGeneration
constexpr uint32_t kHardMaxCount = 5;             // 6x; the runtime reports its own maximum

using PfnCreate = int32_t(__cdecl*)(void*, uint32_t, void*, void**);
using PfnEvaluate = int32_t(__cdecl*)(void*, const void*, const void*, void*);
using PfnRelease = int32_t(__cdecl*)(void*);
using PfnAllocParams = int32_t(__cdecl*)(void**);
using PfnDestroyParams = int32_t(__cdecl*)(void*);

struct State {
    std::mutex m;
    Runtime rt;
    fsr316::Generation fsr;
    std::atomic<uint32_t> has_rt{0};
    ComPtr<ID3D12Device> device;
    // Inputs (NeuralAlias-owned copies at render size).
    ComPtr<ID3D12Resource> depth_copy, motion_copy; // NPSR at rest
    ComPtr<ID3D12Resource> cut_copy; // CutWord: this picture's, or null
    DXGI_FORMAT motion_format = DXGI_FORMAT_UNKNOWN;
    uint32_t in_w = 0, in_h = 0;
    EvalInputs last_in{};
    // Guarded by m. Remember which mapping supplied the interpolation history.
    uint32_t scene_w = 0, scene_h = 0, display_w = 0, display_h = 0;
    unsigned logged_matches = 0;
    uint32_t have_inputs = 0;
    uint32_t inputs_fresh = 0; // an evaluate happened since the last Generate
    // Route B: motion prepared for Frame Generation (fill + dead zone) and for the steadying (fill only).
    MotionPrep prep;
    std::shared_ptr<Hdr10> hdr10;
    ID3D12Resource* mvecs = nullptr; // what evaluate_locked hands the runtime this frame
    UsedMotion used{};
    // Recording and submission are different events. Protect receipts with a
    // separate lock, never held across NGX calls or GPU waits.
    struct InputReceipt {
        ID3D12CommandList* list = nullptr; // identity only, never dereferenced
        EvalInputs in{};
        ComPtr<ID3D12Resource> depth, motion, cut; // cut: EvalInputs::cut_word's, where one was written
        ComPtr<ID3D12CommandQueue> queue;
        uint64_t order = 0; // recording order, to find the oldest
    };
    std::mutex input_m;
    InputReceipt pending[16];
    // Submitted and not generated from yet, each under the number of its picture (core/picture_stamp.hpp): a game that
    // hands over the next picture before it shows this one has two. Inputs without a number (a game's own DLSS) share place 0.
    picture::Shelf<InputReceipt, picture::Clock::kMostAhead + 1> ready;
    history::Reader history_read; // restarts of DLSS's history acted on so far (host_dx12/history.hpp)
    std::atomic<uint64_t> shown{0}; // the newest picture whose Present is over
    std::atomic<ID3D12GraphicsCommandList*> pending_list[16]{}; // the lists of `pending`, asked without the lock (OnCommandListReset)
    uint64_t receipt_order = 0;
    std::atomic<uint64_t> inputs_forgotten{0}; // recorded on lists the game threw away
    // The copies. One set does for a game that shows a picture before it starts the next; another is made only when a
    // recorded or waiting picture still needs the ones there are.
    struct InputSet { ComPtr<ID3D12Resource> depth, motion, cut; }; // cut: 16 bytes, one size for good
    InputSet sets[picture::Clock::kMostAhead + 2];
    std::atomic<uint32_t> pending_count{0};
    // The input copies are used by lists the GAME's side records and submits, on a queue of its own. Before they
    // are released while the game keeps running (another count or model chosen), recording is held and this
    // fence, signalled behind every submitted input list, says when the graphics card has finished the last one.
    std::atomic<uint32_t> inputs_held{0};
    ComPtr<ID3D12Fence> input_fence; // guarded by input_m
    uint64_t input_fence_value = 0;
    std::atomic<uint64_t> offered{0}, inputs_recorded{0}, inputs_submitted{0}, inputs_overwritten{0}, missing_inputs{0};
    handover::CameraJumps camera_jumps;
    uint64_t camera_cuts = 0; // jumps that counted
    // Feature.
    void* params = nullptr;
    void* feature = nullptr;
    uint32_t feat_w = 0, feat_h = 0, feat_rw = 0, feat_rh = 0;
    DXGI_FORMAT feat_format = DXGI_FORMAT_UNKNOWN;
    uint32_t feat_hudless = 0; // the feature was created told that HUD-less colour comes with each frame
    uint32_t feat_ui = 0;      // bit 0: UI colour given, bit 1: UI alpha given (UI recomposition on when either, with HUD-less)
    // NVIDIA's feature is made BESIDE the game (2026-12-03, the RTX run of the x3 model change: the creation
    // took 1,390 to 1,453 ms inside Generate, on the game's thread, one frozen frame). Generate now only asks for
    // it: make_feature() creates it on a thread and a queue of its own, real frames are shown meanwhile, and the
    // finished feature is taken over here once the graphics card ran its creation list. That holds for every
    // creation alike: the first start, another model, another size, a HUD-free picture appearing.
    struct FeatureKey {
        uint32_t w = 0, h = 0, rw = 0, rh = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t hudless = 0, ui = 0;
        bool convert_hdr = false;
        bool operator==(const FeatureKey& o) const { return w == o.w && h == o.h && rw == o.rw && rh == o.rh && format == o.format && hudless == o.hudless && ui == o.ui && convert_hdr == o.convert_hdr; }
    };
    struct Made { void* feature = nullptr; FeatureKey key{}; size_t vram = 0; std::shared_ptr<Hdr10> hdr10; };
    Made made;                     // finished beside the game, not yet taken over
    uint32_t making = 0;           // a creation is running on its own thread (NVIDIA's calls are not made under g.m)
    uint64_t epoch = 0;            // Shutdown advances it: a creation started before is not taken over
    std::vector<void*> orphans, orphan_params; // what Shutdown could not release while a creation ran: that thread releases them
    std::condition_variable idle_cv;           // with g.m: no creation is running
    uint32_t need_reset = 1;
    uint64_t last_frame_id = UINT64_MAX; // the newest real frame in the runtime's history (FrameInfo::frame_id)
    uint32_t max_supported = 0;
    uint32_t last_count = 0;
    // A74 review: nothing the GPU may still be reading is released at once.
    // A replaced feature or input copy waits in this list until kRetireAfter
    // further Generate calls have passed; by then the presenter's wait on the
    // slot ring (kSlots = 3 frames back) guarantees the lists that used it
    // have completed. Shutdown (called after the presenter waited for the
    // GPU) releases everything immediately.
    struct Retired { void* feature; ComPtr<ID3D12Resource> tex[2]; uint64_t due; std::shared_ptr<Hdr10> hdr10; };
    std::vector<Retired> retired;
    uint64_t generate_calls = 0;
    std::atomic<uint32_t> mv_size_mismatch{0}; // A74 review: motion vectors not at the depth's size (output-size MVs)
    // Status.
    std::atomic<uint32_t> active{0}, latched{0};
    std::atomic<uint64_t> evaluates{0}, generated{0}, real_frames{0}, skipped{0};
    std::atomic<float> target_fps{0.f};
    std::atomic<uint64_t> resets_cut{0}, resets_other{0};
    char reason[112] = "Frame Generation is off.";
    // Route B: the package's folder for nvngx_dlssg.dll, and what was found / loaded.
    std::mutex file_m;
    wchar_t folder[MAX_PATH] = {};
    RuntimeFile file{};
};
State g;

#if defined(NA_HAVE_NGX_SDK)
// Version of a DLL file as "a.b.c.d"; false when the file has no version record.
bool file_version(const wchar_t* path, uint32_t* major, uint32_t* minor, char* text, size_t n)
{
    DWORD h = 0, size = GetFileVersionInfoSizeW(path, &h);
    if (!size) return false;
    std::vector<uint8_t> info(size);
    VS_FIXEDFILEINFO* v = nullptr;
    UINT vl = 0;
    if (!GetFileVersionInfoW(path, 0, size, info.data()) || !VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&v), &vl) || !v)
        return false;
    *major = HIWORD(v->dwFileVersionMS);
    *minor = LOWORD(v->dwFileVersionMS);
    snprintf(text, n, "%u.%u.%u.%u", HIWORD(v->dwFileVersionMS), LOWORD(v->dwFileVersionMS), HIWORD(v->dwFileVersionLS), LOWORD(v->dwFileVersionLS));
    return true;
}
// The file the package should hold. false + plain-words reason when it is missing or too old.
bool check_folder_file(char* reason, size_t n)
{
    wchar_t folder[MAX_PATH];
    { std::lock_guard<std::mutex> lock(g.file_m); wcsncpy_s(folder, g.folder, _TRUNCATE); }
    if (!folder[0]) return true; // not a Route B package: the runtime finds its own file
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%s\\nvngx_dlssg.dll", folder);
    char path8[MAX_PATH] = {};
    WideCharToMultiByte(CP_UTF8, 0, path, -1, path8, sizeof path8, nullptr, nullptr);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        snprintf(reason, n, "NVIDIA's Frame Generation file nvngx_dlssg.dll (version %u.%u or newer) is missing from %s.", kNeededMajor, kNeededMinor, path8);
        return false;
    }
    uint32_t major = 0, minor = 0;
    char ver[32] = "unknown";
    const bool have = file_version(path, &major, &minor, ver, sizeof ver);
    {
        std::lock_guard<std::mutex> lock(g.file_m);
        if (!g.file.loaded) { strncpy_s(g.file.path, path8, _TRUNCATE); strncpy_s(g.file.version, ver, _TRUNCATE); }
    }
    if (!have || major < kNeededMajor || (major == kNeededMajor && minor < kNeededMinor)) {
        snprintf(reason, n, "nvngx_dlssg.dll in %s is version %s; Frame Generation here needs %u.%u or newer.", path8, ver, kNeededMajor, kNeededMinor);
        return false;
    }
    return true;
}
// After the feature was created: which nvngx_dlssg.dll the runtime actually loaded.
void note_loaded_file()
{
    HMODULE m = GetModuleHandleW(L"nvngx_dlssg.dll");
    if (!m) return;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(m, path, MAX_PATH)) return;
    uint32_t major = 0, minor = 0;
    char ver[32] = "unknown";
    file_version(path, &major, &minor, ver, sizeof ver);
    std::lock_guard<std::mutex> lock(g.file_m);
    WideCharToMultiByte(CP_UTF8, 0, path, -1, g.file.path, sizeof g.file.path, nullptr, nullptr);
    strncpy_s(g.file.version, ver, _TRUNCATE);
    g.file.loaded = true;
}
#endif

// Live Frame Generation: one run must show how far it got. Every link logs its first success and
// its first failure (once each), and every distinct reason text is logged the first time it appears.
void milestone(const char* link, bool ok, const char* detail)
{
    static std::mutex m;
    static std::vector<std::string> seen;
    std::string key = std::string(ok ? "+" : "-") + link;
    {
        std::lock_guard<std::mutex> lock(m);
        for (const auto& s : seen) if (s == key) return;
        if (seen.size() < 64) seen.push_back(key);
    }
    na::eventlog::Emit("fg_live", "FIRST %s %s%s%s", ok ? "SUCCESS" : "FAILURE", link, detail && *detail ? ": " : "", detail ? detail : "");
}
void set_reason(const char* text)
{
    if (std::strcmp(g.reason, text)) {
        static std::vector<std::string> seen; // caller holds g.m
        bool fresh = seen.size() < 48;
        for (const auto& s : seen) if (s == text) { fresh = false; break; }
        if (fresh) { seen.emplace_back(text); na::eventlog::Emit("fg_live", "reason: %s", text); }
    }
    strncpy_s(g.reason, text, _TRUNCATE);
}
void latch(const char* text)
{
    set_reason(text);
    g.latched.store(1, std::memory_order_release);
    g.active.store(0, std::memory_order_release);
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    return br;
}

bool create_texture(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    out.Reset();
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&out)))) return false;
    // Read for every generated picture: Windows is asked to move it out of the card's own memory last.
    ComPtr<ID3D12Device1> d1;
    ID3D12Pageable* const one = out.Get();
    const D3D12_RESIDENCY_PRIORITY most = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
    if (SUCCEEDED(g.device->QueryInterface(IID_PPV_ARGS(&d1)))) d1->SetResidencyPriority(1, &one, &most);
    return true;
}

constexpr uint64_t kRetireAfter = 4; // Generate calls (> kSlots of the presenter)

// Releases retired entries whose time has come (`all`: every entry, now).
void drain_retired_locked(bool all)
{
    for (size_t i = 0; i < g.retired.size();) {
        State::Retired& r = g.retired[i];
        if (all || r.due <= g.generate_calls) {
            if (r.feature && g.making) { // NVIDIA is inside a creation on another thread: no second call into it from here
                if (!all) { ++i; continue; }
                g.orphans.push_back(r.feature); // the creating thread releases it when it is done
            } else if (r.feature && g.rt.release_feature) reinterpret_cast<PfnRelease>(g.rt.release_feature)(r.feature);
            g.retired.erase(g.retired.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    if (!g.feature && std::none_of(g.retired.begin(), g.retired.end(), [](const State::Retired& r) { return r.feature != nullptr; }))
        na::vram::Set("fg_feature", 0, all ? "Frame Generation is off or the picture size changed: its feature is released" : "Previous Frame Generation resources released");
}

void release_feature_locked()
{
    if (g.feature) g.retired.push_back({g.feature, {}, g.generate_calls + kRetireAfter, std::move(g.hdr10)}); // A74 review: deferred
    g.feature = nullptr;
    g.need_reset = 1;
}

#if defined(NA_HAVE_NGX_SDK)
NVSDK_NGX_Parameter* P() { return static_cast<NVSDK_NGX_Parameter*>(g.params); }

// NVIDIA's capability record for Frame Generation, in plain words. `get_capability_parameters` is the
// runtime's entry point, read under g.m by the caller; g.m itself is not needed here.
bool capability(void* get_capability_parameters, char* why, size_t n, unsigned* max_count)
{
    if (!check_folder_file(why, n)) return false;
    if (!get_capability_parameters) { snprintf(why, n, "Frame Generation is waiting for the DLSS connection."); return false; }
    void* cap = nullptr;
    const int32_t r = reinterpret_cast<PfnAllocParams>(get_capability_parameters)(&cap);
    if (!NA_NGX_OK(static_cast<NVSDK_NGX_Result>(r)) || !cap) {
        snprintf(why, n, "NVIDIA's runtime did not answer the Frame Generation question (code 0x%08X).", static_cast<unsigned>(r));
        return false;
    }
    auto* c = static_cast<NVSDK_NGX_Parameter*>(cap);
    int avail = 0, needs = 0, init = 0;
    unsigned maj = 0, mnr = 0;
    c->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &avail);
    c->Get(NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &needs);
    c->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init);
    c->Get(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMajor, &maj);
    c->Get(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMinor, &mnr);
    if (max_count) c->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, max_count);
    if (avail) return true;
    if (needs) {
        if (maj) snprintf(why, n, "Frame Generation needs a newer NVIDIA graphics driver (%u.%u or newer).", maj, mnr);
        else snprintf(why, n, "Frame Generation needs a newer NVIDIA graphics driver.");
    } else if (static_cast<uint32_t>(init) == static_cast<uint32_t>(NVSDK_NGX_Result_FAIL_FeatureNotSupported) ||
               static_cast<uint32_t>(init) == static_cast<uint32_t>(NVSDK_NGX_Result_FAIL_PlatformError)) {
        snprintf(why, n, "This graphics card does not support NVIDIA Frame Generation (it needs a GeForce RTX 40 series or newer).");
    } else if (static_cast<uint32_t>(init) == static_cast<uint32_t>(NVSDK_NGX_Result_FAIL_FeatureNotFound)) {
        snprintf(why, n, "NVIDIA's Frame Generation file nvngx_dlssg.dll was not found by the runtime.");
    } else {
        snprintf(why, n, "NVIDIA Frame Generation is not available here (NVIDIA code 0x%08X).", static_cast<unsigned>(init));
    }
    return false;
}

// The creation itself, on its own thread: its own settings object, list and queue. g.m is taken only to hand the
// result over, never across NVIDIA's call, so the game's frames (and DLSS on them) go on meanwhile.
void make_feature(State::FeatureKey k, uint64_t epoch, Runtime rt, ComPtr<ID3D12Device> dev, uint32_t mv_format, uint32_t depth_format)
{
    dlss::BackgroundThreadInit(); // the host's own work: its hooks leave this thread's lists and queue alone
    const auto t0 = GetTickCount64();
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    bool ok = SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
              SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
              SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    if (ok) queue->SetName(L"NeuralAlias Frame Generation feature creation");
    const char* stage = ok ? "" : "its own list and queue could not be made";
    void* params = nullptr;
    void* handle = nullptr;
    int32_t r = 0;
    std::shared_ptr<Hdr10> hdr10;
    if (ok && k.convert_hdr) {
        hdr10 = std::make_shared<Hdr10>();
        ok = hdr10->Init(dev.Get(), k.w, k.h);
        if (!ok) stage = "the HDR10 conversion surfaces could not be prepared";
    }
    ULONGLONG create_ms = 0;
    if (ok) {
        r = reinterpret_cast<PfnAllocParams>(rt.allocate_parameters)(&params);
        ok = NA_NGX_OK(static_cast<NVSDK_NGX_Result>(r)) && params;
        if (!ok) stage = "its settings object could not be allocated";
    }
    if (ok) {
        auto* p = static_cast<NVSDK_NGX_Parameter*>(params);
        p->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1); // as for DLSS (dlss_backend.cpp); a runtime that does not know it ignores it
        p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_Width, k.w);
        p->Set(NVSDK_NGX_DLSSG_Parameter_Height, k.h);
        p->Set(NVSDK_NGX_Parameter_Width, k.w);
        p->Set(NVSDK_NGX_Parameter_Height, k.h);
        p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, static_cast<unsigned>(k.format));
        p->Set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, k.rw);
        p->Set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, k.rh);
        p->Set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, 0u);
        // No distortion field; HUD-less colour and UI layers only when the caller supplies them.
        // UI recomposition needs HUD-less colour plus UI colour or UI alpha (SDK header).
        const bool ui = (k.ui & 1u) != 0, ui_alpha = (k.ui & 2u) != 0;
        unsigned never = NVSDK_NGX_DLSSG_ResourceFlags_BidirectionalDistortionField;
        if (!k.hudless) never |= NVSDK_NGX_DLSSG_ResourceFlags_HUDLess;
        if (!ui) never |= NVSDK_NGX_DLSSG_ResourceFlags_UI;
        if (!ui_alpha) never |= NVSDK_NGX_DLSSG_ResourceFlags_UIAlpha;
        p->Set(NVSDK_NGX_DLSSG_Parameter_ResourceNeverProvided_Flags, never);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled, (ui || ui_alpha) ? 1u : 0u);
        const auto create_start = GetTickCount64();
        r = reinterpret_cast<PfnCreate>(rt.create_feature)(list.Get(), kFeatureFrameGeneration, params, &handle);
        create_ms = GetTickCount64() - create_start;
        ok = NA_NGX_OK(static_cast<NVSDK_NGX_Result>(r)) && handle;
        if (!ok) stage = "NVIDIA refused the creation";
    }
    if (handle) { // whatever NVIDIA recorded runs to its end before the feature is used or released
        bool submitted = SUCCEEDED(list->Close());
        if (submitted) {
            ID3D12CommandList* lists[] = {list.Get()};
            na::dlss::SubmitOwnWork(queue.Get(), 1, lists); // its private queue: past the host's hook
            submitted = SUCCEEDED(queue->Signal(fence.Get(), 1));
            if (!submitted && SUCCEEDED(dev->GetDeviceRemovedReason())) {
                // The card has the list, and nothing will ever say when it is through it: what it may still read is kept.
                handle = nullptr;
                (void)queue.Detach(); (void)list.Detach(); (void)alloc.Detach();
            }
            // Only the fence says that NVIDIA's work is over (a removed device completes it). Where the wait itself fails,
            // the fence is looked at instead: the feature is neither used nor released before it has passed.
            if (submitted && fence->GetCompletedValue() < 1 && FAILED(fence->SetEventOnCompletion(1, nullptr)))
                while (fence->GetCompletedValue() < 1) Sleep(1);
        }
        if (!submitted && ok) { ok = false; stage = "its creation list could not be submitted"; }
    }
    size_t bytes = 0;
    if (ok) {   // Its video memory: NVIDIA's own estimate for these sizes and formats (it reports no exact figure).
        void* cap = nullptr;
        if (rt.get_capability_parameters &&
            NA_NGX_OK(static_cast<NVSDK_NGX_Result>(reinterpret_cast<PfnAllocParams>(rt.get_capability_parameters)(&cap))) && cap) {
            void* cb = nullptr;
            static_cast<NVSDK_NGX_Parameter*>(cap)->Get(NVSDK_NGX_DLSSG_Parameter_EstimateVRAMCallback, &cb);
            if (cb && NA_NGX_FAILED(reinterpret_cast<PFN_NVSDK_NGX_DLSSG_EstimateVRAMCallback>(cb)(
                          k.rw, k.rh, k.w, k.h, static_cast<uint32_t>(k.format), mv_format, depth_format,
                          k.hudless ? static_cast<uint32_t>(k.format) : 0u, 0u, &bytes)))
                bytes = 0;
            if (rt.destroy_parameters) reinterpret_cast<PfnDestroyParams>(rt.destroy_parameters)(cap);
        }
        note_loaded_file();
    }
    if (params && rt.destroy_parameters) reinterpret_cast<PfnDestroyParams>(rt.destroy_parameters)(params);
    na::eventlog::Emit("fg_feature", "%s beside the game: create_ms=%llu total_ms=%llu output=%ux%u input=%ux%u hudless=%u ui=%u result=0x%08X%s%s",
        ok ? "made" : "NOT made", static_cast<unsigned long long>(create_ms), static_cast<unsigned long long>(GetTickCount64() - t0),
        k.w, k.h, k.rw, k.rh, k.hudless, k.ui, unsigned(r), ok ? "" : " why=", stage);
    // Handed over, or let go again when nobody wants it any more (Shutdown since it was asked for). Releases are
    // NVIDIA calls: made here, outside g.m, together with what Shutdown left for this thread meanwhile.
    bool first = true;
    for (;;) {
        std::vector<void*> release, release_params;
        {
            std::lock_guard<std::mutex> lock(g.m);
            if (first) {
                first = false;
                const bool wanted = g.epoch == epoch;
                if (ok && wanted) {
                    if (g.made.feature) release.push_back(g.made.feature);
                    g.made = {handle, k, bytes, std::move(hdr10)};
                } else if (handle) {
                    release.push_back(handle);
                }
                if (!ok && wanted) {
                    char buf[112];
                    snprintf(buf, sizeof(buf), "Frame Generation could not start: %s (code 0x%08X).", stage, static_cast<unsigned>(r));
                    latch(buf);
                }
            }
            release.insert(release.end(), g.orphans.begin(), g.orphans.end());
            g.orphans.clear();
            release_params.swap(g.orphan_params);
            if (release.empty() && release_params.empty()) { g.making = 0; break; }
        }
        for (void* h : release) if (rt.release_feature) reinterpret_cast<PfnRelease>(rt.release_feature)(h);
        for (void* p : release_params) if (rt.destroy_parameters) reinterpret_cast<PfnDestroyParams>(rt.destroy_parameters)(p);
    }
    g.idle_cv.notify_all();
}

// What Generate may do this frame. Ready: the feature for this frame's sizes is here. Starting: it is being made
// beside the game (asked for now, or still running); real frames only meanwhile. Failed: latched, with the reason.
enum class FeatureNow { Failed, Ready, Starting };
FeatureNow ensure_feature_locked(const FrameInfo& f, const State::InputReceipt* warm = nullptr)
{
    const bool ui = f.hudless && f.ui, ui_alpha = f.hudless && f.ui_alpha;
    // The live presenter supplies a HUD-free scene and pastes its own HUD after generation.
    // NVIDIA's HDR input is 10-bit PQ. A game can still present its real pictures in linear scRGB.
    const bool convert_hdr = f.hdr && f.format == DXGI_FORMAT_R16G16B16A16_FLOAT && !f.hudless && !f.ui && !f.ui_alpha;
    const State::FeatureKey want{f.width, f.height, warm ? warm->in.render_w : g.in_w, warm ? warm->in.render_h : g.in_h, convert_hdr ? DXGI_FORMAT_R10G10B10A2_UNORM : f.format,
                                 f.hudless ? 1u : 0u, (ui ? 1u : 0u) | (ui_alpha ? 2u : 0u), convert_hdr};
    const State::FeatureKey have{g.feat_w, g.feat_h, g.feat_rw, g.feat_rh, g.feat_format, g.feat_hudless, g.feat_ui, static_cast<bool>(g.hdr10)};
    if (g.feature && have == want) return FeatureNow::Ready;
    release_feature_locked(); // the previous one stays owned by the retired list until the graphics card is past it
    if (g.made.feature) {
        if (g.made.key == want) { // made beside the game and already run by the graphics card: usable on this frame
            g.feature = g.made.feature;
            g.feat_w = want.w;
            g.feat_h = want.h;
            g.feat_rw = want.rw;
            g.feat_rh = want.rh;
            g.feat_format = want.format;
            g.hdr10 = std::move(g.made.hdr10);
            g.feat_hudless = want.hudless;
            g.feat_ui = want.ui;
            g.need_reset = 1;
            na::vram::Set("fg_feature", g.made.vram ? g.made.vram : (256ull << 20), g.made.vram ? "NVIDIA Frame Generation (NVIDIA's estimate)"
                                                                                           : "NVIDIA Frame Generation (no estimate from NVIDIA: 256 MB assumed)");
            g.made = {};
            char d[160];
            snprintf(d, sizeof d, "%ux%u format %u from %ux%u, HUD-less %u", f.width, f.height, static_cast<unsigned>(f.format), g.in_w, g.in_h, f.hudless ? 1u : 0u);
            milestone("NVIDIA Frame Generation feature created", true, d);
            return FeatureNow::Ready;
        }
        // Made for sizes nobody asks for any more (the picture changed while it was made): never used, let go.
        g.retired.push_back({g.made.feature, {}, g.generate_calls});
        g.made = {};
    }
    if (g.making) return FeatureNow::Starting;
    if (!g.params) { // the settings object the evaluations use
        void* p = nullptr;
        int32_t r = reinterpret_cast<PfnAllocParams>(g.rt.allocate_parameters)(&p);
        if (!NA_NGX_OK(static_cast<NVSDK_NGX_Result>(r)) || !p) {
            latch("Frame Generation could not allocate its settings object.");
            return FeatureNow::Failed;
        }
        g.params = p;
    }
    if (g.rt.get_capability_parameters) {
        char why[112];
        unsigned mx = 0;
        if (!capability(g.rt.get_capability_parameters, why, sizeof why, &mx)) {
            latch(why);
            return FeatureNow::Failed;
        }
        g.max_supported = mx ? (mx > kHardMaxCount ? kHardMaxCount : mx) : 1;
    } else {
        g.max_supported = 1;
    }
    const auto& motion = warm ? warm->motion : g.motion_copy;
    const auto& depth = warm ? warm->depth : g.depth_copy;
    const uint32_t mv_format = motion ? static_cast<uint32_t>(motion->GetDesc().Format) : static_cast<uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
    const uint32_t depth_format = depth ? static_cast<uint32_t>(depth->GetDesc().Format) : static_cast<uint32_t>(DXGI_FORMAT_R32_FLOAT);
    g.making = 1;
    try {
        std::thread(make_feature, want, g.epoch, g.rt, g.device, mv_format, depth_format).detach();
    } catch (...) {
        g.making = 0;
        latch("Frame Generation could not start its own thread.");
        return FeatureNow::Failed;
    }
    return FeatureNow::Starting;
}

bool evaluate_locked(ID3D12GraphicsCommandList* list, const FrameInfo& f, ID3D12Resource* output, uint32_t count, uint32_t index)
{
    NVSDK_NGX_Parameter* p = P();
    p->Set(NVSDK_NGX_DLSSG_Parameter_Backbuffer, f.color);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MVecs, g.mvecs ? g.mvecs : g.motion_copy.Get());
    p->Set(NVSDK_NGX_DLSSG_Parameter_Depth, g.depth_copy.Get());
    p->Set(NVSDK_NGX_DLSSG_Parameter_HUDLess, f.hudless);
    p->Set(NVSDK_NGX_DLSSG_Parameter_UI, (g.feat_ui & 1u) ? f.ui : static_cast<ID3D12Resource*>(nullptr));
    p->Set(NVSDK_NGX_DLSSG_Parameter_UIAlpha, (g.feat_ui & 2u) ? f.ui_alpha : static_cast<ID3D12Resource*>(nullptr));
    if (g.feat_ui & 1u) {
        p->Set(NVSDK_NGX_DLSSG_Parameter_UISubrectBaseX, 0u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UISubrectBaseY, 0u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UISubrectWidth, f.width);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UISubrectHeight, f.height);
    }
    if (g.feat_ui & 2u) {
        p->Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseX, 0u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseY, 0u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectWidth, f.width);
        p->Set(NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectHeight, f.height);
    }
    p->Set(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, static_cast<ID3D12Resource*>(nullptr));
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, output);
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputReal, static_cast<ID3D12Resource*>(nullptr));
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, f.disable_flag); // A62: runtime veto (null = not used)
    p->Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, count);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, index);
    // Exact SL frame/viewport camera, carried with the submitted depth/MV.
    // Other adapters retain the explicit unavailable fallback pending qualification.
    static float zero[16]{};
    static float identity[16]{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
    auto& camera = g.last_in.camera;
    // Route B: the all-zero camera of the proven offline configuration, passed as a camera.
    const bool have_camera = g.last_in.camera_valid || g.last_in.camera_free;
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, static_cast<void*>(have_camera ? camera.view_to_clip : zero));
    p->Set(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, static_cast<void*>(have_camera ? camera.clip_to_view : zero));
    p->Set(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, static_cast<void*>(identity));
    p->Set(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, static_cast<void*>(have_camera ? camera.clip_to_previous : zero));
    p->Set(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, static_cast<void*>(have_camera ? camera.previous_to_clip : zero));
    p->Set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, g.last_in.jitter_x);
    p->Set(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, g.last_in.jitter_y);
    // DLSS: value * scale = render pixels. The SDK header calls DLSS-G's scale "normalised"; Route A keeps
    // that (scale / render size). Route B passes the render-pixel scale itself: with the normalised value
    // the runtime in effect ignored our motion (exact-motion pan, fg_capture_replay 2026-11-26: error 10.3
    // normalised against 1.5 in render pixels, 1.5 being the same as perfect motion). Route A is unchanged
    // because its games were never tried with the other reading.
    float rw = static_cast<float>(g.in_w ? g.in_w : 1u), rh = static_cast<float>(g.in_h ? g.in_h : 1u);
    if (g.last_in.camera_free) { rw = 1.f; rh = 1.f; }
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, g.last_in.mv_scale_x / rw);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, g.last_in.mv_scale_y / rh);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, have_camera ? camera.pinhole[0] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, have_camera ? camera.pinhole[1] : 0.f);
    // Keep the complete camera contract together. These fields are captured
    // from the same SL frame as the matrices, not from the latest camera.
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraPosX, have_camera ? camera.position[0] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraPosY, have_camera ? camera.position[1] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraPosZ, have_camera ? camera.position[2] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraUpX, have_camera ? camera.up[0] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraUpY, have_camera ? camera.up[1] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraUpZ, have_camera ? camera.up[2] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraRightX, have_camera ? camera.right[0] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraRightY, have_camera ? camera.right[1] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraRightZ, have_camera ? camera.right[2] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdX, have_camera ? camera.forward[0] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdY, have_camera ? camera.forward[1] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, have_camera ? camera.forward[2] : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraNear, have_camera ? camera.near_plane : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraFar, have_camera ? camera.far_plane : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraFOV, have_camera ? camera.fov : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, have_camera ? camera.aspect : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, f.hdr ? 1u : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_DepthInverted, g.last_in.depth_inverted ? 1u : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, have_camera ? unsigned(camera.camera_motion) : 1u);
    const bool reset = g.need_reset || g.last_in.reset || (have_camera && camera.reset);
    if (reset && index == 1) (g.last_in.reset_reason == 1 ? g.resets_cut : g.resets_other).fetch_add(1, std::memory_order_relaxed);
    if (index == 1) g.used.reset = reset ? 1u : 0u;
    p->Set(NVSDK_NGX_DLSSG_Parameter_Reset, reset ? 1u : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, have_camera ? unsigned(camera.not_game) : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_OrthoProjection, have_camera ? unsigned(camera.ortho) : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, have_camera ? camera.invalid_motion : 0.f);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecDilated, have_camera ? unsigned(camera.dilated) : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MvecJittered, g.last_in.mv_jittered ? 1u : 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, 1u); // we cannot tell the runtime about menus ourselves
    p->Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, g.last_in.mv_base_x);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY, g.last_in.mv_base_y);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, g.in_w);
    p->Set(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, g.in_h);
    p->Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, g.last_in.depth_base_x);
    p->Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY, g.last_in.depth_base_y);
    p->Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, g.in_w);
    p->Set(NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, g.in_h);
    p->Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseY, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, f.width);
    p->Set(NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight, f.height);
    // The deprecated whole-back-buffer extent too: the driver-store runtime (310.2.1) checks it
    // ("Invalid Backbuffer resource extent", fg_capture_replay 2026-11-25). Same values.
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferSubrectBaseX, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferSubrectBaseY, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferSubrectWidth, f.width);
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferSubrectHeight, f.height);
    if (f.hudless) {
        p->Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseX, 0u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseY, 0u);
        p->Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, f.width);
        p->Set(NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight, f.height);
    }
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseY, 0u);
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth, f.width);
    p->Set(NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, f.height);
    p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, static_cast<unsigned long long>(f.frame_id));
    int32_t r;
    {
        const na::diag::crumbs::Scope crumb(list, "NeuralAlias Frame Generation");
        r = reinterpret_cast<PfnEvaluate>(g.rt.evaluate_feature)(list, g.feature, g.params, nullptr);
    }
    if (!NA_NGX_OK(static_cast<NVSDK_NGX_Result>(r))) {
        char buf[112];
        snprintf(buf, sizeof(buf), "Frame Generation stopped (NVIDIA code 0x%08X).", static_cast<unsigned>(r));
        latch(buf);
        return false;
    }
    g.evaluates.fetch_add(1, std::memory_order_relaxed);
    milestone("Frame Generation evaluate recorded", true, nullptr);
    return true;
}
#endif

} // namespace

void SetRuntime(const Runtime& rt)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.rt = rt;
    bool ok = rt.create_feature && rt.evaluate_feature && rt.release_feature && rt.allocate_parameters;
    g.has_rt.store(ok ? 1u : 0u, std::memory_order_release);
}
bool HasRuntime() { return dlss::UsingFsr316() ? dlss::Fsr316GenerationAvailable() : g.has_rt.load(std::memory_order_acquire) != 0; }

bool WantsInputs()
{
    return na::settings::EffectsReady() && HasRuntime() && na::settings::Get().fg_enabled.load(std::memory_order_relaxed) != 0 &&
           !dlss::UpscalerSwitchPending() && !g.latched.load(std::memory_order_acquire) && !g.inputs_held.load(std::memory_order_acquire);
}
void HoldInputs(bool hold) { g.inputs_held.store(hold ? 1u : 0u, std::memory_order_release); }
bool InputsQuiet(uint32_t* unsubmitted)
{
    std::lock_guard<std::mutex> inputs(g.input_m);
    const uint32_t waiting = g.pending_count.load(std::memory_order_acquire);
    if (unsubmitted) *unsubmitted = waiting;
    if (waiting) return false; // recorded on a list that has not been submitted yet
    return !g.input_fence || g.input_fence->GetCompletedValue() >= g.input_fence_value; // a removed device answers UINT64_MAX
}
// DLSS | FSR 3.1: Frame Generation still has a device's worth of things made with the family in use
// (its feature or context, its copies). Shutdown lets them go.
bool Holding()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.device != nullptr || g.making || fsr316::GenerationStarting(); // a creation beside the game is still inside the library's call
}
uint64_t OfferedCount() { return g.offered.load(std::memory_order_relaxed); }
bool Latched() { return g.latched.load(std::memory_order_acquire) != 0; }
uint64_t GeneratedCount() { return g.generated.load(std::memory_order_relaxed); }
bool WaitIdle(uint32_t timeout_ms)
{
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    {
        std::unique_lock<std::mutex> lock(g.m);
        if (!g.idle_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [] { return !g.making; })) return false;
    }
    const ULONGLONG now = GetTickCount64();
    return fsr316::WaitGenerationStarted(now < until ? static_cast<uint32_t>(until - now) : 0);
}

// The copies this picture is recorded into: a set no other picture still needs. The caller holds g.input_m.
static State::InputSet& free_set_locked(const ID3D12GraphicsCommandList* list, uint64_t picture_number)
{
    State::InputSet* last = nullptr;
    for (auto& s : g.sets) {
        if (!s.depth) return s;
        bool needed = false;
        for (const auto& p : g.pending) needed = needed || (p.list && p.list != list && p.depth == s.depth && p.in.picture.ordinal != picture_number);
        needed = needed || g.ready.Any([&](const State::InputReceipt& r) { return r.depth == s.depth && r.in.picture.ordinal != picture_number; });
        if (!needed) return s;
        last = &s;
    }
    return *last; // a game further ahead than any known: the oldest rule, the newest picture wins
}

void PictureShown(const nr::GameFrame& shown)
{
    if (shown.source == nr::FrameSource::External) return;
    if (shown.ordinal < g.shown.exchange(shown.ordinal, std::memory_order_acq_rel)) { // the count began again
        std::lock_guard<std::mutex> inputs(g.input_m);
        g.ready.Clear();
    }
}

// One recorded list is no longer waited for. The caller holds g.input_m.
static void forget_receipt_locked(State::InputReceipt& p)
{
    if (!p.list) return;
    p = {};
    g.pending_list[&p - g.pending].store(nullptr, std::memory_order_release);
    g.pending_count.fetch_sub(1, std::memory_order_release);
    g.inputs_forgotten.fetch_add(1, std::memory_order_relaxed);
}

void OnCommandListReset(ID3D12GraphicsCommandList* list)
{
    if (!list || !g.pending_count.load(std::memory_order_acquire)) return;
    bool ours = false; // most resets are of lists without our copies: no lock for them
    for (const auto& p : g.pending_list) ours = ours || p.load(std::memory_order_acquire) == list;
    if (!ours) return;
    std::lock_guard<std::mutex> inputs(g.input_m);
    for (auto& p : g.pending) if (p.list == list) forget_receipt_locked(p);
}

void OnEvaluate(ID3D12GraphicsCommandList* list, const EvalInputs& in)
{
    if (!list || !in.depth || !in.motion) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (!WantsInputs()) return;
    g.offered.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> inputs(g.input_m);
    bool forgets = false; // the place found is that of a list recorded long ago and never submitted
    State::InputReceipt* const receipt = na::handover::PlaceFor(g.pending, static_cast<ID3D12CommandList*>(list), forgets);
    if (!g.device) {
        ComPtr<ID3D12Device> dev;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev)))) return;
        g.device = dev;
    }
    D3D12_RESOURCE_DESC dd = in.depth->GetDesc(), md = in.motion->GetDesc();
    uint32_t w = static_cast<uint32_t>(dd.Width), h = dd.Height;
    auto covers = [](const D3D12_RESOURCE_DESC& d, uint32_t x, uint32_t y, uint32_t rw, uint32_t rh) {
        return rw && rh && x != UINT32_MAX && y != UINT32_MAX &&
            uint64_t(x) + rw <= d.Width && uint64_t(y) + rh <= d.Height;
    };
    if (!in.mv_low_res || !covers(dd, in.depth_base_x, in.depth_base_y, in.render_w, in.render_h) ||
        !covers(md, in.mv_base_x, in.mv_base_y, in.render_w, in.render_h)) {
        g.skipped.fetch_add(1, std::memory_order_relaxed);
        g.mv_size_mismatch.store(1, std::memory_order_release); // A74 review: say so instead of "waiting"
        milestone("inputs recorded at the DLSS evaluate", false, "the motion or depth does not cover the rendering size");
        return;
    }
    g.mv_size_mismatch.store(0, std::memory_order_relaxed);
    if (!na::depth::PlaneZeroCopiesToR32F(dd.Format)) { // The team audit #2: never issue an invalid depth copy
        char buf[112];
        snprintf(buf, sizeof(buf), "Frame Generation is not available in this game yet: it uses %s depth.", na::depth::DepthKind(dd.Format));
        latch(buf);
        return;
    }
    // What was shown without Frame Generation (its menu open, a skipped picture) is not generated from any more.
    if (in.picture.ordinal > g.shown.load(std::memory_order_acquire)) g.ready.Drop(g.shown.load(std::memory_order_acquire));
    State::InputSet& set = free_set_locked(list, in.picture.ordinal);
    if (!set.depth || set.depth->GetDesc().Width != w ||
        set.depth->GetDesc().Height != h || set.motion->GetDesc().Format != md.Format ||
        set.motion->GetDesc().Width != md.Width || set.motion->GetDesc().Height != md.Height) {
        // A74 review: the previous copies may still be read by lists in flight; retire, do not free.
        if (set.depth) g.retired.push_back({nullptr, {set.depth, set.motion}, g.generate_calls + kRetireAfter});
        ComPtr<ID3D12Resource> depth_new, motion_new;
        if (!create_texture(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depth_new) ||
            !create_texture(static_cast<uint32_t>(md.Width), md.Height, md.Format, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, motion_new)) {
            latch("Frame Generation could not allocate its motion buffers.");
            return;
        }
        set.depth = depth_new;
        set.motion = motion_new;
        size_t held = 0;
        for (const auto& s : g.sets) if (s.depth) held += na::vram::SizeOf(s.depth.Get()) + na::vram::SizeOf(s.motion.Get());
        na::vram::Set("fg_inputs", held, "Frame Generation copies of the depth and motion used for reconstruction (one set for each picture on its way)");
    }
    if (forgets) {
        forget_receipt_locked(*receipt);
        milestone("room for the inputs of a new list", false, "the oldest list was recorded but never submitted; it is forgotten");
    }
    D3D12_RESOURCE_BARRIER pre[4] = {
        transition(in.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(in.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(set.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
        transition(set.motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
    pre[0].Transition.Subresource = 0; // depth plane only
    list->ResourceBarrier(4, pre);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.Type = dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = in.depth;
    src.SubresourceIndex = 0;
    dst.pResource = set.depth.Get();
    dst.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    list->CopyResource(set.motion.Get(), in.motion);
    D3D12_RESOURCE_BARRIER post[4] = {
        transition(in.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        transition(in.motion, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        transition(set.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        transition(set.motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
    post[0].Transition.Subresource = 0;
    list->ResourceBarrier(4, post);
    if (!receipt->list) g.pending_count.fetch_add(1, std::memory_order_release);
    receipt->list = list;
    g.pending_list[receipt - g.pending].store(list, std::memory_order_release);
    receipt->order = ++g.receipt_order;
    receipt->in = in;
    receipt->in.whole_grid = dd.Width == in.render_w && dd.Height == in.render_h &&
                             md.Width == in.render_w && md.Height == in.render_h;
    receipt->in.depth = receipt->in.motion = nullptr;
    receipt->in.cut_word = nullptr; // it may hold on to the measurement
    receipt->cut.Reset();
    if (in.cut_word) {
        if (!set.cut) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 16;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&set.cut));
        }
        if (set.cut && in.cut_word(list, set.cut.Get())) receipt->cut = set.cut;
    }
    receipt->depth = set.depth;
    receipt->motion = set.motion;
    g.inputs_recorded.fetch_add(1, std::memory_order_relaxed);
    {
        char d[96];
        snprintf(d, sizeof d, "%ux%u, camera %s, reset %u", in.render_w, in.render_h, in.camera_free ? "free (zero)" : (in.camera_valid ? "game" : "none"), in.reset);
        milestone("inputs recorded at the DLSS evaluate", true, d);
    }
}

void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn forward)
{
    if (!g.pending_count.load(std::memory_order_acquire)) { forward(queue, count, lists); return; }
    std::unique_lock<std::mutex> lock(g.input_m);
    bool found = false;
    for (UINT i = 0; i < count; ++i)
        for (const auto& p : g.pending) if (p.list && p.list == lists[i]) found = true;
    if (!found) { lock.unlock(); forward(queue, count, lists); return; }
    forward(queue, count, lists);
    for (UINT i = 0; i < count; ++i) for (auto& p : g.pending) {
        if (!p.list || p.list != lists[i]) continue;
        p.queue = queue;
        const uint64_t number = p.in.picture.ordinal;
        if (g.ready.Put(number, std::move(p))) g.inputs_overwritten.fetch_add(1, std::memory_order_relaxed);
        p = {};
        g.pending_list[&p - g.pending].store(nullptr, std::memory_order_release);
        g.pending_count.fetch_sub(1, std::memory_order_release);
        g.inputs_submitted.fetch_add(1, std::memory_order_relaxed);
        milestone("inputs submitted with the game's list", true, nullptr);
    }
    // Behind the list that reads and writes the input copies: when this value completes, the graphics card no
    // longer uses them (InputsQuiet). A queue that cannot be signalled leaves the copies counted as in use.
    if (!g.input_fence) {
        ComPtr<ID3D12Device> dev;
        if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&dev)))) dev->CreateFence(g.input_fence_value, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.input_fence));
    }
    ++g.input_fence_value;
    if (g.input_fence) queue->Signal(g.input_fence.Get(), g.input_fence_value);
}

uint32_t ChooseCount(float base_frame_ms, float target_fps, uint32_t max_count, uint32_t previous)
{
    // A72: NVIDIA's DLSS-G contract (Streamline DLSS-G programming guide):
    // numFramesToGenerate is between 1 and the runtime's maximum, and in
    // dynamic mode "Streamline automatically adjusts the number of generated
    // frames to align the output frame rate with the display's refresh rate
    // or a user-defined target". Generation never switches itself off while
    // enabled: the minimum is ONE generated picture per rendered frame (2x).
    // (A71's display ceiling, which produced 0 above half the refresh rate and
    // therefore cycled on and off around that point, is gone.)
    if (max_count == 0) return 0;
    if (!(base_frame_ms > 0.f) || !(target_fps > 0.f)) return 1; // rate or target unknown: 2x
    // Frames per rendered frame that align the shown rate with the target.
    float ideal = target_fps * base_frame_ms / 1000.f; // e.g. 165 Hz at 10.0 ms -> 1.65
    if (previous < 1) previous = 1;
    if (previous > max_count) previous = max_count;
    float prev_total = static_cast<float>(previous + 1);
    // Hysteresis: stay put while the ideal is within a quarter step of the current total.
    if (std::fabs(ideal - prev_total) < 0.25f) return previous;
    // A73: the shown rate lands AT OR JUST UNDER the target (round down, 5 %
    // tolerance), the way NVIDIA's Reflex cap keeps native Frame Generation
    // under the refresh rate: pictures above the refresh rate cannot be
    // shown by a fixed-rate display and with V-Sync on they queue up. The
    // minimum stays 2x (a base rate already at or above the target gets 2x
    // regardless: generation never switches itself off).
    float total = std::floor(ideal + 0.05f);
    if (total < 2.f) total = 2.f;
    uint32_t count = static_cast<uint32_t>(total) - 1;
    return count > max_count ? max_count : count;
}

void NotePaused(const char* why)
{
    // A74 review: under the same lock as every other writer of the reason,
    // and never over a latched error (opening the menu to read why Frame
    // Generation stopped must not erase the NVIDIA code it stopped with).
    std::lock_guard<std::mutex> lock(g.m);
    if (g.latched.load(std::memory_order_acquire)) return;
    if (why && *why) set_reason(why);
    g.active.store(0, std::memory_order_release);
    g.need_reset=1; // resume must not interpolate across a menu/pause gap
}

static void prepare_live_motion_locked(ID3D12GraphicsCommandList* list, const FrameInfo& f)
{
    // Route B: preserve still surfaces and attenuate subpixel noise continuously
    // (motion_prep.hpp). Without typed UAV stores for the motion format, the copy goes as it is.
    g.mvecs = nullptr;
    g.used = {};
    if (g.last_in.camera_free && g.motion_copy) {
        if (ID3D12Resource* old = g.prep.Filled()) {
            const auto a = old->GetDesc(), b = g.motion_copy->GetDesc();
            if (a.Width != b.Width || a.Height != b.Height || a.Format != b.Format) {
                g.retired.push_back({nullptr, {g.prep.Filled(), g.prep.ForFg()}, g.generate_calls + kRetireAfter});
                g.prep.Release();
            }
        }
        const auto grid = g.motion_copy->GetDesc();
        const float display_scale_x = g.last_in.mv_scale_x * float(f.width) / float(grid.Width);
        const float display_scale_y = g.last_in.mv_scale_y * float(f.height) / float(grid.Height);
        if (g.prep.Record(list, g.device.Get(), g.motion_copy.Get(), display_scale_x, display_scale_y, 1.0f,
                          static_cast<uint32_t>(g.generate_calls % MotionPrep::kPages))) {
            g.mvecs = g.prep.ForFg();
            g.used.filled = g.prep.Filled();
            g.used.mv_scale_x = g.last_in.mv_scale_x;
            g.used.mv_scale_y = g.last_in.mv_scale_y;
            g.used.frame_id = f.frame_id;
            milestone("motion prepared for Frame Generation (stationary zeros preserved, continuous subpixel guide)", true, nullptr);
        } else {
            milestone("motion prepared for Frame Generation (stationary zeros preserved, continuous subpixel guide)", false, "typed UAV stores of the motion format are not supported, or no memory; the motion goes as measured");
        }
    }
}

// Only prepare the NVIDIA feature. No picture, interpolation, retirement or consumption
// of the input receipt. Generate still checks the actual frame and adopts a matching key.
void PrepareDuringSearch(ID3D12Device* device, const FrameInfo& f)
{
#if defined(NA_HAVE_NGX_SDK)
    if (!device || !f.queue || !f.submitted_scene || f.picture.source == nr::FrameSource::External ||
        !settings::EffectsReady() || !settings::Get().fg_enabled.load(std::memory_order_relaxed) ||
        dlss::UpscalerSwitchPending() || dlss::UsingFsr316()) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.making || g.feature || g.made.feature || g.latched.load() || !HasRuntime()) return;
    State::InputReceipt snapshot;
    {
        std::lock_guard<std::mutex> inputs(g.input_m);
        const State::InputReceipt* ready = g.ready.Find(f.picture.ordinal);
        if (!ready || g.device.Get() != device || ready->queue.Get() != f.queue ||
            !ready->motion || !ready->depth || g.inputs_held.load()) return;
        snapshot = *ready;
    }
    const auto match = MatchInputs(f, snapshot.in);
    if ((match != InputMatch::Exact && match != InputMatch::ScaledScene) ||
        (!snapshot.in.camera_free && !snapshot.in.camera_valid)) return;
    if (ensure_feature_locked(f, &snapshot) == FeatureNow::Starting)
        na::eventlog::Emit("fg_feature", "preparing during HUD validation, frame=%llu", static_cast<unsigned long long>(f.picture.ordinal));
#else
    (void)device; (void)f;
#endif
}

uint32_t Generate(ID3D12GraphicsCommandList* list, ID3D12Device* device, const FrameInfo& f,
                  ID3D12Resource* const* outputs, uint32_t capacity)
{
    const na::settings::Settings& st = na::settings::Get();
    if (!na::settings::EffectsReady() || !st.fg_enabled.load(std::memory_order_relaxed) || dlss::UpscalerSwitchPending()) {
        g.active.store(0, std::memory_order_release);
        return 0;
    }
    std::lock_guard<std::mutex> lock(g.m);
    g.real_frames.fetch_add(1, std::memory_order_relaxed);
    ++g.generate_calls;
    drain_retired_locked(false); // A74 review: what the GPU can no longer be using
    if (!list || !device || !f.color || !outputs || !capacity) { g.skipped.fetch_add(1, std::memory_order_relaxed); return 0; }
    const bool fsr = dlss::UsingFsr316();
    if (!HasRuntime()) { set_reason(fsr ? "FSR Frame Generation needs a supported device and the 3.1.6 frame-generation provider." : "Frame Generation is waiting for the DLSS connection."); g.skipped.fetch_add(1, std::memory_order_relaxed); return 0; }
    if (g.latched.load(std::memory_order_acquire)) { g.skipped.fetch_add(1, std::memory_order_relaxed); return 0; }
    if (!g.device) g.device = device;
    bool others = false; // inputs are waiting, but none of this picture
    {
        std::lock_guard<std::mutex> inputs(g.input_m);
        // The inputs of the picture being shown. What belongs to an earlier one is too late.
        State::InputReceipt ready;
        g.inputs_fresh = g.ready.Take(f.picture.ordinal, ready) ? 1u : 0u;
        others = !g.inputs_fresh && g.ready.Size();
        if (f.picture.source != nr::FrameSource::External) g.ready.Drop(f.picture.ordinal);
        if (g.inputs_fresh) {
            if (ready.queue.Get() != f.queue) {
                latch("Frame Generation stopped: its inputs came from another queue.");
                return 0;
            }
            if (g.depth_copy != ready.depth || g.motion_copy != ready.motion) {
                // Another set of the same kind is only the next picture's. Another size or format starts over.
                const auto same = [](ID3D12Resource* a, ID3D12Resource* b) {
                    if (!a || !b) return false;
                    const D3D12_RESOURCE_DESC x = a->GetDesc(), y = b->GetDesc();
                    return x.Width == y.Width && x.Height == y.Height && x.Format == y.Format;
                };
                if (!same(g.depth_copy.Get(), ready.depth.Get()) || !same(g.motion_copy.Get(), ready.motion.Get())) g.need_reset = 1;
                if (g.depth_copy) g.retired.push_back({nullptr, {g.depth_copy, g.motion_copy}, g.generate_calls + kRetireAfter});
            }
            g.depth_copy = ready.depth; g.motion_copy = ready.motion;
            g.cut_copy = ready.cut;
            g.in_w = ready.in.render_w;
            g.in_h = ready.in.render_h;
            g.motion_format = g.motion_copy->GetDesc().Format;
            g.last_in = ready.in;
            referee::RestartWhy why{};
            if (history::Due(g.history_read, f.picture, &why)) {
                g.need_reset = 1; // until a picture has been made with it
                g.last_in.reset = 1;
                g.last_in.reset_reason = why == referee::RestartWhy::SceneCut || why == referee::RestartWhy::SceneChanged ? 1u : 2u;
            }
            if (g.last_in.camera_jump && g.camera_jumps.Counts(GetTickCount64(), f.frame_id) && !g.last_in.reset) {
                g.need_reset = 1;
                g.last_in.reset = 1;
                g.last_in.reset_reason = 1;
                const uint64_t n = ++g.camera_cuts;
                if (n <= 8 || n % 64 == 0)
                    na::eventlog::Emit("fg_cut", "by=camera frame=%llu times=%llu why=\"the game's camera jumped: nothing is generated across it\"",
                                       static_cast<unsigned long long>(f.frame_id), static_cast<unsigned long long>(n));
            }
            g.have_inputs = 1;
        }
    }
    if (!g.inputs_fresh) g.cut_copy.Reset();
    if (!g.have_inputs) {
        if (g.mv_size_mismatch.load(std::memory_order_acquire))
            set_reason("Frame Generation is not available in this game: its motion vectors are not at the rendering size (output-size motion vectors are not supported yet).");
        else
            set_reason(fsr ? "Waiting for depth and motion from the first FSR frame." : "Waiting for the game's first DLSS frame.");
        g.active.store(0, std::memory_order_release);
        g.skipped.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (!g.inputs_fresh) {
        g.missing_inputs.fetch_add(1, std::memory_order_relaxed);
        // Menus, videos, loading screens: the game did not draw through DLSS
        // for this frame, so there is no motion to interpolate with.
        set_reason(others ? "Frame Generation is waiting for depth and motion from this exact displayed picture." :
                   fsr ? "Frame Generation is paused while FSR waits for a new scene frame." :
                         "Frame Generation is paused: the game is not drawing through DLSS right now (menus, videos).");
        g.active.store(0, std::memory_order_release);
        g.need_reset = 1;
        g.last_count = 0;
        g.skipped.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    g.inputs_fresh = 0;
    const auto match = MatchInputs(f, g.last_in);
    const bool changed = g.scene_w != g.last_in.out_w || g.scene_h != g.last_in.out_h ||
                         g.display_w != f.width || g.display_h != f.height;
    {
        const unsigned bit = 1u << static_cast<unsigned>(match);
        if (!(g.logged_matches & bit)) {
            g.logged_matches |= bit;
            na::eventlog::Emit("fg_inputs", "%s picture=%u/%llu inputs=%u/%llu grid=%ux%u scene=%ux%u display=%ux%u submitted=%u whole_grid=%u",
                match == InputMatch::Exact ? "matching picture" :
                match == InputMatch::ScaledScene ? "scaled scene accepted" : match == InputMatch::WrongFrame ? "frame mismatch" : "size rejected",
                static_cast<unsigned>(f.picture.source), static_cast<unsigned long long>(f.picture.ordinal),
                static_cast<unsigned>(g.last_in.picture.source), static_cast<unsigned long long>(g.last_in.picture.ordinal),
                g.last_in.render_w, g.last_in.render_h, g.last_in.out_w, g.last_in.out_h, f.width, f.height,
                f.submitted_scene ? 1u : 0u, g.last_in.whole_grid ? 1u : 0u);
        }
    }
    if (match == InputMatch::WrongFrame || match == InputMatch::WrongSize) {
        g.need_reset = 1;
        g.last_count = 0;
        g.active.store(0);
        g.skipped.fetch_add(1);
        g.missing_inputs.fetch_add(1);
        set_reason(match == InputMatch::WrongFrame ?
            "Frame Generation is waiting for depth and motion from this exact displayed picture." :
            "Frame Generation needs the complete scene at a size that matches the displayed picture.");
        return 0;
    }
    if (changed) {
        // A change of reconstruction size can keep the same render grid
        // and textures. Never interpolate across the old color mapping.
        g.scene_w = g.last_in.out_w; g.scene_h = g.last_in.out_h;
        g.display_w = f.width; g.display_h = f.height;
        g.need_reset = 1;
        g.last_count = 0;
        g.logged_matches = 1u << static_cast<unsigned>(match);
    }
    // The team audit #3: DLSS-G needs the real camera. Never feed zero (singular)
    // matrices / zero near-far-FOV; without a validated camera, do not generate.
    if (!g.last_in.camera_valid && !g.last_in.camera_free) {
        g.need_reset = 1; g.active.store(0); g.skipped.fetch_add(1);
        set_reason("Frame Generation is paused: the game's camera is not available for this frame.");
        return 0;
    }
    if (fsr) {
        prepare_live_motion_locked(list, f);
        bool show = false;
        const char* why = nullptr;
        const bool reset = g.need_reset || g.last_in.reset;
        auto* motion = g.mvecs ? g.mvecs : g.motion_copy.Get();
        const bool ok = g.fsr.Record(device, list, f, g.last_in, g.depth_copy.Get(), motion,
                                     outputs[0], reset, &show, &why);
        g.used.reset = show ? 0u : 1u;
        set_reason(why);
        g.need_reset = !ok;
        g.last_count = show ? 1u : 0u;
        g.active.store(show ? 1u : 0u, std::memory_order_release);
        if (ok) {
            g.evaluates.fetch_add(1);
            g.feat_w = f.width; g.feat_h = f.height; g.max_supported = 1;
        }
        if (show) g.generated.fetch_add(1);
        else g.skipped.fetch_add(1);
        return g.last_count;
    }
#if defined(NA_HAVE_NGX_SDK)
    const FeatureNow feature = ensure_feature_locked(f);
    if (feature != FeatureNow::Ready) {
        if (feature == FeatureNow::Starting) { // NVIDIA is making it beside the game: this frame is shown as it is
            set_reason("Frame Generation is starting; real frames are shown meanwhile.");
            g.active.store(0, std::memory_order_release);
            g.skipped.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    }
    // The history holds the picture before this one, or it starts again (FSR 3.1 checks the same itself). A picture may
    // have been skipped at a level switch, or shown without Frame Generation being asked.
    if (!na::handover::GoesOn(g.last_frame_id, f.frame_id)) g.need_reset = 1;
    prepare_live_motion_locked(list, f);
    uint32_t mult = st.fg_multiplier.load(std::memory_order_relaxed);
    if (mult < 2) mult = 2;
    if (mult > 6) mult = 6;
    uint32_t max_count = mult - 1;
    if (max_count > g.max_supported) max_count = g.max_supported;
    if (max_count > capacity) max_count = capacity;
    uint32_t count = max_count;
    float target = static_cast<float>(st.fg_target_fps.load(std::memory_order_relaxed));
    if (target <= 0.f) target = f.display_hz;
    g.target_fps.store(target);
    if (st.fg_mode.load(std::memory_order_relaxed) == 1) {
        count = ChooseCount(f.base_frame_ms, target, max_count, g.last_count);
    }
    // A72: no ceiling here. As in NVIDIA's own integration, every enabled
    // frame gets its pictures (Fixed: exactly the multiplier; Dynamic: at
    // least 2x, more to reach the target). What the display can show is the
    // game's V-Sync setting's business, exactly as for a native title:
    // V-Sync off tears above the refresh rate, V-Sync on queues and paces.
    if (count < 1) count = 1;
    FrameInfo input = f;
    const uint32_t page = static_cast<uint32_t>(g.generate_calls % Hdr10::kPages);
    if (g.hdr10) {
        g.hdr10->Encode(list, f.color, page);
        input.color = g.hdr10->Input();
        input.format = DXGI_FORMAT_R10G10B10A2_UNORM;
    }
    // VARIANT: fg/nothing-shown-on-a-restart. A new history knows one picture, and nothing lies between it and the one
    // before: NVIDIA's part is given it, and the player sees the game's own picture (as FSR 3.1 does by itself).
    if (!na::handover::ShowsGenerated(g.need_reset != 0, g.last_in.reset != 0, g.last_in.camera_valid, g.last_in.camera.reset)) {
        if (!evaluate_locked(list, input, g.hdr10 ? g.hdr10->Output() : outputs[0], 1, 1)) { g.used = {}; return 0; }
        g.need_reset = 0;
        g.last_frame_id = f.frame_id;
        g.last_count = count; // Dynamic goes on from its choice
        g.skipped.fetch_add(1, std::memory_order_relaxed);
        g.active.store(1, std::memory_order_release);
        set_reason("Frame Generation starts over: this picture is shown as the game drew it.");
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        ID3D12Resource* out = g.hdr10 ? g.hdr10->Output() : outputs[i];
        if (!evaluate_locked(list, input, out, count, i + 1)) { if (!i) g.used = {}; return i; }
        if (g.hdr10) g.hdr10->Decode(list, outputs[i], page, i);
    }
    g.need_reset=0;
    g.last_frame_id = f.frame_id;
    g.last_count = count;
    g.generated.fetch_add(count, std::memory_order_relaxed);
    g.active.store(1, std::memory_order_release);
    set_reason(f.hdr ? "Frame Generation is active (HDR)." : "Frame Generation is active.");
    return count;
#else
    (void)capacity;
    latch("Frame Generation needs a build with the NVIDIA SDK.");
    return 0;
#endif
}

ComPtr<ID3D12Resource> CutWord()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.cut_copy;
}

UsedMotion LastUsedMotion()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.used;
}

Stats GetStats()
{
    Stats s{};
    const na::settings::Settings& st = na::settings::Get();
    s.runtime_present = HasRuntime() ? 1u : 0u;
    s.enabled = st.fg_enabled.load(std::memory_order_relaxed);
    s.active = g.active.load(std::memory_order_acquire);
    s.latched_off = g.latched.load(std::memory_order_acquire);
    s.mode = dlss::UsingFsr316() ? 0u : st.fg_mode.load(std::memory_order_relaxed);
    s.multiplier = dlss::UsingFsr316() ? 2u : st.fg_multiplier.load(std::memory_order_relaxed);
    s.evaluates = g.evaluates.load(std::memory_order_relaxed);
    s.generated = g.generated.load(std::memory_order_relaxed);
    s.real_frames = g.real_frames.load(std::memory_order_relaxed);
    s.skipped = g.skipped.load(std::memory_order_relaxed);
    s.inputs_recorded = g.inputs_recorded.load(); s.inputs_submitted = g.inputs_submitted.load();
    s.inputs_overwritten = g.inputs_overwritten.load(); s.missing_inputs = g.missing_inputs.load();
    s.inputs_forgotten = g.inputs_forgotten.load();
    s.target_fps = g.target_fps.load();
    s.resets_cut = g.resets_cut.load();
    s.resets_other = g.resets_other.load();
    if (g.m.try_lock()) {
        s.max_supported = g.max_supported;
        s.last_count = g.last_count;
        s.width = g.feat_w;
        s.height = g.feat_h;
        strncpy_s(s.reason, g.reason, _TRUNCATE);
        g.m.unlock();
    } else {
        strncpy_s(s.reason, "Frame Generation is busy.", _TRUNCATE);
    }
    if (!s.enabled) strncpy_s(s.reason, "Frame Generation is off.", _TRUNCATE);
    return s;
}

void SetRuntimeFolder(const wchar_t* folder)
{
    std::lock_guard<std::mutex> lock(g.file_m);
    wcsncpy_s(g.folder, folder ? folder : L"", _TRUNCATE);
    size_t n = wcslen(g.folder);
    while (n && (g.folder[n - 1] == L'\\' || g.folder[n - 1] == L'/')) g.folder[--n] = 0;
}

RuntimeFile GetRuntimeFile()
{
    if (dlss::UsingFsr316()) return fsr316::GenerationFile();
    std::lock_guard<std::mutex> lock(g.file_m);
    return g.file;
}

bool Available(char* reason, size_t reason_size)
{
    if (!reason || !reason_size) return false;
    reason[0] = 0;
    // The menu asks this on every frame it is open. g.m is the lock the game's drawing thread takes each
    // frame: it is held here only to read our own state, never while NVIDIA's runtime or the provider is
    // asked (that question held the game's frame for as long as the answer took).
    void* get_capability_parameters = nullptr;
    {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched.load(std::memory_order_acquire)) { strncpy_s(reason, reason_size, g.reason, _TRUNCATE); return false; }
#if defined(NA_HAVE_NGX_SDK)
        get_capability_parameters = g.rt.get_capability_parameters;
#endif
    }
    (void)get_capability_parameters;
    if (dlss::UsingFsr316()) {
        const bool available = dlss::Fsr316GenerationAvailable();
        snprintf(reason, reason_size, "%s", available ? "FSR Frame Generation is available." :
                 "FSR Frame Generation needs a supported device and the bundled 3.1.6 frame-generation provider.");
        return available;
    }
#if defined(NA_HAVE_NGX_SDK)
    if (!HasRuntime()) {
        if (!check_folder_file(reason, reason_size)) return false;
        snprintf(reason, reason_size, "Frame Generation is waiting for DLSS to start (it starts with the first DLAA frame).");
        return false;
    }
    return capability(get_capability_parameters, reason, reason_size, nullptr);
#else
    snprintf(reason, reason_size, "This build has no NVIDIA Frame Generation support.");
    return false;
#endif
}

void SubmittedGeneration(ID3D12GraphicsCommandList* list, ID3D12Fence* fence, uint64_t value)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.fsr.Submitted(list, fence, value);
}

void ResetLatch()
{
    std::lock_guard<std::mutex> lock(g.m);
    g.latched.store(0, std::memory_order_release);
    g.need_reset = 1;
    g.fsr.Retry();
    set_reason("Frame Generation is starting.");
}

void SetLiveChoice(uint32_t generated)
{
    na::settings::Settings& st = na::settings::Get();
    if (generated > na::fglive::kMaxGeneratedThisBuild) generated = na::fglive::kMaxGeneratedThisBuild;
    if (generated) { st.fg_mode.store(0); st.fg_multiplier.store(generated + 1); ResetLatch(); }
    st.fg_enabled.store(generated ? 1u : 0u);
    na::settings::Save();
    na::eventlog::Emit("fg_live", "menu: Frame Generation %s", na::fglive::ChoiceLabel(generated));
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(g.m);
    std::lock_guard<std::mutex> inputs(g.input_m);
    if (!g.fsr.Shutdown()) return; // another chain may still own an FSR submission
    ++g.epoch; // a creation still running beside the game is not taken over: its thread lets the feature go itself
    release_feature_locked();
    if (g.made.feature) { g.retired.push_back({g.made.feature, {}, 0}); g.made = {}; } // made, never used
    drain_retired_locked(true); // the caller (presenter resize / stop) has waited for the GPU
    if (g.params && g.making) g.orphan_params.push_back(g.params); // no second call into NVIDIA while it creates
    else if (g.params && g.rt.destroy_parameters) reinterpret_cast<PfnDestroyParams>(g.rt.destroy_parameters)(g.params);
    g.params = nullptr;
    g.depth_copy.Reset();
    g.cut_copy.Reset();
    g.motion_copy.Reset();
    g.prep.Release();
    g.mvecs = nullptr;
    g.used = {};
    for (auto& s : g.sets) s = {};
    na::vram::Set("fg_inputs", 0, "Frame Generation is off or the picture size changed: its depth and motion copies are released");
    for (auto& p : g.pending) p = {};
    for (auto& p : g.pending_list) p.store(nullptr, std::memory_order_release);
    g.ready.Clear();
    g.pending_count.store(0);
    g.input_fence.Reset();
    g.input_fence_value = 0;
    g.device.Reset();
    g.have_inputs = 0;
    g.inputs_fresh = 0;
    g.last_frame_id = UINT64_MAX;
    g.in_w = g.in_h = 0;
    g.scene_w = g.scene_h = g.display_w = g.display_h = g.logged_matches = 0;
    g.feat_w = g.feat_h = g.feat_rw = g.feat_rh = 0;
    g.feat_format = DXGI_FORMAT_UNKNOWN;
    g.feat_hudless = 0;
    g.feat_ui = 0;
    g.last_count = 0;
    g.active.store(0, std::memory_order_release);
}

} // namespace na::fg
