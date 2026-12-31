#include "core/asked_for.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/screen_colour.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/gpu/services.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/host_boot/process_log.hpp"
#include "host_dx12/gpu/mem_alloc.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"
#include "host_dx12/capture/scene_blend.hpp"
#include "host_dx12/diag/dred.hpp"
#include "host_dx12/native_present/size_spoof.hpp"
#include "host_dx12/native_present/front.hpp"
#include "host_dx12/native_present/size_probe.hpp"
#include "host_dx12/native_present/resize_loop.hpp"
#include "host_dx12/native_present/told_size.hpp"
#include "host_dx12/native_present/size_controller.hpp"
#include "host_dx12/native_present/small_window.hpp"
#include "core/door.hpp"
#include "core/first_setup.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/native_present/input_map.hpp"
#include "host_dx12/native_present/fullscreen_gate.hpp"
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include "host_dx12/gpu/recordings.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/overlay/overlay.hpp"
#include "host_dx12/overlay/input_handover.hpp"
#include "core/gamepad/pad_reader.hpp"
#include "host_dx12/overlay/present_queues.hpp"
#include "host_dx12/overlay/submission_tracking.hpp"
#include "host_dx12/overlay/usage_sampler.hpp"
#include "host_dx12/overlay/dlss_debug.hpp"
#include "host_dx12/overlay/menu_textures.hpp"
#include "host_dx12/overlay/glass/glass_bridge.hpp"
#include "host_dx12/game_msaa.hpp"
#include "host_dx12/overlay/glass/glass_menu.hpp"
#include "host_dx12/overlay/lens_gate.hpp"
#include "core/cursor_clip.hpp"
#include "host_dx12/native_present/size_ladder.hpp"
#include "host_dx12/native_present/refusal_guard.hpp"
#include "core/home_key.hpp"
#include "host_dx12/overlay/looking_glass.hpp"
#include "host_dx12/overlay/screen_notice.hpp"
#include "host_dx12/on12/d3d11_on12.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/native11/textures.hpp"
#include "host_dx12/native_d3d11/live_dlaa.hpp"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <Xinput.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <vector>

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#include "host_dx12/capture/frame_capture.hpp"
#include "host_dx12/capture/j2_capture.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/upscalers/ffx_intercept.hpp"
#include "host_dx12/upscalers/xess_intercept.hpp"
#include "host_dx12/color/color_space.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/fg/preset_profile.hpp"
#include "host_dx12/hooking/nested_submission.hpp"
#include "host_dx12/hooking/variant_registry.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/diag/gpu_timing.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/nr/nr_controls.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/j2/full_hud12.hpp"
#include "host_dx12/j2/late_overlays12.hpp"
#include "host_dx12/j2/native_hud.hpp"
#include "host_dx12/j2/hud_unblend.hpp"
#include "host_dx12/j2/projection_window.hpp"
#include "host_dx12/scale/live_driver.hpp"
#include "host_dx12/scale/native_control.hpp"
#include "host_dx12/scale/settings_read_hook.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/native11/depth_direction.hpp"
#include "host_dx12/overlay/menu.hpp"
#include "host_dx12/overlay/na_style.hpp"
#include "host_dx12/overlay/sharpness_preview.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/overlay/freeze_watchdog.hpp"
#include "host_dx12/overlay/window_stretch.hpp"
#include "host_dx12/nr/queue_trace.hpp"
#include <ctime>
#include "host_dx12/settings.hpp"
#include "core/anisotropic_auto.hpp"
#include "core/small_table.hpp"
#include "core/stall_watch.hpp"
#include "host_dx12/host_boot/session.hpp"
#include "host_dx12/host_boot/host_boot.hpp"
#include "host_dx12/latency/nvidia_latency.hpp"
#include "host_dx12/latency/pcl_stats.hpp"

using Microsoft::WRL::ComPtr;

namespace na::overlay {
namespace {

constexpr uint32_t kSwapReleaseSlot = 2;          // IUnknown::Release on the swap chain (A71: same-window replacement)
constexpr uint32_t kSwapPresentSlot = 8;
constexpr uint32_t kSwapGetBufferSlot = 9;        // IDXGISwapChain::GetBuffer (A59 presenter)
constexpr uint32_t kSwapGetDeviceSlot = 7;        // IDXGIDeviceSubObject::GetDevice (DX11 bridge: the game's D3D11 device)
constexpr uint32_t kSwapResizeBuffersSlot = 13;
constexpr uint32_t kSwapResizeTargetSlot = 14;
constexpr uint32_t kSwapSetFullscreenStateSlot = 10; // IDXGISwapChain::SetFullscreenState
constexpr uint32_t kSwapGetFullscreenStateSlot = 11; // IDXGISwapChain::GetFullscreenState (fullscreen gate test)
constexpr uint32_t kSwap1Present1Slot = 22;
constexpr uint32_t kSwapGetDescSlot = 12;   // IDXGISwapChain::GetDesc (render-small size spoof)
constexpr uint32_t kSwap1GetDesc1Slot = 18; // IDXGISwapChain1::GetDesc1
constexpr uint32_t kSwap1GetFullscreenDescSlot = 19; // IDXGISwapChain1::GetFullscreenDesc
constexpr uint32_t kSwap2SetMaxLatencySlot = 31;  // IDXGISwapChain2::SetMaximumFrameLatency (A62)
constexpr uint32_t kSwap2GetMaxLatencySlot = 32;  // IDXGISwapChain2::GetMaximumFrameLatency (A62)
constexpr uint32_t kSwap2GetLatencyObjectSlot = 33;
constexpr uint32_t kSwap3GetIndexSlot = 36;       // IDXGISwapChain3::GetCurrentBackBufferIndex (A59)
constexpr uint32_t kSwap3SetColorSpace1Slot = 38; // IDXGISwapChain3::SetColorSpace1
constexpr uint32_t kSwap3ResizeBuffers1Slot = 39; // IDXGISwapChain3::ResizeBuffers1 (A59)
constexpr uint32_t kQueueExecuteSlot = 10;
// IDXGIFactory / IDXGIFactory2 swap-chain creation (shared factory vtable): for D3D12
// the "device" argument is the command queue the swap chain presents from.
constexpr uint32_t kFactoryCreateSwapChainSlot = 10;
constexpr uint32_t kFactory2CreateForHwndSlot = 15;
constexpr uint32_t kFactory2CreateForCoreWindowSlot = 16;
constexpr uint32_t kFactory2CreateForCompositionSlot = 24;
constexpr uint32_t kSrvHeapSize = 96; // the earlier menu's font images, plus the glass menu's (about a dozen)

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT,
                                               const DXGI_PRESENT_PARAMETERS*);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT,
                                             DXGI_FORMAT, UINT);
using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
using Resize1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                              const UINT*, IUnknown* const*);
using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using GetIndexFn = UINT(STDMETHODCALLTYPE*)(IDXGISwapChain3*);
using SetMaxLatencyFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain2*, UINT);
using GetMaxLatencyFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain2*, UINT*);
using GetLatencyObjectFn = HANDLE(STDMETHODCALLTYPE*)(IDXGISwapChain2*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT,
                                           ID3D12CommandList* const*);
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using SetColorSpaceFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(IUnknown*);
ReleaseFn g_orig_release = nullptr;          // A71
thread_local bool t_in_our_release = false;  // A71: our own Release calls inside the detour pass straight through
std::atomic<uint32_t> g_chain_gone{0};       // A71: chains observed destroyed (final Release)
PresentFn g_orig_present = nullptr;
Present1Fn g_orig_present1 = nullptr;
ResizeFn g_orig_resize = nullptr;
ResizeTargetFn g_orig_resize_target = nullptr;
Resize1Fn g_orig_resize1 = nullptr;
GetBufferFn g_orig_get_buffer = nullptr;
GetIndexFn g_orig_get_index = nullptr;
SetMaxLatencyFn g_orig_set_max_latency = nullptr;
GetMaxLatencyFn g_orig_get_max_latency = nullptr;
GetLatencyObjectFn g_orig_get_latency_object = nullptr;
std::atomic<uintptr_t> g_game_latency_handle{0}, g_present_queue_identity{0};
std::atomic<uint64_t> g_present_returns{0};
std::atomic<DWORD> g_present_caller{0};
std::atomic<HRESULT> g_present_result{S_OK};
std::atomic<UINT> g_game_max_latency{0}; // what the game asked for (A62), reported back to it unchanged
ExecuteFn g_orig_execute = nullptr;
using QueueSyncFn=HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*,ID3D12Fence*,UINT64);
QueueSyncFn g_trace_signal=nullptr,g_trace_wait=nullptr;
SetColorSpaceFn g_orig_set_color_space = nullptr;

// Internal reads bypass only OUR virtual backbuffer substitution. They must
// still dispatch through the actual COM object's vtable: a Streamline wrapper
// is not a native DXGI object and cannot be passed to the dummy-chain trampoline.
thread_local unsigned t_native_buffer_read=0;
struct NativeBufferRead {
    NativeBufferRead(){++t_native_buffer_read;}
    ~NativeBufferRead(){--t_native_buffer_read;}
};
HRESULT real_get_buffer(IDXGISwapChain* sc, UINT i, REFIID riid, void** out)
{
    NativeBufferRead scope;
    return sc->GetBuffer(i, riid, out);
}
// The swap chain's D3D12 device; for a DX11 game on our 11on12 device, the D3D12 device behind it.
HRESULT swapchain_d3d12_device(IDXGISwapChain* sc, ComPtr<ID3D12Device>& out)
{
    HRESULT hr = sc->GetDevice(IID_PPV_ARGS(&out));
    if (SUCCEEDED(hr)) return hr;
    out.Attach(na::on12::DeviceForSwapchain(sc));
    return out ? S_OK : hr;
}
UINT real_index(IDXGISwapChain* sc)
{
    if(!sc)return 0xFFFFFFFFu;
    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return 0xFFFFFFFFu;
    NativeBufferRead scope;
    return sc3->GetCurrentBackBufferIndex();
}
std::atomic<int> g_color_space{DXGI_COLOR_SPACE_CUSTOM}; // last SetColorSpace1 on the game's chain
std::atomic<uint32_t> g_presented_format{0}; // the proxied chain's buffer format at its last present (status line)
XInputGetStateFn g_orig_xinput[3] = {};
std::atomic<XInputGetStateFn> g_menu_xinput{nullptr};
std::atomic<HWND> g_pad_hwnd{nullptr}; // the game window, for the held Select (read on the controller thread)

std::atomic<ID3D12CommandQueue*> g_direct_queue{nullptr};

// The queue each swap chain was created with. The menu (and anything else that
// writes the back buffer at Present) must use THIS queue: Present executes on it,
// so commands submitted there right before Present are ordered after everything
// the presenter queued (Streamline DLSS Frame Generation writes the generated frame
// and waits on this queue before presenting). g_direct_queue is only "the last
// direct queue that submitted", which in a two-queue game with native Frame
// Generation (Phantom Blade Zero) is often not the presenting queue: the menu then
// wrote the back buffer unsynchronised with FG and the GPU faulted.
struct SwapQueue { void* sc = nullptr; PresentQueues queues; int color_space=DXGI_COLOR_SPACE_CUSTOM; bool on12_owned=false; };
std::mutex g_swap_queue_m;
SwapQueue g_swap_queues[8];
na::SmallTable<8> g_swap_queue_places;
SwapQueue& new_swap_queue_locked() { return g_swap_queues[g_swap_queue_places.Take([](size_t i) { return !g_swap_queues[i].sc; })]; }
std::atomic<uint32_t> g_swap_queue_hits{0}, g_swap_queue_misses{0}, g_swap_queues_recorded{0}, g_swap_queue_observed{0};
std::atomic<uint32_t> g_swap_queue_on12_recovered{0};
std::atomic<uintptr_t> g_last_present_queue{0};
// Where a slow Present goes (DX11 bridge menu probe, 2026-11-09: ~200 ms frames only with the menu
// open): our own present work (on_present) vs the original Present, per 5-second status window.
struct PresentTiming { std::atomic<uint64_t> n{0}, ours_us{0}, ours_max{0}, orig_us{0}, orig_max{0}; };
PresentTiming g_present_timing[2]; // [0] menu closed, [1] menu open
struct DeferredTiming { std::atomic<uint64_t> n{0}, flush{0}, lock{0}, boundary{0}; };
DeferredTiming g_deferred_timing;
uint64_t qpc_us()
{
    static const double f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return 1e6 / double(q.QuadPart); }();
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return static_cast<uint64_t>(double(t.QuadPart) * f);
}
// The game thread's own work per frame (GameWorkClock, beside the Present hooks).
std::atomic<uint64_t> g_game_exit_us{0};
std::atomic<uint32_t> g_game_work_us{0};
void note_present_timing(bool open, uint64_t ours, uint64_t orig)
{
    auto& t = g_present_timing[open ? 1 : 0];
    t.n.fetch_add(1); t.ours_us.fetch_add(ours); t.orig_us.fetch_add(orig);
    uint64_t m = t.ours_max.load(); while (ours > m && !t.ours_max.compare_exchange_weak(m, ours)) {}
    m = t.orig_max.load(); while (orig > m && !t.orig_max.compare_exchange_weak(m, orig)) {}
}

// The chain whose picture we show the menu on: its colour space is the one that counts. A launcher's or a video's
// chain that calls SetColorSpace1 beside it must not turn the game's picture from HDR to SDR or back.
std::atomic<void*> g_shown_chain{nullptr};
void adopt_chain(void* swapchain)
{
    if (g_shown_chain.exchange(swapchain, std::memory_order_acq_rel) == swapchain || !swapchain) return;
    std::lock_guard<std::mutex> lk(g_swap_queue_m);
    for (const auto& e : g_swap_queues)
        if (e.sc == swapchain) g_color_space.store(e.color_space, std::memory_order_release); // what this one said itself
}
// found_later: the queue of a chain that has long been presenting; what it said about its colours stays.
void store_swapchain_queue(ID3D12CommandQueue* queue, void* swapchain, bool on12_owned = false, bool found_later = false)
{
    std::lock_guard<std::mutex> lk(g_swap_queue_m);
    for (auto& e : g_swap_queues)
        if (e.sc == swapchain) { e.queues.Created(queue); if(!found_later) e.color_space=DXGI_COLOR_SPACE_CUSTOM; e.on12_owned=on12_owned; g_swap_queues_recorded.fetch_add(1); return; } // address reused
    SwapQueue& slot = new_swap_queue_locked();
    slot.sc = swapchain;slot.on12_owned=on12_owned;
    // One met only now may have said its colours before we knew it: with no chain shown yet the shared value is its own.
    slot.color_space = found_later && !g_shown_chain.load(std::memory_order_acquire) ? g_color_space.load(std::memory_order_acquire) : DXGI_COLOR_SPACE_CUSTOM;
    slot.queues.Created(queue);
    g_swap_queues_recorded.fetch_add(1);
}

void note_swapchain_queue(IUnknown* device_or_queue, void* swapchain)
{
    if (!device_or_queue || !swapchain) return;
    ComPtr<ID3D12CommandQueue> queue;
    // D3D11On12 is resolved from the presenting chain itself on first use.
    if (SUCCEEDED(device_or_queue->QueryInterface(IID_PPV_ARGS(&queue))) && queue)
        store_swapchain_queue(queue.Get(), swapchain);
}
ComPtr<ID3D12CommandQueue> swapchain_queue(IDXGISwapChain* swapchain, bool* on12_owned = nullptr)
{
    const UINT index=real_index(swapchain);
    std::lock_guard<std::mutex> lk(g_swap_queue_m);
    for (const auto& e : g_swap_queues) if (e.sc == swapchain) {
        g_swap_queue_places.Used(static_cast<size_t>(&e - g_swap_queues));
        if (on12_owned) *on12_owned = e.on12_owned;
        return e.queues.At(index);
    }
    return nullptr;
}

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using CreateForCoreWindowFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                          IDXGIOutput*, IDXGISwapChain1**);
using CreateForCompositionFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*,
                                                           IDXGIOutput*, IDXGISwapChain1**);
CreateSwapChainFn g_orig_create_swapchain = nullptr;
CreateForHwndFn g_orig_create_for_hwnd = nullptr;
CreateForCoreWindowFn g_orig_create_for_core_window = nullptr;
CreateForCompositionFn g_orig_create_for_composition = nullptr;

// Render-small: the REAL chain is always created at
// the window's physical size. A game that already learned the advertised render size and passes it
// back gets the physical size instead (else the presenter would scale an already small chain again).
// Rounded to even sizes: many games round their picture to one, and a game told 2293 drew 2294 and was taken for one that
// does not follow (2026-12-20). Full size when that would not be smaller.
na::native_present::Size small_render_for(na::native_present::Size out, double f)
{
    if (!(f < 1.0) || !out.w || !out.h) return out;
    na::native_present::Size r{(std::max)(2u, 2 * static_cast<UINT>(std::lround(out.w * f / 2))),
                               (std::max)(2u, 2 * static_cast<UINT>(std::lround(out.h * f / 2)))};
    return r.w >= out.w || r.h >= out.h ? out : r;
}
void small_native_dims(HWND w, UINT& width, UINT& height)
{
    if (!na::j2::RenderSmall() || !w) return;
    const auto st = na::native_present::GetSizeState();
    const auto level = na::native_present::LevelSize(); // the game's own size, whatever it is, stays its own
    if (st.enabled && st.hwnd == w && level.w && width == level.w && height == level.h) { width = st.output.w; height = st.output.h; }
}
// The game is told a smaller screen: render-small, or the fullscreen gate test (no presenter there:
// the game's own smaller swap chain is stretched to its window by Windows).
bool use_borderless() { return na::native_present::gate::Borderless() || na::native_present::gate::Active(); }
bool gate_cover_monitor(IDXGISwapChain* sc, HWND w, bool on, IDXGIOutput* output = nullptr);
bool borderless_fullscreen(IDXGISwapChain* sc);
void gate_recover_window(HWND w);
// Gate test: the window was put over its monitor by US because the game sized it to the screen it is told
// (the game never asked for fullscreen). A fullscreen "off" from the game keeps that cover, and the game is
// told it is fullscreen only if it asked for it itself.
bool g_gate_cover_sticky = false;
std::atomic<bool> g_gate_game_fullscreen{false};
std::atomic<bool> g_gate_covered{false}; // the game's window is over its whole monitor
std::atomic<uint32_t> g_gate_recovers{0};
constexpr uint32_t kGateRecoverLimit = 8; // a game that keeps shrinking its window is left alone after this
enum : uint32_t { kSwitchNone, kSwitchLost, kSwitchRegained };
std::atomic<bool> g_switch_on{false};
std::atomic<uint32_t> g_switch_stage{kSwitchNone}, g_switch_pick{0};
std::atomic<uint64_t> g_switch_at{0};
std::atomic<bool> g_count_refusals{true}; // [present] own_ask_counts=0: a game's own size counts as following, as before
std::atomic<bool> g_honest_desc{false};   // [present] honest_desc=1: GetDesc answers the size the game last asked for
std::atomic<uint64_t> g_desc_asked{0};    // that size (w << 32 | h) while its buffers are ours, else 0
// Experiment ([present] windowed_demotion=1): a game that insists in a pretended fullscreen is told that it is in a window now,
// over the whole screen of the size told. Asked for fullscreen meanwhile, it hears "not now" only when its own code can take
// that (native_present/refusal_guard.hpp); any other game has its fullscreen back at once, and the Fold carries the level.
// Its buffers and its swap chain stay true until it asks for the size told, as with the staged answers below: a trial that ends
// leaves a game that never looks at its buffers again with the ones it wanted.
enum : uint32_t { kDemoteNone, kDemoteWindowed, kDemoteOver }; // Over: full size again, fullscreen is granted when it asks
std::atomic<bool> g_demote_on{false}, g_demote_send{false};
std::atomic<uint32_t> g_demote_stage{kDemoteNone}, g_demote_pick{0}, g_demote_denied{0};
std::mutex g_refusal_m; // a leaf
na::native_present::refusal::Guard g_refusal;
// A game may dress its window for the desktop after the very question that gave it its fullscreen back. For that long its
// window is still held; written under g_refusal_m.
constexpr uint64_t kHoldAfterMs = 2000;
std::atomic<uint64_t> g_hold_until{0};
// Experiment ([present] staged_answers=1): when a level is picked only the client area is told smaller. The swap chain and its
// buffers stay as they are, and a resize to the game's own size is served truly, until the game itself asks for the size told.
// One position and size message goes out right after its first other ask (500 ms at the latest). After another one, or none
// for a second, every screen answer is smaller too and a display change is announced, for the games that follow only that;
// the swap chain is still described and served truly. Two more other asks, or none for a second, end it.
enum : uint32_t { kStageNone, kStageClient, kStageSent, kStageScreen };
constexpr uint64_t kStageCeilingMs = 500, kStageSilentMs = 1000;
std::atomic<bool> g_staged_on{false};
std::atomic<uint32_t> g_stage{kStageNone}, g_stage_pick{0}, g_stage_contrary{0}, g_stage_after{0};
std::atomic<uint64_t> g_stage_at{0}, g_stage_last{0}; // picked; the last message or ask
// Every experiment has a budget of its own: asks for another size since it began. The guard against endless resizes starts anew with it.
constexpr uint32_t kExperimentAsks = 8;
constexpr uint32_t kRefusedAsks = 8;     // the game's own size asked for this often at one level, however slowly
std::atomic<uint32_t> g_experiment_asks{0};
std::atomic<bool> g_experiment_new{false};
std::atomic<int64_t> g_experiment_screen{0}; // the real monitor when it began
int64_t real_monitor(HWND w)
{
    const na::native_present::NativeScope native;
    MONITORINFO mi{}; mi.cbSize = sizeof mi;
    if (!w || !GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return 0;
    return (int64_t(uint16_t(mi.rcMonitor.left)) << 48) | (int64_t(uint16_t(mi.rcMonitor.top)) << 32) | (int64_t(uint16_t(mi.rcMonitor.right)) << 16) | uint16_t(mi.rcMonitor.bottom);
}
void experiment_began(HWND w) { g_experiment_asks.store(0); g_experiment_new.store(true); g_experiment_screen.store(real_monitor(w)); }
bool experiment_active() { return g_switch_stage.load() != kSwitchNone || g_demote_stage.load() == kDemoteWindowed || g_stage.load() != kStageNone; }
void experiments_cancel(const char* why, bool hold_window = false)
{
    { std::lock_guard<std::mutex> lock(g_refusal_m); g_refusal.End(); }
    if (!experiment_active()) return;
    const uint32_t sw = g_switch_stage.exchange(kSwitchNone), dm = g_demote_stage.exchange(kDemoteNone), st = g_stage.exchange(kStageNone);
    {
        std::lock_guard<std::mutex> lock(g_refusal_m);
        const bool hold = hold_window && dm == kDemoteWindowed;
        g_hold_until.store(hold ? na::native_present::front::Now() + kHoldAfterMs : 0);
        na::native_present::HoldGameWindow(hold);
    }
    g_demote_send.store(false);
    const bool withdrawn = na::native_present::WithdrawStaged();
    na::eventlog::Emit("small_window", "experiment called off: %s (monitor_switch=%u windowed_demotion=%u staged_answers=%u withdrawn=%d); the game is told its own state again", why, sw, dm, st, withdrawn ? 1 : 0);
}
// The time after a trial is over, or the game leaves its pretended fullscreen: its window is its own again.
void release_held_window(uint64_t now)
{
    if (!g_hold_until.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_refusal_m);
    const uint64_t until = g_hold_until.load();
    if (!until || now < until) return;
    g_hold_until.store(0);
    na::native_present::HoldGameWindow(false);
}
void pretended_fullscreen_ended() { experiments_cancel("the pretended fullscreen ended"); release_held_window(UINT64_MAX); }
bool game_told_fullscreen(IDXGISwapChain* sc)
{
    return borderless_fullscreen(sc) && (!g_gate_cover_sticky || g_gate_game_fullscreen.load()) && g_switch_stage.load() != kSwitchLost &&
           g_demote_stage.load() == kDemoteNone;
}
// The resize message still to be sent for the current ask (0 = none): the game is told of a display change first, which is
// what games over the whole monitor follow; the position and resize messages go out only when that was not followed.
std::atomic<uint64_t> g_small_second_token{0}, g_small_second_at{0};
std::atomic<uint64_t> g_small_second_sent{0};   // when they went out (0 = not for the current ask)
std::atomic<uint32_t> g_small_refusals{0};      // how often the game asked for its own size since the current ask
std::atomic<uint32_t> g_small_pick{0};          // counts the levels picked
std::atomic<bool> g_small_all_sent{false}; // every message is on its way; the time to follow starts when the game has taken one
std::atomic<bool> g_small_all_sent_early{false}; // the messages of the current ask went out from inside a resize
// Experiment ([present] monitor_switch=1): a game that goes on asking for its own size in a pretended fullscreen is taken
// through what Windows does when its monitor is exchanged for one of the size told. It is told that it lost its fullscreen,
// every list and every answer is the new screen's, and when it takes fullscreen again it gets the largest mode there is.
// Once for each level picked: a game that still insists afterwards ends the level as before.
bool switch_begin(HWND w, const char* why)
{
    namespace np = na::native_present;
    const np::SizeState st = np::GetSizeState();
    if (!g_switch_on.load() || !st.enabled || st.hwnd != w || !st.mode.w || g_switch_stage.load() == kSwitchLost) return false;
    const uint32_t pick = g_small_pick.load();
    if (g_switch_pick.exchange(pick) == pick) return false;
    g_switch_at.store(np::front::Now());
    experiment_began(w);
    g_switch_stage.store(kSwitchLost);
    const np::Size told = np::ToldSize();
    const bool sent = np::TellScreenAgain();
    na::eventlog::Emit("small_window", "monitor_switch begins: the game is told it lost fullscreen and its screen is %ux%u now; messages=%d why=%s", told.w, told.h, sent ? 1 : 0, why);
    return true;
}
// The game's settings file says when a trial is under way: still there at the next start, the program ended during one.
// By the program's own path, since the file may serve several games.
constexpr wchar_t kRefusalSection[] = L"fullscreen_refusal";
const wchar_t* refusal_key()
{
    static wchar_t path[MAX_PATH] = {};
    static const bool read = [] {
        const DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
        if (!n || n >= ARRAYSIZE(path)) return false;
        for (wchar_t* c = path; *c; ++c) if (*c == L'=' || *c == L'[' || *c == L';') *c = L'_';
        return true;
    }();
    return read ? path : L"game";
}
uint64_t pictures_shown();
void refusal_note(bool under_way)
{
    if (const wchar_t* ini = na::settings::UserIniPath(); ini && *ini) WritePrivateProfileStringW(kRefusalSection, refusal_key(), under_way ? L"trying" : L"coped", ini);
}
bool refusal_allowed()
{
    static const bool ended_once = [] { // for good: the note stays as it is
        wchar_t was[16] = {};
        if (const wchar_t* ini = na::settings::UserIniPath(); ini && *ini) GetPrivateProfileStringW(kRefusalSection, refusal_key(), L"", was, ARRAYSIZE(was), ini);
        const bool ended = wcscmp(was, L"trying") == 0;
        if (ended) na::eventlog::Emit("small_window", "windowed_demotion: this game ended during a trial once and is not tried again");
        return ended;
    }();
    if (ended_once) { std::lock_guard<std::mutex> lock(g_refusal_m); g_refusal.Forbid(); }
    return !ended_once;
}
// The game's window is told to close. A game that has gone on showing pictures after the trial is closed by its player: the note
// is crossed out. Only the first such message counts, for one that closes itself hears more of them, later.
void refusal_closes()
{
    static std::atomic<bool> s_heard{false};
    const bool shows = !na::stall::Held(1000);
    const uint64_t now = na::native_present::front::Now(), pictures = pictures_shown();
    bool coped;
    {
        std::lock_guard<std::mutex> lock(g_refusal_m);
        if (!g_refusal.Pending() || s_heard.exchange(true)) return;
        coped = shows && g_refusal.ClosedByPlayer(pictures, now);
    }
    if (coped) refusal_note(false);
    na::eventlog::Emit("small_window", "windowed_demotion: the game closes soon after a trial; %s", coped ? "it had gone on well, so it may be tried again" : "it may be because of it, so it is not tried again");
}
// It draws at the size its window tells.
bool demote_followed()
{
    namespace np = na::native_present;
    const np::Size level = np::LevelSize();
    const np::ctl::Status c = np::ctl::Get();
    return level.w && c.buffers.w == level.w && c.buffers.h == level.h && !np::ctl::Insisting(c);
}
void demote_give_back(const char* why)
{
    experiments_cancel(why, true);
    na::native_present::small_window::KeepsResizing(na::native_present::front::Now()); // the Fold carries the level
}
// What the code that asked for fullscreen does with our "not now". Kept for each place: a game may ask on every picture.
na::native_present::refusal::Proof refusal_proof(const void* caller)
{
    namespace rf = na::native_present::refusal;
#if defined(_M_X64)
    static std::mutex m;
    static struct { const void* at = nullptr; rf::Proof proof = rf::Proof::Unknown; } known[8];
    static uint32_t next = 0;
    std::lock_guard<std::mutex> lock(m);
    for (const auto& k : known) if (k.at == caller && caller) return k.proof;
    rf::Proof proof = rf::Proof::Unknown;
    MEMORY_BASIC_INFORMATION region{};
    if (caller && VirtualQuery(caller, &region, sizeof region) && region.State == MEM_COMMIT && !(region.Protect & PAGE_GUARD) &&
        (region.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
        const size_t left = static_cast<const uint8_t*>(region.BaseAddress) + region.RegionSize - static_cast<const uint8_t*>(caller);
        proof = rf::ReadAnswerUse(static_cast<const uint8_t*>(caller), (std::min<size_t>)(left, 4096));
    }
    known[next++ % 8] = {caller, proof};
    na::eventlog::Emit("small_window", "windowed_demotion: a no to its SetFullscreenState at %p is %s", caller, rf::Name(proof));
    return proof;
#else
    (void)caller;
    return rf::Proof::Unknown; // 32-bit code is not read
#endif
}
// The game asks whether it is in fullscreen, during a trial. Right after a no, from a place that never asked before, it may be
// checking what it got: it has its fullscreen, and the answer is yes.
void demote_questioned(const void* caller)
{
    if (g_demote_stage.load(std::memory_order_relaxed) != kDemoteWindowed) return;
    bool ends;
    { std::lock_guard<std::mutex> lock(g_refusal_m); ends = g_refusal.Checks(reinterpret_cast<uint64_t>(caller), pictures_shown()); }
    if (ends) demote_give_back("the game checks what it got after a no");
}
// Every 250 ms, off the game's thread: also for a game that stands still.
void demote_watch()
{
    namespace np = na::native_present;
    const uint64_t now = np::front::Now();
    release_held_window(now);
    bool coped, too_long = false;
    {
        const bool followed = demote_followed();
        std::lock_guard<std::mutex> lock(g_refusal_m);
        coped = g_refusal.Coped(now);
        if (g_demote_stage.load() == kDemoteWindowed) too_long = g_refusal.TooLong(followed, now);
    }
    if (coped) refusal_note(false);
    if (g_demote_stage.load() != kDemoteWindowed || demote_followed()) return;
    const HWND w = np::GetSizeState().hwnd;
    if (w && IsIconic(w)) { // what some games do when they lose their fullscreen; nothing of the player's comes to the front
        demote_give_back("the game minimized its window");
        ShowWindowAsync(w, SW_SHOWNOACTIVATE);
    } else if (too_long) demote_give_back("the game has not followed its window in time");
}
bool demote_begin(HWND w, const char* why)
{
    namespace np = na::native_present;
    const np::SizeState st = np::GetSizeState();
    if (!g_demote_on.load() || !st.enabled || st.hwnd != w || !st.mode.w || !st.request || st.request_window || g_demote_stage.load() == kDemoteWindowed || IsIconic(w) || !refusal_allowed()) return false;
    const uint32_t pick = g_small_pick.load();
    if (g_demote_pick.exchange(pick) == pick) return false;
    if (np::LevelSize().w && !np::TurnStaged(st.request)) return false; // from the staged answers it is so already
    g_demote_denied.store(0);
    refusal_note(true); // before the game hears anything
    { std::lock_guard<std::mutex> lock(g_refusal_m); g_refusal.Begin(pictures_shown(), np::front::Now()); g_hold_until.store(0); np::HoldGameWindow(true); }
    experiment_began(w);
    g_demote_stage.store(kDemoteWindowed);
    g_demote_send.store(true);
    na::eventlog::Emit("small_window", "windowed_demotion begins: the game is told it is in a window of %ux%u; why=%s", np::ToldSize().w, np::ToldSize().h, why);
    return true;
}
// The ways of telling a smaller size take turns (native_present/size_ladder.hpp).
void status_note(const char* text);
std::atomic<bool> g_ladder_on{true};
std::mutex g_ladder_m; // a leaf
na::native_present::ladder::Ladder g_ladder;
constexpr uint64_t kWaySilentMs = 1500; // after the last message, without a word from the game: the next way
void note_size_answers()
{
    char row[1500] = {};
    na::native_present::FormatSizePick(row, sizeof row - 2);
    if (row[0]) { strcat_s(row, "\r\n"); status_note(row); }
}
// The level goes on with the staged answers: the buffers, the swap chain and the screen are told truly again, the window's
// picture area stays the smaller one.
bool stage_turn(HWND w, const char* why, uint32_t asks)
{
    namespace np = na::native_present;
    const np::SizeState st = np::GetSizeState();
    if (!st.enabled || st.hwnd != w || !np::TurnStaged(st.request)) return false;
    const uint64_t now = np::front::Now();
    experiment_began(w);
    g_small_second_token.store(0);
    g_small_second_sent.store(0);
    g_small_all_sent.store(false);
    g_small_all_sent_early.store(false);
    g_stage_pick.store(g_small_pick.load());
    g_stage_contrary.store(0); g_stage_after.store(0);
    g_stage_at.store(now); g_stage_last.store(now);
    g_stage.store(kStageClient);
    np::ctl::Asked(st.request, now);
    np::small_window::Told(now, st.requested.w, st.requested.h, true, true);
    na::eventlog::Emit("small_window", "way=display_change ended: %s, own_size_asked=%u; way=staged_answers begins: only the client area is told %ux%u",
                       why, asks, st.requested.w, st.requested.h);
    note_size_answers();
    return true;
}
// The staged answers led to nothing. The two experiments (off by default) come next, then the Fold.
void stage_over(HWND w, const char* why, uint64_t now)
{
    namespace np = na::native_present;
    { std::lock_guard<std::mutex> lock(g_ladder_m); (void)g_ladder.Failed(); }
    na::eventlog::Emit("small_window", "way=staged_answers ended: %s", why);
    note_size_answers();
    if (g_demote_on.load() || g_switch_on.load()) {
        const uint32_t stage = g_stage.exchange(kStageNone);
        if (demote_begin(w, why)) return;
        np::SetStaged(false);
        if (switch_begin(w, why)) return;
        np::SetStaged(true);
        g_stage.store(stage);
    }
    experiments_cancel(why);
    np::small_window::KeepsResizing(now); // not again until something really changes
}
// The size messages for it.
void demote_send()
{
    if (!g_demote_send.load(std::memory_order_relaxed) || !g_demote_send.exchange(false)) return;
    const bool sent = na::native_present::SendSizeNow();
    na::eventlog::Emit("small_window", "position and size posted to the window sent=%d", sent ? 1 : 0);
    if (!sent) experiments_cancel("the messages were not taken");
}
struct DemoteSend { ~DemoteSend() { demote_send(); } };
uint64_t since(uint64_t now, uint64_t at) { return now > at ? now - at : 0; } // another thread may have written `at` after `now` was read
// The next message of the staged answers, when its time has come. Also from the watch thread: a game may stop presenting until
// its window is resized. What it does with them is judged at its presents only, since loading may take it any time.
void stage_messages(uint64_t now)
{
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    uint32_t stage = g_stage.load();
    if (stage == kStageClient && since(now, g_stage_at.load()) >= kStageCeilingMs) {
        if (!g_stage.compare_exchange_strong(stage, kStageSent)) return;
        g_stage_last.store(now); g_demote_send.store(true); g_small_all_sent.store(true);
    } else if (stage == kStageSent && since(now, g_stage_last.load()) >= kStageSilentMs) {
        if (!g_stage.compare_exchange_strong(stage, kStageScreen)) return;
        g_stage_last.store(now);
        const bool sent = na::native_present::StagedScreenToo();
        na::eventlog::Emit("small_window", "staged_answers: the game asked for nothing more, other_asks=%u; the screen is told smaller too and a display change is announced sent=%d",
                           g_stage_contrary.load(), sent ? 1 : 0);
    }
}
// A level the game had taken, and then the game names a size of its own: it gets that size in this very resize, and the level is
// told again a moment later. A game that does so again and again keeps its size, and the Fold carries the level.
constexpr uint32_t kTakenBack = 3;
constexpr uint64_t kTakenBackMs = 1000;
constexpr uint64_t kTakenBackForgetMs = 30000; // once in a while, on the way back from another program, is no insisting
std::atomic<uint32_t> g_taken_back{0}, g_taken_back_pick{0};
std::atomic<uint64_t> g_taken_back_at{0};
std::atomic<bool> g_small_token_over{false}; // the request of the current ask was ended inside a resize
std::atomic<HWND> g_small_wndproc_ready{nullptr}; // the window whose messages pass through us
bool small_screen() { return na::j2::RenderSmall() || na::native_present::gate::Active(); }
double small_scale() { return na::j2::RenderSmall() ? static_cast<double>(na::present::RenderScale()) : na::native_present::gate::Scale(); }
// Render-small: a smaller picture of ours is at work (native_present/told_size.hpp).
bool small_size_told()
{
    return na::j2::RenderSmall() && na::present::Enabled() && na::native_present::LevelSize().w != 0;
}
// The display mode a game gets when it asks for exclusive fullscreen, or for a mode of w x h while it has it, chosen as
// Windows chooses it: the desktop's own unless its chain allows a change of mode, else the closest the display has.
na::native_present::Size small_fullscreen_mode(IDXGISwapChain* sc, IDXGIOutput* output, UINT w, UINT h, UINT flags, DXGI_FORMAT format)
{
    const na::native_present::NativeScope native;
    ComPtr<IDXGIOutput> on = output;
    if (!on && FAILED(sc->GetContainingOutput(&on))) return {};
    DXGI_OUTPUT_DESC d{};
    DEVMODEW desktop{};
    desktop.dmSize = sizeof desktop;
    if (FAILED(on->GetDesc(&d)) || !EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &desktop)) return {};
    const na::native_present::Size now{desktop.dmPelsWidth, desktop.dmPelsHeight};
    if (!(flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) || !w || !h || (w == now.w && h == now.h)) return now;
    DXGI_MODE_DESC want{}, got{};
    want.Width = w; want.Height = h; want.Format = format;
    if (SUCCEEDED(on->FindClosestMatchingMode(&want, &got, nullptr)) && got.Width && got.Height) return {got.Width, got.Height};
    return {w, h};
}
// A game in a pretended fullscreen has a new display mode: it hears of it as from Windows, though its real window stays.
void small_set_fullscreen_mode(IDXGISwapChain* sc, HWND w, na::native_present::Size mode, const char* why)
{
    namespace np = na::native_present;
    if (!na::j2::RenderSmall() || !np::SetFullscreenMode(w, sc, mode)) return;
    na::eventlog::Emit("small_window", "fullscreen_mode=%ux%u why=%s", mode.w, mode.h, why);
    const bool heard_by_us = g_small_wndproc_ready.load(std::memory_order_acquire) == w;
    if (small_scale() < 1.0 || small_size_told()) {
        const uint64_t token = np::BeginWindowResize(w, mode, small_render_for(mode, small_scale()));
        if (token && heard_by_us) np::FollowWithResize(token);
    } else if (heard_by_us) np::SettleHeardSize();
}
std::atomic<bool> g_sw_route{false}; // the judge of the smaller window (small_window.hpp) is at work
// A game that rounds its picture to sizes of its own (to 8 or 16 pixels, say) draws a few pixels off what it is told, and
// DLSS at Present needs the two alike: such a game is told the size it draws. Learned from its own answer, once per told size:
// from the buffers it asks for (small_take_rounding), or from its picture alone (small_learn_rounding).
// Each level's own is kept, so that what a level needs is made ready at the size the game will take.
struct SmallRounded { na::native_present::ctl::Extent told{}, drawn{}; };
std::mutex g_small_rounded_m; // the game may resize and present on two threads
SmallRounded g_small_rounded[4];
uint32_t g_small_rounded_next = 0;
void small_note_rounding(na::native_present::ctl::Extent told, na::native_present::ctl::Extent drawn)
{
    std::lock_guard<std::mutex> lock(g_small_rounded_m);
    for (SmallRounded& r : g_small_rounded) if (na::native_present::ctl::Same(r.told, told)) { r.drawn = drawn; return; }
    g_small_rounded[g_small_rounded_next++ % 4] = {told, drawn};
}
// The size it takes in place of the one told; {} when none is known.
na::native_present::ctl::Extent small_rounded_from(na::native_present::ctl::Extent told)
{
    std::lock_guard<std::mutex> lock(g_small_rounded_m);
    for (const SmallRounded& r : g_small_rounded) if (r.told.w && na::native_present::ctl::Same(r.told, told)) return r.drawn;
    return {};
}
bool small_is_rounded(na::native_present::ctl::Extent size) // told already in place of another
{
    std::lock_guard<std::mutex> lock(g_small_rounded_m);
    for (const SmallRounded& r : g_small_rounded) if (r.told.w && na::native_present::ctl::Same(r.drawn, size)) return true;
    return false;
}
// Its buffers must be the ones it asked for: on DX12 it copies its picture into them whole, and one of another size is no
// target for that copy.
void small_take_rounding(UINT w, UINT h)
{
    namespace np = na::native_present;
    const np::ctl::Status c = np::ctl::Get();
    const np::ctl::Extent asked{w, h}, told = c.target;
    if (c.phase != np::ctl::Phase::Asked || c.target_scale >= 1.f || np::ctl::Same(asked, told) || small_is_rounded(told)) return; // once
    if (!np::AdoptRounding({w, h})) return;
    small_note_rounding(told, asked);
    const bool taken = np::ctl::Rounded(asked);
    // The judge waits for buffers of the size told too: with the old one it saw none, and sent a game that follows to the Fold.
    if (g_sw_route.load(std::memory_order_relaxed)) np::small_window::Told(np::front::Now(), w, h, true, false);
    na::eventlog::Emit("small_window", "rounds_its_buffers told=%ux%u asked=%ux%u taken=%d: told the size it asks for", told.w, told.h, w, h, taken ? 1 : 0);
}
// A game that rebuilds its buffers on every picture: everything it asked for and was told goes into the log, and a level's
// smaller window is given up (the Fold carries the level).
void small_watch_resizes(IDXGISwapChain* sc, UINT w, UINT h)
{
    namespace np = na::native_present;
    static std::mutex m;
    static np::ResizeLoop loop;
    static np::told::InsistedMode insisted;
    const np::SizeState st = np::GetSizeState();
    DXGI_SWAP_CHAIN_DESC d{};
    RECT r{};
    {
        const np::NativeScope native;
        if (!st.enabled || FAILED(sc->GetDesc(&d)) || d.OutputWindow != st.hwnd) return; // another window's chain
        GetClientRect(st.hwnd, &r);
    }
    const uint64_t now = np::front::Now();
    const auto close = [](UINT a, UINT b) { return (a > b ? a - b : b - a) <= 16; };
    const bool follows = (!w && !h) || (close(w, st.requested.w) && close(h, st.requested.h));
    if (g_demote_stage.load() == kDemoteWindowed && st.request && !st.request_window && follows) np::SetStaged(false); // now the size counts everywhere
    if (const uint32_t stage = g_stage.load(); stage != kStageNone) {
        g_stage_last.store(now);
        const unsigned long long after = now - g_stage_at.load();
        if (follows) { // it follows: now the size counts everywhere
            np::SetStaged(false);
            g_stage.store(kStageNone);
            na::eventlog::Emit("small_window", "staged_answers: the game asks for the size told %ux%u after_ms=%llu other_asks=%u", w, h, after, g_stage_contrary.load());
        } else {
            const uint32_t contrary = ++g_stage_contrary;
            na::eventlog::Emit("small_window", "staged_answers: the game asks for %ux%u, served as asked; other_asks=%u stage=%u after_ms=%llu", w, h, contrary, stage, after);
            if (stage == kStageClient) { g_stage.store(kStageSent); g_small_all_sent_early.store(true); g_demote_send.store(true); }
            else if (stage == kStageSent) { // it did not follow its window: the screen is told smaller too, with a display change
                g_stage.store(kStageScreen);
                const bool sent = np::StagedScreenToo();
                na::eventlog::Emit("small_window", "staged_answers: the screen is told smaller too and a display change is announced sent=%d", sent ? 1 : 0);
            } else ++g_stage_after;
            bool spent = false;
            { std::lock_guard<std::mutex> lock_ladder(g_ladder_m); spent = g_ladder.Refused() == np::ladder::Next::End; }
            if (spent || g_stage_after.load() >= 2) stage_over(st.hwnd, "the game goes on asking for its own size", now);
        }
    }
    small_take_rounding(w, h);
    // It had taken the level and names a size of its own again; not while a resize of the real window is under way.
    const bool takes_back = g_ladder_on.load() && small_size_told() && !experiment_active() && np::ctl::TakesBack({w, h}) &&
                            (!st.request || (np::ctl::Get().phase == np::ctl::Phase::Allocated && !st.request_window));
    bool over_budget = false;
    {   // What the game asks for beside what it is told and gets. Its own size in answer to ours: it did not follow the display
        // change, so the position and resize messages need not wait for their time.
        const bool refuses = g_count_refusals.load() && !takes_back && np::ctl::GameAsked({w, h});
        g_desc_asked.store(w && h && np::LevelSize().w ? uint64_t(w) << 32 | h : 0);
        const np::Size told = np::ToldSize(), level = np::LevelSize();
        static std::atomic<uint64_t> s_key{0}, s_same{0};
        const uint64_t key = (uint64_t(w) << 48) ^ (uint64_t(h) << 32) ^ (uint64_t(told.w) << 16) ^ told.h;
        const uint64_t same = s_key.exchange(key) == key ? ++s_same : (s_same.store(1), 1);
        if (same <= 2 || !(same & (same - 1)))
            na::eventlog::Emit("small_window", "game_asks size=%ux%u told=%ux%u given=%ux%u refuses=%d times=%llu", w, h, told.w, told.h,
                               level.w ? level.w : w, level.h ? level.h : h, refuses ? 1 : 0, static_cast<unsigned long long>(same));
        if (refuses && same <= 2) {
            char recent[400];
            np::FormatRecentSizes(recent, sizeof recent);
            na::eventlog::Emit("small_window", "it asked before that, newest first: %s", recent);
        }
        if (refuses && ++g_small_refusals >= 2 && g_small_second_token.load()) g_small_second_at.store(now);
        if (refuses && g_ladder_on.load() && !experiment_active() && small_size_told()) {
            np::ladder::Next next;
            uint32_t asks = 0;
            { std::lock_guard<std::mutex> lock_ladder(g_ladder_m); next = g_ladder.Refused(); asks = g_ladder.Asks(); }
            // From here on this very resize is served as asked: the game keeps true buffers while the other way is tried.
            if (next == np::ladder::Next::Staged && stage_turn(st.hwnd, "the game asks for its own size", asks)) return;
            if (next != np::ladder::Next::Go) over_budget = true;
        }
        if (refuses && experiment_active() && g_stage.load() == kStageNone && ++g_experiment_asks >= (g_demote_stage.load() == kDemoteWindowed ? np::refusal::kRebuilds : kExperimentAsks)) over_budget = true;
        // Slow rounds stay under the loop guard's rate. A level ended by time alone leaves such a game at the small buffers it
        // was last given: it is told full size again, finds its window as it wants it and never asks. So the count ends it too,
        // inside this very resize.
        if (refuses && !experiment_active() && g_stage.load() == kStageNone && small_size_told() && g_small_refusals.load() >= kRefusedAsks) over_budget = true;
    }
    if (takes_back && np::EndLevelNow(st.hwnd)) {
        if (np::ctl::Get().phase == np::ctl::Phase::Allocated) { // within the first pictures: the ask under way ends here
            np::ctl::GivenBack();
            g_small_second_token.store(0);
            g_small_second_sent.store(0);
            g_small_token_over.store(true);
            np::small_window::Told(now, w, h, false, false); // the judge waits for nothing until the level is told again
        }
        const uint32_t pick = g_small_pick.load();
        static std::atomic<uint64_t> s_last{0};
        if (g_taken_back_pick.exchange(pick) != pick || since(now, s_last.load()) > kTakenBackForgetMs) g_taken_back.store(0);
        s_last.store(now);
        const uint32_t n = ++g_taken_back;
        g_taken_back_at.store(now ? now : 1);
        na::eventlog::Emit("small_window", "taken_back=%u: the game had followed and now asks for %ux%u by itself, served as asked; %s", n, w, h,
                           n >= kTakenBack ? "the Fold carries the level from here" : "the level is told again in a second");
        if (n >= kTakenBack) np::small_window::KeepsResizing(now);
        return;
    }
    uint32_t times = 0;
    np::told::Extent back;
    {
        std::lock_guard<std::mutex> lock(m);
        back = insisted.Release({st.mode.w, st.mode.h}, {w, h});
    }
    if (np::told::Valid(back)) small_set_fullscreen_mode(sc, st.hwnd, {back.w, back.h}, "the game asks for another size by itself");
    {
        std::lock_guard<std::mutex> lock(m);
        if (g_experiment_new.exchange(false)) loop = {};
        if (!loop.Note(now, w ? w : static_cast<UINT>(r.right), h ? h : static_cast<UINT>(r.bottom)) && !over_budget) return;
        times = loop.Count();
    }
    const np::Size told = np::ToldSize(), full = np::FullSize();
    const np::ctl::Status c = np::ctl::Get();
    na::eventlog::Emit("small_window", "game_keeps_resizing times=%u asked=%ux%u told=%ux%u level=%d full=%ux%u fullscreen_mode=%ux%u "
                       "committed=%ux%u window=%ldx%ld chain=%ux%u game_buffers=%ux%u request=%d window_request=%d scale=%.3f told_fullscreen=%d",
                       times, w, h, told.w, told.h, small_size_told() ? 1 : 0, full.w, full.h, st.mode.w, st.mode.h, st.output.w, st.output.h, r.right, r.bottom, d.BufferDesc.Width, d.BufferDesc.Height,
                       c.buffers.w, c.buffers.h, st.request ? 1 : 0, st.request_window ? 1 : 0, na::present::RenderScale(),
                       game_told_fullscreen(sc) ? 1 : 0);
    if (demote_begin(st.hwnd, "it goes round asking for its own size") || switch_begin(st.hwnd, "it goes round asking for its own size")) return;
    experiments_cancel("the game goes on asking for its own size", true);
    np::small_window::KeepsResizing(now);
    // This very resize is answered with the size the game wants. Given the smaller one once more, a game that does not look
    // at what it got would be content the moment it is told full size, and draw into the smaller buffers for good.
    g_small_second_token.store(0); // of the ask that ends here
    if (np::EndLevelNow(st.hwnd)) na::eventlog::Emit("small_window", "level_ended_inside_resize: the game gets the %ux%u it asks for", w, h);
    else {
        np::told::Extent mode;
        {
            std::lock_guard<std::mutex> lock(m);
            mode = insisted.Take({st.mode.w, st.mode.h}, {w, h}, small_size_told());
        }
        if (np::told::Valid(mode)) small_set_fullscreen_mode(sc, st.hwnd, {mode.w, mode.h}, "the game goes round asking for it");
    }
}
// A resize of the game's: the real chain keeps the window's size only for a size of ours (the one told now, or a level's
// size from before, passed again on the way back). Any other size is the game's own choice, at DLAA as without
// NeuralAlias: its buffers become what it asked for (a stand-in that sized its buffers apart from its window lost its
// scene when every size was turned into the window's, 2026-12-20).
void small_translate_resize(IDXGISwapChain* sc, UINT* w, UINT* h)
{
    if (!na::j2::RenderSmall() || !w || !h) return;
    small_watch_resizes(sc, *w, *h);
    const bool empty = !*w && !*h;
    const bool ours = small_size_told() || na::native_present::ctl::AskedSmall({*w, *h});
    if (ours) na::present::TranslateResize(sc, w, h);
    if (na::native_present::GetSizeState().enabled && (empty || (ours && !*w && !*h))) {
        const auto chain = na::native_present::ChainSizeFor({}, ours); // a pretended fullscreen: its display mode
        DXGI_SWAP_CHAIN_DESC d{};
        const na::native_present::NativeScope native;
        if (SUCCEEDED(sc->GetDesc(&d)) && d.OutputWindow == na::native_present::GetSizeState().hwnd) { *w = chain.w; *h = chain.h; }
    }
    // 0 x 0 means the window's own size, and a minimized window has none (Windows makes 8 x 8 of it): the real chain keeps
    // the size it had, so a game that rebuilds its buffers on the way out finds the same screen on the way back.
    if (!*w && !*h) {
        const auto st = na::native_present::GetSizeState();
        RECT r{};
        const na::native_present::NativeScope native;
        DXGI_SWAP_CHAIN_DESC d{};
        if (st.enabled && st.output.w && st.output.h && SUCCEEDED(sc->GetDesc(&d)) && d.OutputWindow == st.hwnd &&
            (IsIconic(st.hwnd) || (GetClientRect(st.hwnd, &r) && (r.right < 64 || r.bottom < 64)))) {
            *w = st.output.w;
            *h = st.output.h;
            na::eventlog::Emit("virtual_screen", "resize_while_minimized: the real picture keeps %ux%u", st.output.w, st.output.h);
        }
    }
}
// Gate test: the size the game's swap chain really holds now (what DXGI made of 0 = window size).
void gate_note_buffers(IDXGISwapChain* sc, const char* how)
{
    if (!sc || !na::native_present::gate::Active()) return;
    DXGI_SWAP_CHAIN_DESC real{};
    { na::native_present::NativeScope native; if (FAILED(sc->GetDesc(&real))) return; }
    na::native_present::gate::NoteBuffers(real.BufferDesc.Width, real.BufferDesc.Height, how);
}
// Gate test: a game's "resize to my window" (0 x 0) gets the window size the game is told, not the real one
// Windows would fill in. Render-small does its own translation in the presenter.
void gate_resize_dims(IDXGISwapChain* sc, UINT& w, UINT& h, const void* caller)
{
    if ((w && h) || !sc || na::j2::RenderSmall() || !na::native_present::gate::Active() || !na::native_present::GameCaller(caller)) return;
    DXGI_SWAP_CHAIN_DESC d{};
    { na::native_present::NativeScope native; if (FAILED(sc->GetDesc(&d))) return; }
    const auto st = na::native_present::GetSizeState();
    if (!st.enabled || st.hwnd != d.OutputWindow) return;
    const auto a = na::native_present::ToldSize();
    if (!w) w = a.w;
    if (!h) h = a.h;
}
// After creation: attach the size spoof to this window with the presenter's rounding.
void small_attach(HWND w, IDXGISwapChain* sc, const void* caller, bool fullscreen_asked = false)
{
    if (!small_screen() || !w || !sc) return;
    DXGI_SWAP_CHAIN_DESC real{};
    { na::native_present::NativeScope native; if (FAILED(sc->GetDesc(&real))) return; }
    na::native_present::Size out{real.BufferDesc.Width, real.BufferDesc.Height};
    // Our own hidden 64x64 check chains are never the game's screen, with the presenter's small buffers too: attaching one
    // told the game a 64x64 screen and the presenter served that (DX11 smaller-window stand-in, Dec 20).
    if (out.w < 256 || out.h < 256) return;
    na::native_present::LearnGameModules(w, caller);
    if (!na::j2::RenderSmall()) { // gate: the chain is the game's smaller one; the window is real
        RECT r{};
        { na::native_present::NativeScope native; if (!GetClientRect(w, &r)) return; }
        out = {static_cast<UINT>(r.right - r.left), static_cast<UINT>(r.bottom - r.top)};
        if (!out.w || !out.h) return;
        // Our own hidden 64x64 check windows also create swap chains: attaching one replaced the boot screen,
        // and once it was destroyed the game read the REAL screen until its own chain existed (DX11 stand-in, Dec 18).
        if (out.w < 256 || out.h < 256) return;
        if (na::native_present::GetSizeState().enabled && na::native_present::GetSizeState().hwnd == w) return; // attached at creation
        // A game that sized its own window to the screen it is told (by a path the creation hook never saw)
        // means to cover the screen: the real size is its MONITOR, never that already-small window. Measuring
        // the window here told the game a second, smaller screen and left the picture in a corner (first real
        // game run, 2026-12-18). The window is attached first, so the real resize reaches the game as no change.
        MONITORINFO mi{}; mi.cbSize = sizeof mi;
        bool have_mon = false;
        { na::native_present::NativeScope native; have_mon = GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi) != FALSE; }
        if (have_mon) {
            const na::native_present::Size mon{static_cast<UINT>(mi.rcMonitor.right - mi.rcMonitor.left),
                                               static_cast<UINT>(mi.rcMonitor.bottom - mi.rcMonitor.top)};
            const na::native_present::Size told = small_render_for(mon, small_scale());
            const auto near_px = [](UINT a, UINT b) { return (a > b ? a - b : b - a) <= 2; };
            const bool sized_for_told = near_px(out.w, told.w) && near_px(out.h, told.h);
            if (mon.w && mon.h && (sized_for_told || fullscreen_asked || na::native_present::gate::FakeFullscreen())) {
                const bool ok = na::native_present::Attach(w, mon, told);
                bool covered = false;
                if (fullscreen_asked) {
                    g_gate_game_fullscreen.store(true); // the caller puts the window over the monitor
                } else if (sized_for_told) {
                    g_gate_cover_sticky = true;
                    covered = gate_cover_monitor(sc, w, true);
                    na::native_present::gate::SetFakeFullscreen(false); // our cover, not the game's fullscreen
                }
                na::eventlog::Emit("fullscreen_gate", "cover_monitor window=%ux%u monitor=%ux%u told=%ux%u why=%s attached=%d covered=%d",
                                   out.w, out.h, mon.w, mon.h, told.w, told.h,
                                   fullscreen_asked ? "fullscreen_asked" : sized_for_told ? "window_at_told_size" : "fullscreen_before",
                                   ok ? 1 : 0, covered ? 1 : 0);
                return;
            }
        }
    }
    na::native_present::Attach(w, out, small_render_for(out, small_scale()));
}
void on_chain_gone(IDXGISwapChain* sc);
// A renderer in a library of the game's that makes its chain in fullscreen at once: known as the game before that is judged.
void learn_before_fullscreen(HWND w, UINT width, const void* caller)
{
    if (w && small_screen() && (!width || width >= 256)) na::native_present::LearnGameModules(w, caller); // under 256: our own check windows
}
HRESULT STDMETHODCALLTYPE DetourCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out)
{
    na::present::ReleaseOrphans(2000, &on_chain_gone);
    DXGI_SWAP_CHAIN_DESC copy{};
    bool use_copy = false;
    if (d && na::j2::RenderSmall()) { copy = *d; use_copy = true; small_native_dims(copy.OutputWindow, copy.BufferDesc.Width, copy.BufferDesc.Height); }
    if (d && !d->Windowed) learn_before_fullscreen(d->OutputWindow, d->BufferDesc.Width, _ReturnAddress());
    const bool cover = d && d->OutputWindow && !d->Windowed && use_borderless() && na::native_present::GameOrD3D11Caller(_ReturnAddress());
    if (cover) {
        if (!use_copy) { copy = *d; use_copy = true; }
        copy.Windowed = TRUE;
        copy.BufferDesc.RefreshRate = {0, 0};
    }
    // DX11 game on our 11on12 device: its swap chain becomes a real D3D12 chain on our queue
    // (the game keeps one virtual D3D11 back buffer; see on12::TranslateSwapChain).
    ComPtr<ID3D12CommandQueue> on12_queue;
    if (d && (na::on12::Enabled() || na::on12::NativeProxyOn())) { // the bridge's device, or a native DX11 proxy chain
        DXGI_SWAP_CHAIN_DESC real{};
        if (na::on12::TranslateSwapChain(dev, use_copy ? copy : *d, real, on12_queue.ReleaseAndGetAddressOf())) { copy = real; use_copy = true; }
    }
    // V-Sync Off needs the chain to allow tearing from creation (fg/our-own-screen-sync).
    bool tearing_added = false;
    if (d && na::present::AddTearing(f, use_copy ? copy.SwapEffect : d->SwapEffect, use_copy ? copy.Flags : d->Flags)) {
        if (!use_copy) { copy = *d; use_copy = true; }
        copy.Flags |= static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        tearing_added = true;
    }
    HRESULT hr;
    { na::native_present::NativeScope native; hr = g_orig_create_swapchain(f, on12_queue ? static_cast<IUnknown*>(on12_queue.Get()) : dev, use_copy ? &copy : d, out); }
    if (tearing_added && FAILED(hr)) { // the driver refused the extra flag: the same chain without it
        tearing_added = false;
        copy.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        na::native_present::NativeScope native; hr = g_orig_create_swapchain(f, on12_queue ? static_cast<IUnknown*>(on12_queue.Get()) : dev, &copy, out);
    }
    if (on12_queue && (FAILED(hr) || !out || !*out ||
                       !na::on12::AttachSwapChain(*out, dev, d->BufferDesc.Format, d->BufferCount, d->SwapEffect, d->SampleDesc, d->BufferUsage))) {
        // The D3D12 chain cannot serve the game: release it and create exactly what the game asked
        // for on its own device (the 11on12 chain the earlier bridge builds used).
        if (SUCCEEDED(hr) && out && *out) { (*out)->Release(); *out = nullptr; }
        on12_queue.Reset();
        tearing_added = false;
        DXGI_SWAP_CHAIN_DESC fallback = *d;
        if (cover) { fallback.Windowed = TRUE; fallback.BufferDesc.RefreshRate = {0, 0}; }
        { na::native_present::NativeScope native; hr = g_orig_create_swapchain(f, dev, cover ? &fallback : d, out); }
    }
    if (SUCCEEDED(hr) && out && *out) {
        na::on12::NoteChainCreated(*out);
        if (tearing_added) na::present::MarkTearingOurs(*out);
        note_swapchain_queue(on12_queue ? static_cast<IUnknown*>(on12_queue.Get()) : dev, *out);
        if (d) small_attach(d->OutputWindow, *out, _ReturnAddress(), cover);
        if (cover && !gate_cover_monitor(*out, d->OutputWindow, true))
            (*out)->SetFullscreenState(TRUE, nullptr);
        gate_note_buffers(*out, "created");
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourCreateForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out)
{
    na::present::ReleaseOrphans(2000, &on_chain_gone);
    DXGI_SWAP_CHAIN_DESC1 copy{};
    bool use_copy = false;
    if (d && na::j2::RenderSmall()) { copy = *d; use_copy = true; small_native_dims(w, copy.Width, copy.Height); }
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC windowed_fs{};
    if (d && fs && !fs->Windowed) learn_before_fullscreen(w, d->Width, _ReturnAddress());
    if (w && fs && !fs->Windowed && use_borderless() && na::native_present::GameCaller(_ReturnAddress())) {
        windowed_fs = *fs; windowed_fs.Windowed = TRUE; fs = &windowed_fs; // gate test: no exclusive fullscreen
        windowed_fs.RefreshRate = {0, 0};
    }
    // Gate test: the game's smaller picture is stretched to its window by Windows. A swap chain that asks for
    // no stretching would show it small in the top-left corner of the covered monitor.
    if (d && d->Scaling == DXGI_SCALING_NONE && !na::j2::RenderSmall() && na::native_present::gate::Active() &&
        na::native_present::GameCaller(_ReturnAddress())) {
        if (!use_copy) { copy = *d; use_copy = true; }
        copy.Scaling = DXGI_SCALING_STRETCH;
    }
    ComPtr<ID3D12CommandQueue> on12_queue; // DX11 bridge: real D3D12 chain on our queue
    if (d && (na::on12::Enabled() || na::on12::NativeProxyOn())) {
        DXGI_SWAP_CHAIN_DESC1 real{};
        if (na::on12::TranslateSwapChain1(dev, use_copy ? copy : *d, real, on12_queue.ReleaseAndGetAddressOf())) { copy = real; use_copy = true; }
    }
    // V-Sync Off needs the chain to allow tearing from creation (fg/our-own-screen-sync).
    bool tearing_added = false;
    if (d && na::present::AddTearing(f, use_copy ? copy.SwapEffect : d->SwapEffect, use_copy ? copy.Flags : d->Flags)) {
        if (!use_copy) { copy = *d; use_copy = true; }
        copy.Flags |= static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        tearing_added = true;
    }
    HRESULT hr;
    { na::native_present::NativeScope native; hr = g_orig_create_for_hwnd(f, on12_queue ? static_cast<IUnknown*>(on12_queue.Get()) : dev, w, use_copy ? &copy : d, fs, o, out); }
    if (tearing_added && FAILED(hr)) { // the driver refused the extra flag: the same chain without it
        tearing_added = false;
        copy.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        na::native_present::NativeScope native; hr = g_orig_create_for_hwnd(f, on12_queue ? static_cast<IUnknown*>(on12_queue.Get()) : dev, w, &copy, fs, o, out);
    }
    if (on12_queue && (FAILED(hr) || !out || !*out ||
                       !na::on12::AttachSwapChain(*out, dev, d->Format, d->BufferCount, d->SwapEffect, d->SampleDesc, d->BufferUsage))) {
        if (SUCCEEDED(hr) && out && *out) { (*out)->Release(); *out = nullptr; }
        on12_queue.Reset();
        tearing_added = false;
        { na::native_present::NativeScope native; hr = g_orig_create_for_hwnd(f, dev, w, d, fs, o, out); }
    }
    if (SUCCEEDED(hr) && out && *out) {
        na::on12::NoteChainCreated(*out);
        if (tearing_added) na::present::MarkTearingOurs(*out);
        note_swapchain_queue(on12_queue ? static_cast<IUnknown*>(on12_queue.Get()) : dev, *out);
        small_attach(w, *out, _ReturnAddress(), fs == &windowed_fs);
        if (fs == &windowed_fs && !gate_cover_monitor(*out, w, true, o))
            (*out)->SetFullscreenState(TRUE, o);
        gate_note_buffers(*out, "created");
    }
    return hr;
}
// The caller of a hooked swap-chain method is this DLL (no rewrite) or someone else (the game, or
// a module acting for it).
bool caller_in_our_module(const void* caller)
{
    static const auto range = [] {
        HMODULE m = nullptr;
        MEMORY_BASIC_INFORMATION mbi{};
        std::pair<uintptr_t, uintptr_t> r{0, 0};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&caller_in_our_module), &m) && m &&
            VirtualQuery(m, &mbi, sizeof mbi)) {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(m) + dos->e_lfanew);
            r.first = reinterpret_cast<uintptr_t>(m);
            r.second = r.first + nt->OptionalHeader.SizeOfImage;
        }
        return r;
    }();
    const auto p = reinterpret_cast<uintptr_t>(caller);
    return p >= range.first && p < range.second;
}
// Render-small: the game's own descriptor queries see the render size; ours and other modules' stay real.
using GetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
using GetDesc1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, DXGI_SWAP_CHAIN_DESC1*);
GetDescFn g_orig_get_desc = nullptr;
GetDesc1Fn g_orig_get_desc1 = nullptr;
HRESULT STDMETHODCALLTYPE DetourGetDesc(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* d)
{
    const void* caller = _ReturnAddress();
    const HRESULT hr = g_orig_get_desc(sc, d);
    if (SUCCEEDED(hr) && d && !caller_in_our_module(caller)) {
        na::on12::RewriteDesc(sc, d); // DX11 bridge: the game sees the D3D11 description it asked for
        na::present::HideTearing(sc, d->Flags);
        if (use_borderless() && na::native_present::GameCaller(caller) && game_told_fullscreen(sc)) d->Windowed = FALSE;
        if (na::j2::RenderSmall() && na::native_present::GameCaller(caller)) {
            na::native_present::RewriteDesc(d);
            if (const uint64_t asked = g_desc_asked.load(); asked && g_honest_desc.load() && small_size_told()) { d->BufferDesc.Width = UINT(asked >> 32); d->BufferDesc.Height = UINT(asked); }
            na::native_present::NoteSizeQuery(na::native_present::SizeApi::SwapChainDesc, caller, d->BufferDesc.Width, d->BufferDesc.Height);
        }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourGetDesc1(IDXGISwapChain1* sc, DXGI_SWAP_CHAIN_DESC1* d)
{
    const void* caller = _ReturnAddress();
    const HRESULT hr = g_orig_get_desc1(sc, d);
    if (SUCCEEDED(hr) && d && !caller_in_our_module(caller)) { na::on12::RewriteDesc1(sc, d); na::present::HideTearing(sc, d->Flags); }
    if (SUCCEEDED(hr) && d && na::j2::RenderSmall() && na::native_present::GameCaller(caller)) {
        HWND w = nullptr;
        { na::native_present::NativeScope native; if (FAILED(sc->GetHwnd(&w))) w = nullptr; }
        if (w) na::native_present::RewriteDesc1(w, d);
        if (const uint64_t asked = g_desc_asked.load(); asked && g_honest_desc.load() && small_size_told()) { d->Width = UINT(asked >> 32); d->Height = UINT(asked); }
        na::native_present::NoteSizeQuery(na::native_present::SizeApi::SwapChainDesc1, caller, d->Width, d->Height);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourCreateForCoreWindow(IDXGIFactory2* f, IUnknown* dev, IUnknown* w, const DXGI_SWAP_CHAIN_DESC1* d,
                                                    IDXGIOutput* o, IDXGISwapChain1** out)
{
    na::present::ReleaseOrphans(2000, &on_chain_gone);
    const HRESULT hr = g_orig_create_for_core_window(f, dev, w, d, o, out);
    if (SUCCEEDED(hr) && out && *out) note_swapchain_queue(dev, *out);
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourCreateForComposition(IDXGIFactory2* f, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* d,
                                                     IDXGIOutput* o, IDXGISwapChain1** out)
{
    const HRESULT hr = g_orig_create_for_composition(f, dev, d, o, out);
    if (SUCCEEDED(hr) && out && *out) note_swapchain_queue(dev, *out);
    return hr;
}
// ImGui synchronously waits for font/texture uploads during RenderDrawData.
// They must not sit behind game work that needs this Present to return.
// Published separately so the upload cannot become the observed game queue.
std::atomic<ID3D12CommandQueue*> g_texture_queue{nullptr};
std::atomic<bool> g_open{false};
// The glass Home menu (overlay/glass). Hidden switch, read once at start: [overlay] menu=glass.
// Off: nothing of it is created and Home opens the menu it always has.
std::atomic<bool> g_glass_wanted{false};
std::atomic<bool> g_glass_frost{true}; // hidden switch [overlay] frost=0: plain glass, to compare the cost
std::atomic<uint64_t> g_glass_frames{0};
std::atomic<uint64_t> g_frames{0}, g_presents{0};
uint64_t pictures_shown() { return g_presents.load(std::memory_order_relaxed); }
std::atomic<uint64_t> g_menu_draw_marker{0};
struct MenuDrawSkips {
    std::atomic<uint64_t> not_ready{0},buffer{0},busy{0},atlas{0},empty{0},command{0};
    std::atomic<uint64_t> present_rejected{0};
    std::atomic<HRESULT> last_present_rejection{S_OK};
} g_menu_skips;
void write_menu_progress(HANDLE log);
std::atomic<uint32_t> g_retargets{0}; // swap chain re-targets (A31)
std::atomic<uint32_t> g_initialized{0};
std::atomic<bool> g_core_started{false}, g_menu_enabled{false}, g_fail_menu_start{false},g_fail_menu_create{false};
std::atomic<unsigned> g_fail_optional_input{0};
std::atomic<bool> g_fail_cursor_cleanup{false};
std::mutex g_start_m;
bool g_menu_frame_ready=false; // g_state.mutex
std::atomic<uint32_t> g_gamepad_hooked{0};
std::atomic<bool> g_stopping{false};
// Diagnostic counters plus per-chain ownership; no global routing switch.
// Native Presents include DLSS-G's asynchronous generated frames.
std::atomic<uint64_t> g_native_game_presents{0};
std::atomic<float> g_fps{0.0f}, g_frame_ms{0.0f}, g_mouse_x{0.0f}, g_mouse_y{0.0f};
char g_route_tag[64]{};
PanelFn g_controls = nullptr;
char g_game_name[96] = {};
// A44 window placement bookkeeping (render thread only).
bool g_window_reset = false;
bool g_window_dirty = false;

// ---- A44 input lock: while the menu is open the GAME must not see the
// mouse or keyboard, whichever way it reads them. The subclassed WndProc
// already swallows messages on the game's main window, but games commonly
// read raw input on a hidden window or through GetRawInputBuffer, poll
// GetAsyncKeyState/GetKeyboardState, or track GetCursorPos deltas and
// re-centre with SetCursorPos. These user32 entry points are hooked once at
// Start. Only the overlay's OWN reads pass through (it needs the real cursor):
// t_overlay_input is set while the menu is being drawn. It used to exempt the
// whole render thread, but that is the game's thread too (it calls Present),
// and many games poll input there: Sniper Elite Resistance fired its gun on
// every menu click. Everything the game calls sees a frozen cursor, no buttons
// and no keys.
using PfnGetRawInputData = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using PfnGetRawInputBuffer = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using PfnGetCursorPos = BOOL(WINAPI*)(LPPOINT);
using PfnSetCursorPos = BOOL(WINAPI*)(int, int);
using PfnSetCursor = HCURSOR(WINAPI*)(HCURSOR);
PfnSetCursor g_orig_set_cursor=nullptr;
HCURSOR g_menu_cursor=nullptr;
std::atomic<DWORD> g_cursor_thread{0};
std::atomic<HCURSOR> g_game_cursor{nullptr};
std::atomic<bool> g_cursor_owned{false},g_cursor_message_pending{false};
using PfnGetAsyncKeyState = SHORT(WINAPI*)(int);
using PfnGetKeyboardState = BOOL(WINAPI*)(PBYTE);
using PfnGetKeyState = SHORT(WINAPI*)(int);
PfnGetRawInputData g_orig_get_raw_input_data = nullptr;
PfnGetRawInputBuffer g_orig_get_raw_input_buffer = nullptr;
PfnGetCursorPos g_orig_get_cursor_pos = nullptr;
PfnSetCursorPos g_orig_set_cursor_pos = nullptr;
PfnGetAsyncKeyState g_orig_get_async_key_state = nullptr;
PfnGetKeyboardState g_orig_get_keyboard_state = nullptr;
PfnGetKeyState g_orig_get_key_state = nullptr;
void* g_input_hook_targets[8] = {};
thread_local bool t_overlay_input = false; // the overlay itself is reading input (menu drawing)
std::atomic<uint32_t> g_input_hooks{0};
std::atomic<DWORD> g_render_thread{0};
std::atomic<LONG> g_frozen_x{0}, g_frozen_y{0}; // what the game sees as the cursor while open

inline bool lock_input_for_this_thread()
{
    return g_open.load(std::memory_order_acquire) && g_initialized.load(std::memory_order_acquire) &&
           !t_overlay_input;
}
// Timestamp a successful game read only. Overlay polling and suppressed input
// are excluded. The Reflex path never receives the contents of a read.
inline void note_game_input()
{
    if (!t_overlay_input && !g_open.load(std::memory_order_relaxed)) {
        const DWORD error = GetLastError();
        na::latency::GameInputRead();
        SetLastError(error);
    }
}
// Only count a keyboard or mouse poll from the game itself inside the observed
// frame. Do not pass the key, button or its value to the latency code.
inline void note_game_poll(const void* caller)
{
    if (na::latency::InputWindowOpen() && na::native_present::GameCaller(caller)) note_game_input();
}
// Before the ask is answered, whether or not there is anything to read: only the moment, for the pacer. Overlays and
// other programs' helpers in the game do not count.
inline void game_asks_input(na::latency::InputCall call, const void* caller)
{
    if (t_overlay_input) return;
    const DWORD error = GetLastError();
    if (na::native_present::GameInputCaller(caller)) na::latency::GameAsksInput(call);
    SetLastError(error);
}
void neutralise_raw(RAWINPUT* ri)
{
    if (!ri) return;
    if (ri->header.dwType == RIM_TYPEMOUSE) {
        ri->data.mouse.lLastX = 0;
        ri->data.mouse.lLastY = 0;
        ri->data.mouse.usButtonFlags = 0;
        ri->data.mouse.usButtonData = 0;
        ri->data.mouse.ulRawButtons = 0;
    } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
        ri->data.keyboard.Flags |= RI_KEY_BREAK; // every key reads as released
    }
}
// Render-small (S2): absolute raw mouse positions follow the game's virtual window; relative deltas never change.
void small_map_raw(RAWINPUT* ri, const void* caller)
{
    if (ri && ri->header.dwType == RIM_TYPEMOUSE) na::native_present::MapRawMouseRead(ri->data.mouse, caller);
}
UINT WINAPI DetourGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT header)
{
    const void* caller = _ReturnAddress();
    UINT r = g_orig_get_raw_input_data(h, cmd, data, size, header);
    if (r != static_cast<UINT>(-1) && data && cmd == RID_INPUT && r >= sizeof(RAWINPUTHEADER)) {
        if (lock_input_for_this_thread()) neutralise_raw(static_cast<RAWINPUT*>(data));
        else { note_game_input(); small_map_raw(static_cast<RAWINPUT*>(data), caller); }
    }
    return r;
}
UINT WINAPI DetourGetRawInputBuffer(PRAWINPUT data, PUINT size, UINT header)
{
    const void* caller = _ReturnAddress();
    game_asks_input(na::latency::InputCall::State, caller);
    UINT r = g_orig_get_raw_input_buffer(data, size, header);
    const bool locked = lock_input_for_this_thread();
    if (r != static_cast<UINT>(-1) && r && data && !locked) note_game_input();
    if (r != static_cast<UINT>(-1) && r != 0 && data && (locked || small_screen())) {
        RAWINPUT* p = data;
        for (UINT i = 0; i < r; ++i) {
            if (locked) neutralise_raw(p);
            else small_map_raw(p, caller);
            // NEXTRAWINPUTBLOCK without the QWORD type the lean headers omit: 8-byte aligned on x64.
            uintptr_t next = reinterpret_cast<uintptr_t>(reinterpret_cast<BYTE*>(p) + p->header.dwSize);
            p = reinterpret_cast<RAWINPUT*>((next + sizeof(uint64_t) - 1) & ~(sizeof(uint64_t) - 1));
        }
    }
    return r;
}
BOOL WINAPI DetourGetCursorPos(LPPOINT p)
{
    const void* caller = _ReturnAddress();
    game_asks_input(na::latency::InputCall::State, caller);
    if (p && lock_input_for_this_thread()) {
        p->x = g_frozen_x.load(std::memory_order_relaxed);
        p->y = g_frozen_y.load(std::memory_order_relaxed);
        na::native_present::MapCursorRead(p, caller); // the frozen point is real; the game reads virtual
        return TRUE;
    }
    const BOOL ok = g_orig_get_cursor_pos(p);
    if (ok && p) { note_game_poll(caller); na::native_present::MapCursorRead(p, caller); }
    return ok;
}
HCURSOR WINAPI DetourSetCursor(HCURSOR cursor)
{
    // Remember the window owner's latest intent, including NULL (game-drawn
    // cursor). Our own writes bypass this detour. A render/worker thread must
    // not replace the window thread's restore handle.
    if(g_cursor_owned.load(std::memory_order_acquire) && !t_overlay_input &&
       GetCurrentThreadId()==g_cursor_thread.load())g_game_cursor.store(cursor);
    return g_orig_set_cursor(lock_input_for_this_thread() && g_menu_cursor ? g_menu_cursor : cursor);
}
BOOL WINAPI DetourSetCursorPos(int x, int y)
{
    if (lock_input_for_this_thread()) return TRUE; // the game may not re-centre the menu cursor
    na::native_present::MapCursorWrite(x, y, _ReturnAddress());
    return g_orig_set_cursor_pos(x, y);
}
// Render-small (S2): the game's cursor clip is in its virtual screen space. Not counted in
// input_hooks (installed only in this mode, on top of the eight).
using PfnClipCursor = BOOL(WINAPI*)(const RECT*);
using PfnGetClipCursor = BOOL(WINAPI*)(LPRECT);
PfnClipCursor g_orig_clip_cursor = nullptr;
PfnGetClipCursor g_orig_get_clip_cursor = nullptr;
void* g_clip_hook_targets[2] = {};
std::mutex g_menu_clip_m; // a leaf
neural_alias::MenuClip g_menu_clip; // core/cursor_clip.hpp: what the game wants held while the menu is open
std::optional<neural_alias::ClipRect> clip_rect(const RECT* r)
{
    if (!r) return std::nullopt;
    return neural_alias::ClipRect{r->left, r->top, r->right, r->bottom};
}
BOOL WINAPI DetourClipCursor(const RECT* r)
{
    const void* caller = _ReturnAddress();
    RECT physical{};
    const RECT* real = r && na::native_present::MapClipRect(r, physical, caller) ? &physical : r;
    if (!na::native_present::GameCaller(caller)) return g_orig_clip_cursor(real);
    bool kept = false, tell = false;
    {
        std::lock_guard<std::mutex> lock(g_menu_clip_m);
        kept = g_menu_clip.Ask(clip_rect(real));
        // WHY log cursor_clip: a mouse locked into a part of the screen is seen here, with what the game asked for.
        static neural_alias::ClipsTold told;
        const bool a_point = r && r->right - r->left <= 2 && r->bottom - r->top <= 2; // held in place while playing: no news
        tell = !a_point && told.New(clip_rect(r), clip_rect(real));
    }
    if (tell) {
        const DWORD error = GetLastError();
        if (real) na::eventlog::Emit("cursor_clip", "game_asked=%ld,%ld,%ld,%ld real=%ld,%ld,%ld,%ld menu_open=%d", r->left, r->top, r->right, r->bottom,
                                     real->left, real->top, real->right, real->bottom, kept ? 1 : 0);
        else na::eventlog::Emit("cursor_clip", "game_asked=none menu_open=%d", kept ? 1 : 0);
        SetLastError(error);
    }
    return kept ? TRUE : g_orig_clip_cursor(real);
}
BOOL WINAPI DetourGetClipCursor(LPRECT r)
{
    const void* caller = _ReturnAddress();
    const BOOL ok = g_orig_get_clip_cursor(r);
    if (ok && r) na::native_present::MapClipRead(r, caller);
    return ok;
}
// A hotkey the menu sends on the user's behalf (dlss_debug: CTRL+ALT+Fn for NVIDIA's
// development DLSS DLL) passes through the lock, so the DLL's own polling sees it.
SHORT WINAPI DetourGetAsyncKeyState(int vk)
{
    game_asks_input(na::latency::InputCall::State, _ReturnAddress());
    if (lock_input_for_this_thread() && !na::dlss_debug::SyntheticKeyAllowed(vk)) return 0;
    const SHORT state = g_orig_get_async_key_state(vk);
    note_game_poll(_ReturnAddress());
    return state;
}
BOOL WINAPI DetourGetKeyboardState(PBYTE state)
{
    game_asks_input(na::latency::InputCall::State, _ReturnAddress());
    BOOL r = g_orig_get_keyboard_state(state);
    if (r && state) note_game_input();
    if (r && state && lock_input_for_this_thread()) {
        BYTE keep[256];
        memcpy(keep, state, 256);
        memset(state, 0, 256);
        for (int vk = 0; vk < 256; ++vk) if (na::dlss_debug::SyntheticKeyAllowed(vk)) state[vk] = keep[vk];
    }
    return r;
}
SHORT WINAPI DetourGetKeyState(int vk)
{
    game_asks_input(na::latency::InputCall::State, _ReturnAddress());
    // Mouse buttons and keys read through GetKeyState (VK_LBUTTON is common for "fire").
    if (lock_input_for_this_thread() && !na::dlss_debug::SyntheticKeyAllowed(vk)) return 0;
    const SHORT state = g_orig_get_key_state(vk);
    note_game_poll(_ReturnAddress());
    return state;
}
// The message loop, where a window's keyboard, mouse and raw input arrive. Only the moment is of interest.
using PfnPeekMessage = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
PfnPeekMessage g_orig_peek_message[2] = {};
void* g_peek_targets[2] = {};
template <int I>
BOOL WINAPI DetourPeekMessage(LPMSG msg, HWND window, UINT from, UINT to, UINT how)
{
    game_asks_input(na::latency::InputCall::Messages, _ReturnAddress());
    return g_orig_peek_message[I](msg, window, from, to, how);
}
// DirectInput 8 (keyboard/mouse through IDirectInputDevice8::GetDeviceState /
// GetDeviceData). The device methods live in dinput8.dll and are shared by
// every device, so they are hooked once, found through a keyboard device of
// our own (A and W interfaces). Locked: state reads as all-zero (no keys, no
// buttons, no motion) and buffered events are drained and dropped.
using PfnDI8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using PfnDIGetDeviceState = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPVOID);
using PfnDIGetDeviceData = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*, LPDWORD, DWORD);
constexpr int kDiSlots = 2; // [0] W, [1] A
PfnDIGetDeviceState g_orig_di_state[kDiSlots] = {};
PfnDIGetDeviceData g_orig_di_data[kDiSlots] = {};
void* g_di_targets[kDiSlots * 2] = {};
template <int I>
HRESULT STDMETHODCALLTYPE DetourDIGetDeviceState(void* self, DWORD cb, LPVOID data)
{
    game_asks_input(na::latency::InputCall::State, _ReturnAddress());
    const HRESULT r = g_orig_di_state[I](self, cb, data);
    if (SUCCEEDED(r) && data && cb) note_game_input();
    if (SUCCEEDED(r) && data && cb && lock_input_for_this_thread()) memset(data, 0, cb);
    return r;
}
template <int I>
HRESULT STDMETHODCALLTYPE DetourDIGetDeviceData(void* self, DWORD cb, void* events, LPDWORD inout, DWORD flags)
{
    game_asks_input(na::latency::InputCall::State, _ReturnAddress());
    const HRESULT r = g_orig_di_data[I](self, cb, events, inout, flags);
    if (SUCCEEDED(r) && events && inout && *inout && !flags) note_game_input();
    if (SUCCEEDED(r) && inout && lock_input_for_this_thread()) *inout = 0; // drained, not delivered
    return r;
}
// Startup worker only: optional input hooks must not lose to another installer.
bool install_input_function(void* target,void* detour,void** original) {
    if(!na::hooking::BeginInstallWait("overlay input"))return false;
    if(!na::hooking::PrepareHook(target,detour,original)){
        na::hooking::AbandonInstall();return false;
    }
    return na::hooking::CommitInstall();
}
void install_dinput_hooks()
{
    HMODULE m = LoadLibraryW(L"dinput8.dll"); // pinned: the hooked code must stay loaded
    if (!m) return;
    auto create = reinterpret_cast<PfnDI8Create>(GetProcAddress(m, "DirectInput8Create"));
    if (!create) return;
    static const GUID kIID_DI8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID kIID_DI8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    using PfnCreateDevice = HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, void**, void*);
    const GUID* iids[kDiSlots] = {&kIID_DI8W, &kIID_DI8A};
    void* states[kDiSlots] = {reinterpret_cast<void*>(&DetourDIGetDeviceState<0>), reinterpret_cast<void*>(&DetourDIGetDeviceState<1>)};
    void* datas[kDiSlots] = {reinterpret_cast<void*>(&DetourDIGetDeviceData<0>), reinterpret_cast<void*>(&DetourDIGetDeviceData<1>)};
    for (int i = 0; i < kDiSlots; ++i) {
        void* di = nullptr;
        if (FAILED(create(GetModuleHandleW(nullptr), 0x0800, *iids[i], &di, nullptr)) || !di) continue;
        void** di_vt = *reinterpret_cast<void***>(di);
        void* dev = nullptr;
        if (SUCCEEDED(reinterpret_cast<PfnCreateDevice>(di_vt[3])(di, kSysKeyboard, &dev, nullptr)) && dev) {
            void** vt = *reinterpret_cast<void***>(dev);
            void* st = vt[9], *dt = vt[10]; // GetDeviceState, GetDeviceData
            // The A and W interfaces may share one implementation: hook each function once.
            bool st_done = false, dt_done = false;
            for (void* t : g_di_targets) { st_done |= t == st; dt_done |= t == dt; }
            if (!st_done && install_input_function(st, states[i], reinterpret_cast<void**>(&g_orig_di_state[i]))) g_di_targets[i * 2] = st;
            if (!dt_done && install_input_function(dt, datas[i], reinterpret_cast<void**>(&g_orig_di_data[i]))) g_di_targets[i * 2 + 1] = dt;
            static_cast<IUnknown*>(dev)->Release();
        }
        static_cast<IUnknown*>(di)->Release();
    }
}
void install_input_hooks()
{
    na::native_present::RegisterGameModule(GetModuleHandleW(nullptr));
    install_dinput_hooks();
    HMODULE u = GetModuleHandleW(L"user32.dll");
    if (!u) return;
    struct { const char* name; void* detour; void** original; } specs[8] = {
        {"GetRawInputData", reinterpret_cast<void*>(&DetourGetRawInputData), reinterpret_cast<void**>(&g_orig_get_raw_input_data)},
        {"GetRawInputBuffer", reinterpret_cast<void*>(&DetourGetRawInputBuffer), reinterpret_cast<void**>(&g_orig_get_raw_input_buffer)},
        {"GetCursorPos", reinterpret_cast<void*>(&DetourGetCursorPos), reinterpret_cast<void**>(&g_orig_get_cursor_pos)},
        {"SetCursorPos", reinterpret_cast<void*>(&DetourSetCursorPos), reinterpret_cast<void**>(&g_orig_set_cursor_pos)},
        {"GetAsyncKeyState", reinterpret_cast<void*>(&DetourGetAsyncKeyState), reinterpret_cast<void**>(&g_orig_get_async_key_state)},
        {"GetKeyboardState", reinterpret_cast<void*>(&DetourGetKeyboardState), reinterpret_cast<void**>(&g_orig_get_keyboard_state)},
        {"GetKeyState", reinterpret_cast<void*>(&DetourGetKeyState), reinterpret_cast<void**>(&g_orig_get_key_state)},
        {"SetCursor", reinterpret_cast<void*>(&DetourSetCursor), reinterpret_cast<void**>(&g_orig_set_cursor)},
    };
    uint32_t n = 0;
    for (int i = 0; i < 8; ++i) {
        if(g_input_hook_targets[i]){++n;continue;}
        void* target = reinterpret_cast<void*>(GetProcAddress(u, specs[i].name));
        if(i==7 && g_fail_cursor_cleanup.exchange(false)){
            na::hooking::FailNextCommitEnableForTest(0);na::hooking::FailNextRemoveForTest();
        }
        const bool optional_unavailable=i==7 && g_fail_optional_input.load() && g_fail_optional_input.fetch_sub(1)>0;
        if (target && !optional_unavailable && install_input_function(target, specs[i].detour, specs[i].original)) {
            g_input_hook_targets[i] = target;
            ++n;
        } else {
            // Failed cleanup may retain a callable trampoline. Overwriting it
            // with the patched export can recurse into our own detour.
            if(!*specs[i].original)*specs[i].original=target;
        }
    }
    g_input_hooks.store(n, std::memory_order_release);
    const struct { const char* name; void* detour; } peek[2] = {
        {"PeekMessageW", reinterpret_cast<void*>(&DetourPeekMessage<0>)}, {"PeekMessageA", reinterpret_cast<void*>(&DetourPeekMessage<1>)}};
    for (int i = 0; i < 2; ++i) {
        void* target = g_peek_targets[i] ? nullptr : reinterpret_cast<void*>(GetProcAddress(u, peek[i].name));
        if (target && install_input_function(target, peek[i].detour, reinterpret_cast<void**>(&g_orig_peek_message[i]))) g_peek_targets[i] = target;
    }
    // Whenever the game is told a smaller screen (render-small or the fullscreen gate): its cursor clip is in
    // that smaller space. Unmapped, the real cursor is locked into the top-left part of the real screen
    // (first real game run of the gate: the bottom third of the screen could not be reached). In every game: what it asks
    // for while the menu is open waits until the menu closes.
    {
        const struct { const char* name; void* detour; void** original; } clip[2] = {
            {"ClipCursor", reinterpret_cast<void*>(&DetourClipCursor), reinterpret_cast<void**>(&g_orig_clip_cursor)},
            {"GetClipCursor", reinterpret_cast<void*>(&DetourGetClipCursor), reinterpret_cast<void**>(&g_orig_get_clip_cursor)},
        };
        for (int i = 0; i < 2; ++i) {
            if (g_clip_hook_targets[i]) continue;
            void* target = reinterpret_cast<void*>(GetProcAddress(u, clip[i].name));
            if (target && install_input_function(target, clip[i].detour, clip[i].original)) g_clip_hook_targets[i] = target;
            else if (!*clip[i].original) *clip[i].original = target;
        }
    }
}
void remove_input_hooks()
{
    for (void*& t : g_peek_targets) {
        if (t) na::hooking::Unhook(t);
        t = nullptr;
    }
    for (void*& t : g_clip_hook_targets) {
        if (t) na::hooking::Unhook(t);
        t = nullptr;
    }
    for (void*& t : g_di_targets) {
        if (t) na::hooking::Unhook(t);
        t = nullptr;
    }
    for (void*& t : g_input_hook_targets) {
        if (t) na::hooking::Unhook(t);
        t = nullptr;
    }
    g_input_hooks.store(0, std::memory_order_release);
}
// Originals for our own use (valid after install_input_hooks; plain exports otherwise).
inline BOOL real_get_cursor_pos(LPPOINT p) { return g_orig_get_cursor_pos ? g_orig_get_cursor_pos(p) : GetCursorPos(p); }
inline HCURSOR real_set_cursor(HCURSOR c) { return g_orig_set_cursor ? g_orig_set_cursor(c) : SetCursor(c); }
// The mouse buttons are read for the whole PC. With another program in front (a borderless game beside a browser) a click
// there is not a click in our menu.
inline bool game_in_front()
{
    DWORD owner = 0;
    const HWND front = GetForegroundWindow();
    return front && GetWindowThreadProcessId(front, &owner) && owner == GetCurrentProcessId();
}
inline SHORT real_get_async_key_state(int vk) { return g_orig_get_async_key_state ? g_orig_get_async_key_state(vk) : GetAsyncKeyState(vk); }
// The open menu makes keys read as not pressed for the game; our own key combinations read the real state.
inline SHORT real_get_key_state(int vk) { return g_orig_get_key_state ? g_orig_get_key_state(vk) : GetKeyState(vk); }
inline UINT real_get_raw_input_data(HRAWINPUT h, UINT cmd, LPVOID d, PUINT s, UINT hs)
{
    return g_orig_get_raw_input_data ? g_orig_get_raw_input_data(h, cmd, d, s, hs) : GetRawInputData(h, cmd, d, s, hs);
}

// Queue-type cache so ExecuteCommandLists never pays GetDesc per submit.
ID3D12CommandQueue* g_known_direct[8] = {};
ID3D12CommandQueue* g_known_other[8] = {};
std::atomic<uint32_t> g_known_direct_n{0}, g_known_other_n{0};

// ---- A48 host seam: submission scope + retained discovery queue ----
struct ExecuteSubscriber { ExecuteBeginFn begin; ExecuteEndFn end; void* user; };
std::atomic<ExecuteSubscriber*> g_exec_sub{nullptr};
ExecuteSubscriber g_exec_sub_storage{};
std::atomic<uint64_t> g_exec_ticket{0}, g_exec_scoped{0}, g_exec_nested{0};
struct DiscoverySubscriber { DeviceSeenFn device; QueueSeenFn queue; ListSeenFn list; void* user; };
std::atomic<DiscoverySubscriber*> g_disc_sub{nullptr};
DiscoverySubscriber g_disc_sub_storage{};
enum class SeenKind : uint32_t { Device = 1, Queue = 2, List = 3 };
struct SeenEntry { std::atomic<IUnknown*> object{nullptr}; std::atomic<uint32_t> kind{0}; };
constexpr uint32_t kSeenCapacity = 16;
SeenEntry g_seen[kSeenCapacity];
std::atomic<uint32_t> g_seen_write{0}, g_seen_read{0};
std::atomic<uint32_t> g_seen_queued{0}, g_seen_delivered{0}, g_seen_overflow{0};
// A49: one-shot announcements are latched only when the push SUCCEEDED; a
// device seen before any subscriber (or lost to overflow) is retried on the
// next opportunity (SubscribeDiscovery, every Execute) until delivered.
std::atomic<bool> g_device_announced{false};
std::atomic<uint32_t> g_queue_announced_mask{0}; // bit i = g_known_direct[i] delivered
std::atomic<ID3D12Device*> g_seen_device{nullptr};  // the game's device once the overlay initialised (held by g_state)
std::atomic<uint32_t> g_exec_active{0};          // Execute callbacks in flight (drained before Unsubscribe returns true)
std::atomic<uint32_t> g_unsubscribe_timeouts{0}, g_stop_incomplete{0}; // A50 seam stats

// Producer (any thread, lock-free, bounded): AddRef'd retention until delivery.
bool seen_push(SeenKind kind, IUnknown* object)
{
    if (!object || !g_disc_sub.load(std::memory_order_acquire)) return false;
    for (;;) {
        uint32_t w = g_seen_write.load(std::memory_order_acquire), r = g_seen_read.load(std::memory_order_acquire);
        if (w - r >= kSeenCapacity) { g_seen_overflow.fetch_add(1, std::memory_order_relaxed); return false; }
        if (g_seen_write.compare_exchange_weak(w, w + 1, std::memory_order_acq_rel)) {
            object->AddRef();
            SeenEntry& e = g_seen[w % kSeenCapacity];
            e.kind.store(static_cast<uint32_t>(kind), std::memory_order_relaxed);
            e.object.store(object, std::memory_order_release);
            g_seen_queued.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
}
// Retry pending one-shot announcements (device, known direct queues).
void announce_pending()
{
    if (!g_disc_sub.load(std::memory_order_acquire)) return;
    if (!g_device_announced.load(std::memory_order_acquire)) {
        ID3D12Device* dev = g_seen_device.load(std::memory_order_acquire); // published by ensure_init_locked
        if (dev && seen_push(SeenKind::Device, dev)) g_device_announced.store(true, std::memory_order_release);
    }
    uint32_t nd = g_known_direct_n.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < nd; ++i) {
        uint32_t bit = 1u << i;
        if (g_queue_announced_mask.load(std::memory_order_acquire) & bit) continue;
        if (seen_push(SeenKind::Queue, g_known_direct[i])) g_queue_announced_mask.fetch_or(bit, std::memory_order_acq_rel);
    }
}
// A55 status log (discovery thread only).
wchar_t g_status_log[MAX_PATH] = {};
bool g_menu_diagnostics = false;
void menu_note(const char* text) {
    if (!g_menu_diagnostics || !g_status_log[0]) return;
    HANDLE f = CreateFileW(g_status_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
    CloseHandle(f);
}
// Render-small test builds: a fatal exception anywhere in the process leaves a line (code,
// module+offset, thread) and a minidump next to the status log, so a crash that Windows
// does not report still has evidence. At most two dumps per process.
void status_note(const char* text) {
    if (!g_status_log[0]) return;
    HANDLE f = CreateFileW(g_status_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
    CloseHandle(f);
}
LONG CALLBACK crash_capture(EXCEPTION_POINTERS* e) {
    const DWORD code = e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionCode : 0;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
        code != 0xC0000409u /* stack buffer overrun / fail fast */ && code != 0xC0000374u /* heap corruption */ &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_PRIV_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    static std::atomic<int> count{0};
    const int n = count.fetch_add(1);
    if (n >= 2) return EXCEPTION_CONTINUE_SEARCH;
    void* at = e->ExceptionRecord->ExceptionAddress;
    HMODULE mod = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(at), &mod) && mod)
        GetModuleFileNameA(mod, name, MAX_PATH);
    const char* base = strrchr(name, '\\');
    char row[512];
    snprintf(row, sizeof(row), "crash code=0x%08lX at=%s+0x%llX thread=%lu info=%llu/%p mode=%u render_scale=%.3f\r\n", code,
             base ? base + 1 : name, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(at) - reinterpret_cast<uintptr_t>(mod)),
             GetCurrentThreadId(), e->ExceptionRecord->NumberParameters ? static_cast<unsigned long long>(e->ExceptionRecord->ExceptionInformation[0]) : 0ull,
             e->ExceptionRecord->NumberParameters > 1 ? reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]) : nullptr,
             na::settings::Get().j2_scale_mode.load(), na::present::RenderScale());
    status_note(row);
    wchar_t path[MAX_PATH]{};
    if (swprintf_s(path, L"%s.crash%d.dmp", g_status_log, n) > 0) na::freeze::WriteMiniDump(path, e);
    return EXCEPTION_CONTINUE_SEARCH;
}
int menu_fault(EXCEPTION_POINTERS* exception) {
    na::settings::MarkSessionFailed("crash");
    if (g_menu_diagnostics) {
        char row[180];
        snprintf(row, sizeof(row), "menu_fault code=0x%08lX address=%p thread=%lu\r\n",
                 exception->ExceptionRecord->ExceptionCode, exception->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
        menu_note(row);
        wchar_t path[MAX_PATH]{};
        if (swprintf_s(path, L"%s.menu.dmp", g_status_log) > 0)
            na::freeze::WriteMiniDump(path, exception);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
ULONGLONG g_status_last_tick = 0;
void append_status_text(const char* text, int n); // below
// Fullscreen gate test: its status lines (both API routes).
void write_gate_lines()
{
    if (!na::native_present::gate::Active()) return;
    char gate_text[512] = {}, size_text[512] = {}, screen_text[512] = {}, probe_text[1200] = {}, gate_line[2900];
    na::native_present::gate::FormatStatus(gate_text, sizeof gate_text);
    na::native_present::FormatSizeStatus(size_text, sizeof size_text);
    na::native_present::FormatScreenStatus(screen_text, sizeof screen_text);
    na::native_present::FormatSizeProbe(probe_text, sizeof probe_text);
    const int gate_n = snprintf(gate_line, sizeof gate_line, "%s\r\n%s\r\n%s\r\n%s\r\n", gate_text, size_text, screen_text, probe_text);
    if (gate_n > 0) append_status_text(gate_line, (std::min)(gate_n, int(sizeof gate_line - 1)));
}
void flush_events()
{
    std::vector<std::string> events = na::eventlog::Drain();
    if (events.empty()) return;
    std::string all;
    for (const std::string& e : events) all += e;
    append_status_text(all.data(), static_cast<int>(all.size()));
}
// Route B live Frame Generation, one line per status interval: written on both routes (the native DX11
// route returns early from write_status_line, so its x2 state was missing from the 5-second log).
// Our own video memory, item by item, beside the process figure (which holds the game's memory too): written on
// both routes (the native DX11 route returns early from write_status_line).
void write_vram_line()
{
    char vram_line[1536];
    int vn = na::vram::FormatLine(vram_line, sizeof(vram_line) - 160);
    if (vn <= 0) return;
    double process_mb = 0, budget_mb = 0, outside_mb = -1;
    const double ours_mb = na::vram::Mb(na::vram::TotalBytes());
    if (na::usage::VideoMemory(&process_mb, &budget_mb, &outside_mb))
        vn += std::snprintf(vram_line + vn, sizeof(vram_line) - size_t(vn), " process_mb=%.0f budget_mb=%.0f game_mb=%.0f outside_card_mb=%.0f", process_mb, budget_mb,
                            process_mb > ours_mb ? process_mb - ours_mb : 0.0, outside_mb);
    else vn += std::snprintf(vram_line + vn, sizeof(vram_line) - size_t(vn), " process_mb=unknown");
    vn += std::snprintf(vram_line + vn, sizeof(vram_line) - size_t(vn), "\r\n");
    append_status_text(vram_line, (std::min)(vn, int(sizeof(vram_line) - 1)));
}
int format_queue_line(char* lm, size_t size, const na::latency::Stats& latency, const na::present::Stats& pr)
{
    return snprintf(lm, size, "latency request=%d available=%u confirmed=%u game_sleep=%u sleep_interval_us=%u native_n=%llu native_ms=%.2f set=%d query=%d foreground=%u vrr=%u cpl_vsync=%u iflip=%u sync=%u flags=0x%X ready_ms=%.2f ready_p95=%.2f real_age_ms=%.2f real_age_p95=%.2f interval_ms=%.2f interval_p95=%.2f present_ms=%.2f backlog=%u\r\n", na::settings::Get().reflex_mode.load(), latency.available, latency.low_latency, latency.game_sleep, latency.sleep_interval_us, static_cast<unsigned long long>(latency.native_samples), latency.native_render_ms, latency.set_result, latency.query_result, latency.foreground, latency.fullscreen_vrr, latency.vsync_override, latency.independent_flip, pr.requested_sync, pr.requested_flags, pr.ready_age.mean, pr.ready_age.p95, pr.real_age.mean, pr.real_age.p95, pr.submit_interval.mean, pr.submit_interval.p95, pr.present_call.mean, pr.backlog);
}
int format_path_line(char* lm, size_t size, const na::latency::Stats& l)
{
    const auto w = na::on12::GetProxyWaitStats();
    return snprintf(lm, size, "reflex_path reading=%s reading_at_ms=%llu overlap_mode=%u overlap_result=%d async_result=%d driver_present_ms=%.3f driver_present_n=%u gpu_active_ms=%.3f gpu_active_n=%u input_other_thread=%llu late_input_frames=%llu pcl=%u real_calls=%llu real_accepted=%llu generated_calls=%llu generated_accepted=%llu real_id=%llu generated_id=%llu generated_index=%u async_marks=%llu async_errors=%llu proxy_before_input=%llu mean_ms=%.3f proxy_after_draw=%llu mean_ms=%.3f proxy_timeouts=%llu proxy_errors=%llu\r\n",
                    l.recent.confirmed && !l.recent.mixed ? "game" : "waiting", l.recent.confirmed ? l.recent.measured_at : 0ull, l.overlap_mode, l.overlap_result, l.async_result, l.driver_present_ms, l.driver_present_count,
                    l.gpu_active_ms, l.gpu_active_count, l.input_other_thread, l.late_input_frames, l.pcl_available, l.actual_real, l.accepted_real,
                    l.actual_generated, l.accepted_generated, l.last_real_frame, l.last_generated_frame,
                    l.last_generated_index, l.async_marks, l.async_errors, w.early, w.early ? w.early_us / (1000.0 * w.early) : 0.0,
                    w.late, w.late ? w.late_us / (1000.0 * w.late) : 0.0, w.timeouts, w.errors);
}
int format_reflex_line(char* lm, size_t size, const na::latency::Stats& latency)
{
    const bool pacer = na::latency::UsesFramePacer();
    const int raw = na::settings::Get().reflex_mode.load();
    const int sw = raw > 0 ? 1 : raw; // Low Latency Frame Pacing: Off or On
    const int slot = sw >= 0 && sw <= 2 ? sw : 0;
    return snprintf(lm, size, "reflex timing=%s switch=%s device=%s frames=%llu sleeps=%llu errors=%llu result=%d waited_ms=%.2f waited_p95=%.2f delay_ms=%.2f delay_p95=%.2f gpu_frame_ms=%.2f latency_query=%d polls=%llu polls_ok=%llu latest_poll_frames=%llu recent_ms=%.2f recent_frames=%u compare_off_ms=%.2f mode_set=%d driver_low_latency=%d cpu_to_present_ms=%.2f cpu_frames=%llu input_gpu_ms=%.2f input_frames=%u input_marks=%llu render_marks=%llu render_misses=%llu device_fallbacks=%llu fallback_reason=%s | session: off_ms=%.2f (%llu frames) on_ms=%.2f (%llu) boost_ms=%.2f (%llu) | chain_switches=%llu frame_generation_requested=%u why=\"%s\"\r\n",
                  na::latency::TimingName(latency.timing), sw == 0 ? "Off" : sw == 2 ? "On+Boost" : sw == 1 ? (pacer ? "Pacer" : "On") : "game", latency.present_device,
                  static_cast<unsigned long long>(latency.present_frames), static_cast<unsigned long long>(latency.present_sleeps),
                  static_cast<unsigned long long>(latency.present_errors), latency.present_result, latency.sleep_ms, latency.sleep_p95,
                  latency.native_render_ms, latency.render_p95, latency.gpu_frame_ms, latency.latency_result, latency.latency_polls,
                  latency.latency_polls_ok, latency.native_samples, latency.recent.Mean(), latency.recent.frames,
                  latency.recent.OffReference(GetTickCount64()),
                  latency.set_result, latency.status_valid ? static_cast<int>(latency.low_latency) : -1,
                  latency.cpu_to_present_ms[slot], latency.cpu_to_present_frames[slot],
                  latency.recent.InputMean(), latency.recent.inputs,
                  latency.input_samples, latency.render_boundaries, latency.render_misses, latency.device_fallbacks,
                  latency.fallback_reason,
                  latency.mode_ms[0], static_cast<unsigned long long>(latency.mode_frames[0]), latency.mode_ms[1], static_cast<unsigned long long>(latency.mode_frames[1]),
                  latency.mode_ms[2], static_cast<unsigned long long>(latency.mode_frames[2]), static_cast<unsigned long long>(latency.chain_switches),
                  na::settings::Get().fg_enabled.load() != 0 ? 1u : 0u, latency.timing_why);
}
void write_fglive_line()
{
    if (!na::present::LiveFrameGeneration()) return;
    na::fg::Stats fg = na::fg::GetStats();
    na::present::Stats pr = na::present::GetStats();
    {
        // Route B live Frame Generation: one line per status interval, every figure the RESULTS
        // section reads. Milliseconds are GPU time per real frame, last/average.
        const auto lv = na::present::GetLiveStats();
        const auto hud = na::j2::GetLiveHudStatsAnyApi();
        const auto file = na::fg::GetRuntimeFile();
        const float hud_last = hud.grab_ms + hud.redraw_ms + lv.hudcopy_ms + lv.paste_ms;
        const float hud_avg = hud.grab_avg + hud.redraw_avg + lv.hudcopy_avg + lv.paste_avg;
        char why[160] = {};
        const bool can = na::fg::Available(why, sizeof why);
        char fl[6144];
        char fg_choice[8] = "Off"; // the multiplier chosen (x2, x3), not a fixed word
        if (fg.enabled) snprintf(fg_choice, sizeof fg_choice, "x%u", fg.multiplier < 2 ? 2u : fg.multiplier);
        const int fn = snprintf(fl, sizeof fl,
            "fglive on=%u choice=%s can_run=%u active=%u real_fps=%.1f shown_fps=%.1f generated_shown=%llu real_frames=%llu inline_frames=%llu presenter_frames=%llu "
            "skipped{no_hudfree=%llu hud_search=%llu menu=%llu preparing=%llu runtime_veto=%llu runtime=%llu gen_dropped=%llu late=%llu} resets{cut=%llu other=%llu} "
            "hud{learned=%u method=\"%s\" grabs=%llu redraws=%llu skipped=%llu blended=%llu last_skip=\"%s\" verdict=\"%s\" submitted=%llu relearns=%llu cover{judged=%llu share_pct=%.1f dropped=%llu} split{state=%u skip=%u run=%u trials=%u} skip_counts=\"%s\"} "
            "ms{off=%.3f/%.3f fg_eval=%.3f/%.3f hud=%.3f/%.3f grab=%.3f redraw=%.3f hudcopy=%.3f paste=%.3f presenter=%.3f/%.3f total=%.3f/%.3f} "
            "vram_mb{budget=%llu usage=%llu extra=%llu} dlssg{path=\"%s\" version=%s loaded=%u} prepare=\"%s\" reason=\"%s\" why_not=\"%s\" waiting_ms=%u waiting=\"%s\" "
            "steady{setting=%s ready=%u corrected=%llu off_frames=%llu share_pct=%.2f ms=%.3f/%.3f dropped{gap=%llu reset=%llu no_motion=%llu relearn=%llu resize=%llu refused=%llu} why=\"%s\"} "
            "hud_move{variant=%s ready=%u frames=%llu pictures=%llu tiles{moving=%llu fixed=%llu} pixels{moving=%llu fixed=%llu} shift_px=%.2f "
            "pasted_t2{pair=%llu reset=%llu motion=%llu off=%llu size=%llu}} "
            "display{reported_hz=%.0f max_hz=%.0f dynamic=\"%s\" skipped_above_max=%llu} capture=\"%s\" "
            "real_slot{on=%u kept=%llu eased_out=%llu why=\"a frame without generated pictures keeps its real picture's slot\"}\r\n",
            fg.enabled, fg_choice, can ? 1u : 0u, fg.active, pr.base_fps, pr.shown_fps,
            static_cast<unsigned long long>(pr.generated_shown), static_cast<unsigned long long>(fg.real_frames),
            static_cast<unsigned long long>(lv.frames_inline), static_cast<unsigned long long>(lv.frames_worker),
            static_cast<unsigned long long>(lv.skipped_no_hudfree), static_cast<unsigned long long>(lv.skipped_hud_search), static_cast<unsigned long long>(lv.skipped_menu),
            static_cast<unsigned long long>(lv.skipped_preparing), static_cast<unsigned long long>(lv.skipped_veto),
            static_cast<unsigned long long>(fg.skipped), static_cast<unsigned long long>(pr.generated_dropped), static_cast<unsigned long long>(pr.late),
            static_cast<unsigned long long>(fg.resets_cut), static_cast<unsigned long long>(fg.resets_other),
            hud.learned, hud.method, static_cast<unsigned long long>(hud.grabs), static_cast<unsigned long long>(hud.redraws),
            static_cast<unsigned long long>(hud.skipped), static_cast<unsigned long long>(hud.blended_backgrounds), hud.last_skip, hud.verdict,
            static_cast<unsigned long long>(hud.submitted), static_cast<unsigned long long>(hud.relearns),
            static_cast<unsigned long long>(hud.cover_judged), double(hud.cover_share) * 100.0, static_cast<unsigned long long>(hud.cover_dropped),
            hud.split_state, hud.split_skip, hud.split_run, hud.split_trials, hud.skip_counts,
            lv.off_ms, lv.off_avg, lv.eval_ms, lv.eval_avg, hud_last, hud_avg, hud.grab_avg, hud.redraw_avg, lv.hudcopy_avg, lv.paste_avg,
            lv.copy_ms, lv.copy_avg, lv.eval_ms + hud_last + lv.copy_ms, lv.eval_avg + hud_avg + lv.copy_avg,
            static_cast<unsigned long long>(lv.vram_budget_mb), static_cast<unsigned long long>(lv.vram_usage_mb), static_cast<unsigned long long>(lv.extra_mb),
            file.path, file.version[0] ? file.version : "none", file.loaded ? 1u : 0u, lv.prepare, fg.reason, can ? "" : why, lv.waiting_ms, lv.waiting,
            lv.steady_on ? "On" : "Off", lv.steady_ready, static_cast<unsigned long long>(lv.steady_frames), static_cast<unsigned long long>(lv.steady_off_frames),
            lv.steady_share, lv.steady_ms, lv.steady_avg, static_cast<unsigned long long>(lv.steady_drop_gap), static_cast<unsigned long long>(lv.steady_drop_reset),
            static_cast<unsigned long long>(lv.steady_drop_motion), static_cast<unsigned long long>(lv.steady_drop_relearn),
            static_cast<unsigned long long>(lv.steady_drop_resize), static_cast<unsigned long long>(lv.steady_drop_refused), lv.steady_why,
            lv.move_on ? "hudpaste/moves-with-scene" : "hudpaste/screen-fixed", lv.move_ready,
            static_cast<unsigned long long>(lv.move_frames), static_cast<unsigned long long>(lv.move_pictures),
            static_cast<unsigned long long>(lv.move_tiles_moving), static_cast<unsigned long long>(lv.move_tiles_fixed),
            static_cast<unsigned long long>(lv.move_pixels_moving), static_cast<unsigned long long>(lv.move_pixels_fixed), lv.move_shift_px,
            static_cast<unsigned long long>(lv.move_fb_pair), static_cast<unsigned long long>(lv.move_fb_reset),
            static_cast<unsigned long long>(lv.move_fb_motion), static_cast<unsigned long long>(lv.move_fb_off),
            static_cast<unsigned long long>(lv.move_fb_size),
            lv.display_reported_hz, lv.display_max_hz, lv.display_dynamic, static_cast<unsigned long long>(lv.skipped_display), lv.capture,
            na::settings::Get().fg_real_slot.load(std::memory_order_relaxed) ? 1u : 0u,
            static_cast<unsigned long long>(lv.real_slot_kept), static_cast<unsigned long long>(lv.real_slot_ended));
        if (fn > 0) append_status_text(fl, (std::min)(fn, int(sizeof fl) - 1));
        static char last_why[160] = {};
        if (std::strcmp(last_why, why)) { // the log says WHY when it cannot run, once per change
            strncpy_s(last_why, why, _TRUNCATE);
            na::eventlog::Emit("fg_live", "%s", can ? "Frame Generation can run here." : why);
        }
        static char last_wait[200] = {};
        if (std::strcmp(last_wait, lv.waiting)) { // x2 on but nothing generated for over a second: say why, once per change
            strncpy_s(last_wait, lv.waiting, _TRUNCATE);
            na::eventlog::Emit("fg_live", "%s", lv.waiting[0] ? lv.waiting : "Frame Generation is no longer reporting a wait.");
        }
    }
}
// What the PC, this process and the card are doing (usage_sampler.hpp): on both APIs.
void write_usage_line()
{
    char text[1600];
    const int count = na::usage::FormatLine(text, sizeof text);
    if (count > 0) append_status_text(text, (std::min)(count, int(sizeof text) - 1));
}
// Command lists the game submitted, and those among them our hooks do not cover in full (note_list_hook_coverage).
std::atomic<uint64_t> g_lists_submitted{0}, g_lists_not_fully_hooked{0};

// Freeze watch, both APIs. Ten seconds without a picture from the game: it may be frozen, or it is loading, or closing. The
// stacks of all threads and a small dump are written while it lasts, and the session is marked, so that a game that never
// comes back starts carefully next time. When the pictures go on it was a pause: the mark and the dump go again, and nothing
// is switched off. (Every long loading used to count as a freeze: Frame Generation was switched off in the saved settings,
// and the next start came with everything off.)
void watch_for_freeze(ULONGLONG now)
{
    static na::freeze::Watchdog watchdog(10000);
    static wchar_t dump[MAX_PATH] = {};
    const uint64_t presents = g_presents.load(std::memory_order_relaxed); // advances on every presentation route
    const HWND window = g_pad_hwnd.load(std::memory_order_acquire);
    if (window && IsIconic(window)) watchdog.Rest(now); // minimised: many games draw nothing then
    const bool stalled_before = watchdog.Tripped();
    const uint64_t stalled_ms = watchdog.StalledMs(now);
    const bool stalled = watchdog.Check(presents, now);
    char text[2400];
    if (stalled_before && !watchdog.Tripped()) {
        na::settings::MarkSessionStalled(false);
        if (dump[0]) DeleteFileW(dump);
        dump[0] = 0;
        const int n = snprintf(text, sizeof text, "FREEZE over: the game presents again after about %llu ms; it was a pause, nothing is switched off\r\n",
                               static_cast<unsigned long long>(stalled_ms));
        if (n > 0) append_status_text(text, n);
    }
    if (!stalled) return;
    na::settings::MarkSessionStalled(true);
    na::recordings::TraceGpuProgress();
    const na::fg::Stats fg = na::fg::GetStats();
    const na::present::Stats pr = na::present::GetStats();
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(text, sizeof text, "%02u:%02u:%02u FREEZE or a long pause: no picture from the game for %llu ms (api=%s game_presents=%llu real_presents=%llu fg_active=%u count=%u backlog=%u). Thread stacks follow (innermost first).\r\n",
                     t.wHour, t.wMinute, t.wSecond, static_cast<unsigned long long>(watchdog.StalledMs(now)), na::on12::NativeRoute() ? "dx11" : "dx12",
                     static_cast<unsigned long long>(presents), static_cast<unsigned long long>(pr.presents_real), fg.active, fg.last_count, pr.backlog);
    if (n > 0) append_status_text(text, (std::min)(n, int(sizeof text) - 1));
    static na::freeze::Capture cap; // static: not on this thread's stack
    na::freeze::CaptureAllThreads(&cap);
    std::string stacks;
    n = snprintf(text, sizeof text, "FREEZE thread coverage: captured=%u found=%u capacity=%u\r\n", cap.thread_count, cap.threads_total, na::freeze::kMaxThreads);
    if (n > 0) stacks.append(text, static_cast<size_t>(n));
    for (uint32_t i = 0; i < cap.thread_count; ++i) {
        const uint32_t len = na::freeze::FormatStack(cap.threads[i], text, sizeof text);
        if (len) stacks.append(text, len).append("\r\n");
    }
    append_status_text(stacks.data(), static_cast<int>(stacks.size()));
    const HANDLE f = CreateFileW(g_status_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) { na::nr::trace::Dump(f); CloseHandle(f); }
    // Minidump beside the user settings (%LOCALAPPDATA%\NeuralAlias).
    const wchar_t* ini = na::settings::UserIniPath();
    if (!ini || !*ini) return;
    wcsncpy_s(dump, ini, _TRUNCATE);
    wchar_t* slash = wcsrchr(dump, L'\\');
    if (!slash) { dump[0] = 0; return; }
    swprintf_s(slash + 1, MAX_PATH - (slash + 1 - dump), L"freeze-%04u%02u%02u-%02u%02u%02u.dmp", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const bool ok = na::freeze::WriteMiniDump(dump);
    char dump_a[MAX_PATH];
    WideCharToMultiByte(CP_ACP, 0, dump, -1, dump_a, sizeof dump_a, nullptr, nullptr);
    n = snprintf(text, sizeof text, "FREEZE minidump %s: %s (removed again when the game goes on)\r\n", ok ? "written" : "FAILED", dump_a);
    if (n > 0) append_status_text(text, n);
    if (!ok) dump[0] = 0;
}

void write_status_line()
{
    na::settings::PollHiddenSettings(); // hidden ini keys stay live (at most one check a second)
    {   // Stall watch: this thread is not the game's presenting thread, so it can see a Present
        // that has not returned for two seconds and say which step it is in. Once per freeze.
        na::stall::Report frozen;
        while (na::stall::Peek(frozen))
            na::eventlog::Emit("stall", "state=still_inside where=%s held_ms=%llu step=\"%s\" step_ms=%llu why=\"the call has not returned to the game; this is the step it is in\"",
                               frozen.where, static_cast<unsigned long long>(frozen.total_ms), frozen.slowest, static_cast<unsigned long long>(frozen.slowest_ms));
    }
    if (!g_status_log[0]) return;
    ULONGLONG now = GetTickCount64();
    flush_events(); // timed transitions, written as soon as the discovery thread runs
    if (now - g_status_last_tick < 5000) return;
    const bool have_interval = g_status_last_tick != 0;
    const ULONGLONG elapsed = now - g_status_last_tick;
    g_status_last_tick = now;
    watch_for_freeze(now);
    if (na::j2::Configured() && !na::settings::AddedUpscalingAllowed()) {
        constexpr char status[] = "added upscaling: held off\r\n";
        append_status_text(status, sizeof status - 1);
    }
    if (na::on12::NativeRoute()) {
        na::native_d3d11::ReportEffectsDeviceRemoval();
        static uint64_t previous_frames = 0;
        const uint64_t frames = na::native11::Stats().frames;
        const double fps = have_interval && frames >= previous_frames
            ? double(frames - previous_frames) * 1000.0 / double(elapsed) : 0.0;
        previous_frames = frames;
        static char status[8192], line[8192 + 192]; // one writer thread; the line is past 3,500 characters on a busy game
        status[0] = line[0] = 0;
        na::on12::FormatStatus(status, sizeof status);
        SYSTEMTIME t{};
        GetLocalTime(&t);
        const int bytes = snprintf(line, sizeof line, "%02u:%02u:%02u fps=%.1f frame_ms=%.2f | %s\r\n",
                                   t.wHour, t.wMinute, t.wSecond, fps, fps > 0 ? 1000.0 / fps : 0.0, status);
        append_status_text(line, (std::min)(bytes, int(sizeof line) - 1));
        na::screen_colour::Tick(g_color_space.load(std::memory_order_acquire));
        char reflex[1280];
        const auto l = na::latency::GetStats();
        int count = format_queue_line(reflex, sizeof reflex, l, na::present::GetStats());
        if (count > 0) append_status_text(reflex, (std::min)(count, int(sizeof reflex) - 1));
        count = format_path_line(reflex, sizeof reflex, l);
        if (count > 0) append_status_text(reflex, (std::min)(count, int(sizeof reflex) - 1));
        count = format_reflex_line(reflex, sizeof reflex, l);
        if (count > 0) append_status_text(reflex, (std::min)(count, int(sizeof reflex) - 1));
        if (na::latency::UsesFramePacer()) {
            char shown[192];
            na::latency::PacerReading(shown, sizeof shown);
            count = snprintf(reflex, sizeof reflex, "pacer_reading menu_text=\"%s\"\r\n", shown);
            if (count > 0) append_status_text(reflex, (std::min)(count, int(sizeof reflex) - 1));
        }
        count = na::latency::RefreshHoldStatusLine(reflex, sizeof reflex);
        if (count > 0) append_status_text(reflex, (std::min)(count, int(sizeof reflex) - 1));
        count = na::latency::PacerStatusLine(reflex, sizeof reflex);
        if (count > 0) append_status_text(reflex, (std::min)(count, int(sizeof reflex) - 1));
        write_fglive_line();
        write_usage_line();
        write_vram_line();
        write_gate_lines();
        return;
    }
    {
        char el[160];
        const int en = snprintf(el, sizeof el, "event_log frame=%llu total=%llu dropped=%llu\r\n",
                                (unsigned long long)na::eventlog::Frame(),
                                (unsigned long long)na::eventlog::g_total.load(std::memory_order_relaxed),
                                (unsigned long long)na::eventlog::g_dropped.load(std::memory_order_relaxed));
        if (en > 0) append_status_text(el, (std::min)(en, int(sizeof el) - 1));
    }
    const na::dlss::Stats dlss = na::dlss::GetStats();
    na::nr::Stats nr = na::nr::GetStats();
    na::gputime::Stats gt = na::gputime::GetStats();
    na::fg::Stats fg = na::fg::GetStats();
    na::present::Stats pr = na::present::GetStats();
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[960];
    int n = snprintf(line, sizeof(line),
                     "%02u:%02u:%02u fps=%.1f frame_ms=%.2f dlss_gpu_ms=%.2f evaluates=%llu creates=%llu menu=%u | nr on=%u active=%u ms=%.2f evals=%llu skipped=%llu \"%s\" | fg on=%u active=%u mode=%s max=%ux count=%u supported=%u generated=%llu real=%llu skipped=%llu target=%.0f \"%s\" | presenter proxied=%u thread=%u base_fps=%.1f shown_fps=%.1f display_hz=%.0f fg_gpu_ms=%.2f avg=%.2f real_presents=%llu game_presents=%llu late=%llu dropped=%llu vetoed=%llu gen_dropped=%llu chain_releases=%u chain_flags=0x%X orphaned=%u\r\n",
                     t.wHour, t.wMinute, t.wSecond, g_fps.load(), g_frame_ms.load(), gt.avg_ms,
                     static_cast<unsigned long long>(dlss.evaluates), static_cast<unsigned long long>(dlss.features_created), g_open.load() ? 1u : 0u,
                     na::settings::Get().nr_enabled.load(), nr.active, nr.avg_ms, static_cast<unsigned long long>(nr.evaluates),
                     static_cast<unsigned long long>(nr.skipped), nr.reason,
                     fg.enabled, fg.active, fg.mode ? "dynamic" : "fixed", fg.multiplier, fg.last_count, fg.max_supported,
                     static_cast<unsigned long long>(fg.generated), static_cast<unsigned long long>(fg.real_frames),
                     static_cast<unsigned long long>(fg.skipped), fg.target_fps, fg.reason,
                     pr.proxied, pr.thread_mode, pr.base_fps, pr.shown_fps, pr.display_hz, pr.fg_ms, pr.fg_avg_ms,
                     static_cast<unsigned long long>(pr.presents_real), static_cast<unsigned long long>(pr.presents_game),
                     static_cast<unsigned long long>(pr.late), static_cast<unsigned long long>(pr.dropped),
                     static_cast<unsigned long long>(pr.vetoed), static_cast<unsigned long long>(pr.generated_dropped), pr.chain_releases, pr.chain_flags, pr.orphaned);
    if (n <= 0) return;
    HANDLE f = CreateFileW(g_status_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, line, static_cast<DWORD>((std::min)(n, static_cast<int>(sizeof(line)-1))), &written, nullptr);
    write_fglive_line();
    write_usage_line();
    write_vram_line();
    { // Shared GPU services: work done, errors and the last reason.
        const auto gs = na::gpu::GetStats();
        char fx[1024];
        const int fn = snprintf(fx, sizeof fx,
            "effects gpu_services{built=%u textures=%llu opens=%llu submits=%llu collections=%llu errors=%llu dispatches=%llu bindings=%llu retained=%llu}\r\n",
            gs.built ? 1u : 0u, (unsigned long long)gs.textures, (unsigned long long)gs.opens, (unsigned long long)gs.submits,
            (unsigned long long)gs.collections, (unsigned long long)gs.errors, (unsigned long long)gs.dispatches,
            (unsigned long long)gs.bindings, (unsigned long long)gs.retained);
        if (fn > 0) WriteFile(f, fx, DWORD((std::min)(fn, int(sizeof fx) - 1)), &written, nullptr);
        static uint64_t last_errors = 0;
        static ULONGLONG last_table_tick = 0;
        static uint64_t last_table_total = ~0ull;
        if (now - last_table_tick >= 60000) { // the game's sampler table, when it grew
            last_table_tick = now;
            uint64_t total = 0;
            const std::string table = na::observe::FormatSamplerTable(&total);
            if (total != last_table_total) {
                last_table_total = total;
                WriteFile(f, table.data(), DWORD(table.size()), &written, nullptr);
            }
        }
        if (gs.errors != last_errors) { na::eventlog::Emit("gpu_services", "errors=%llu was=%llu", (unsigned long long)gs.errors, (unsigned long long)last_errors); last_errors = gs.errors; }
    }
    {
        char source_line[256];
        const int source_bytes=snprintf(source_line,sizeof(source_line),"overlay_source=native native_presents=%llu presents=%llu pid=%lu queue_hits=%u buffer_queue=%u queue_misses=%u on12_queue_recovered=%u\r\n",
            static_cast<unsigned long long>(g_native_game_presents.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_presents.load(std::memory_order_relaxed)),GetCurrentProcessId(),
            g_swap_queue_hits.load(),g_swap_queue_observed.load(),g_swap_queue_misses.load(),g_swap_queue_on12_recovered.load());
        if(source_bytes>0)WriteFile(f,source_line,DWORD((std::min)(source_bytes,int(sizeof(source_line)-1))),&written,nullptr);
    }
    {
        char reason[160]{},failure_line[240]{};
        const auto count=na::hooking::InstallWaitFailures(reason,sizeof(reason));
        if(count){const auto bytes=snprintf(failure_line,sizeof(failure_line),"hook_install_wait_failures=%u last=%s\r\n",count,reason);
            WriteFile(f,failure_line,DWORD((std::min)(bytes,int(sizeof(failure_line)-1))),&written,nullptr);}
        if(const uint32_t threads=na::hooking::ThreadsNotFrozen()){
            const auto bytes=snprintf(failure_line,sizeof(failure_line),"hook_threads_not_stopped=%u (running game threads that could not be stopped while a hook was put in place)\r\n",threads);
            WriteFile(f,failure_line,DWORD((std::min)(bytes,int(sizeof(failure_line)-1))),&written,nullptr);}
    }
    char readiness[128]{};
    const auto readiness_bytes=snprintf(readiness,sizeof(readiness),"overlay_ready core=%u menu=%u initialized=%u input_hooks=%u/8\r\n",
        g_core_started.load()?1u:0u,g_menu_enabled.load()?1u:0u,g_initialized.load(),g_input_hooks.load());
    if(readiness_bytes>0)WriteFile(f,readiness,DWORD((std::min)(readiness_bytes,int(sizeof(readiness)-1))),&written,nullptr);
    char safe_line[144];const int safe_bytes=snprintf(safe_line,sizeof(safe_line),"safe_start=%u reason=%s renderer_ready=%u shared_writer=%u clean_exit_hook=%u\r\n",na::settings::SafeStart()?1u:0u,na::settings::SafeStartReason(),na::host::SessionReady()?1u:0u,na::settings::CanPersist()?1u:0u,na::host::CleanExitObserved()?1u:0u);
    if(safe_bytes>0)WriteFile(f, safe_line, static_cast<DWORD>((std::min)(safe_bytes, static_cast<int>(sizeof(safe_line)-1))), &written, nullptr);
    {static char on12_line[8192];const int on12_bytes=na::on12::FormatStatus(on12_line,sizeof(on12_line)-2);
     if(on12_bytes>0){WriteFile(f,on12_line,static_cast<DWORD>((std::min)(on12_bytes,static_cast<int>(sizeof(on12_line)-3))),&written,nullptr);WriteFile(f,"\r\n",2,&written,nullptr);}}
    if (na::on12::NativeRoute()) { // the interface search and the smaller window, on lines of their own: the one above is long
        char hud_line[2560];
        na::native_d3d11::PresentStatus(hud_line, sizeof hud_line);
        WriteFile(f, hud_line, static_cast<DWORD>(strlen(hud_line)), &written, nullptr); WriteFile(f, "\r\n", 2, &written, nullptr);
        if (na::native11::hud_free::FormatStatus(hud_line, sizeof hud_line) > 0) {
            WriteFile(f, hud_line, static_cast<DWORD>(strlen(hud_line)), &written, nullptr); WriteFile(f, "\r\n", 2, &written, nullptr);
        }
    }
    // Worker-thread snapshots only: no GPU waits or readbacks in callbacks.
    const auto fsr = na::ffx::GetStats();
    const auto xess = na::xess::GetStats();
    char upscalers[1024];
    int un = snprintf(upscalers, sizeof(upscalers),
        "upscalers fsr_hooks=%u fsr_contexts=%llu fsr_dispatches=%llu fsr_replaced=%llu fsr_fallbacks=%llu fsr_reason=\"%s\" xess_hooks=%u xess_inits=%llu xess_executes=%llu xess_replaced=%llu xess_fallbacks=%llu xess_reason=\"%s\" injector_evals=%llu injector_creates=%llu rejected=%llu ngx_result=0x%X reason=\"%s\"\r\n",
        fsr.hooked_functions, fsr.upscale_contexts, fsr.upscale_dispatches, fsr.replaced, fsr.fallbacks, fsr.reason,
        xess.hooked_functions, xess.contexts_initialized, xess.executes, xess.replaced, xess.fallbacks, xess.reason,
        dlss.evaluates, dlss.features_created, dlss.rejected, static_cast<unsigned>(dlss.last_ngx_result), dlss.reason);
    if (un > 0) WriteFile(f, upscalers, static_cast<DWORD>((std::min)(un, static_cast<int>(sizeof(upscalers) - 1))), &written, nullptr);
    {   // Every DLSS feature creation since the last block (flags: 1 IsHDR, 2 MVLowRes, 4 MVJittered,
        // 8 DepthInverted, 64 AutoExposure), so a changed DLSS state can be tied to a mode change.
        static uint64_t printed = 0;
        const uint64_t first = dlss.create_seq > 8 && printed < dlss.create_seq - 8 ? dlss.create_seq - 8 : printed;
        for (uint64_t s = first + 1; s <= dlss.create_seq; ++s) {
            const auto& c = dlss.creates[(s - 1) % 8];
            if (c.seq != s) continue;
            char crow[256];
            const int cn = snprintf(crow, sizeof(crow), "dlss_create seq=%llu view=0x%llX flags=0x%X hdr=%u autoexp=%u inverted=%u preset=%u quality=%u render=%ux%u out=%ux%u\r\n",
                                   static_cast<unsigned long long>(c.seq), static_cast<unsigned long long>(c.view), c.flags, (c.flags & 1u) ? 1u : 0u,
                                   (c.flags & 64u) ? 1u : 0u, (c.flags & 8u) ? 1u : 0u, c.preset, c.quality, c.rw, c.rh, c.ow, c.oh);
            if (cn > 0) WriteFile(f, crow, static_cast<DWORD>((std::min)(cn, static_cast<int>(sizeof(crow) - 1))), &written, nullptr);
        }
        printed = dlss.create_seq;
    }
    char pacing[256];
    int pn = snprintf(pacing, sizeof(pacing), "present_boundary returned=%llu thread=%lu hr=0x%08lX game_latency_handle=0x%llX queue=0x%llX\r\n",
                      static_cast<unsigned long long>(g_present_returns.load()), g_present_caller.load(),
                      static_cast<unsigned long>(g_present_result.load()),
                      static_cast<unsigned long long>(g_game_latency_handle.load()),
                      static_cast<unsigned long long>(g_present_queue_identity.load()));
    if (pn > 0) WriteFile(f, pacing, static_cast<DWORD>((std::min)(pn, static_cast<int>(sizeof(pacing)-1))), &written, nullptr);
    {
        const auto j2 = na::j2::GetStats();
        uint64_t mb_s = 0, mb_st = 0;
        na::observe::MipBiasCounts(&mb_s, &mb_st);
        uint64_t sel_depth = 0, sel_color = 0;
        na::observe::GetLiveSelection(&sel_depth, &sel_color);
        char jl[1536];
        int jn = snprintf(jl, sizeof(jl),
            "j2 on=%u active=%u depth=%llu color=%llu submissions=%llu frames=%llu no_selection=%llu no_scene_list=%llu no_state=%llu (colour %llu depth %llu) no_camera=%llu busy=%llu dlss_failed=%llu cuts=%llu camera_offset=%llu later_passes=%u duplicates=%llu jitter_writes=%llu cam_learned=%llu cam_scans=%llu inv_delta=%lld proj_delta=%lld proj_writes=%llu rebased=%llu mip_bias=%.2f biased_samplers=%llu biased_static=%llu post_cam=%llu post_depth=%llu other_cam=%llu reversed=%u preset=%u sharpness=%u nis_frames=%llu scene_batches=%u/%u target=%u waited=%llu post_scene=%llu inline=%u/%u cands=%llu inl_wait=%llu inl_rec=%llu inl_frames=%llu inl_refused=%llu shape=sub%u/mips%u/slices%u/msaa%u depth_slices%u/msaa%u size=%ux%u format=%u \"%s\"\r\n",
            na::j2::Enabled() ? 1u : 0u, j2.active ? 1u : 0u, static_cast<unsigned long long>(sel_depth), static_cast<unsigned long long>(sel_color),
            static_cast<unsigned long long>(j2.submissions), static_cast<unsigned long long>(j2.frames), static_cast<unsigned long long>(j2.no_selection),
            static_cast<unsigned long long>(j2.no_scene_list), static_cast<unsigned long long>(j2.no_state), static_cast<unsigned long long>(j2.no_state_color), static_cast<unsigned long long>(j2.no_state_depth), static_cast<unsigned long long>(j2.no_camera),
            static_cast<unsigned long long>(j2.busy), static_cast<unsigned long long>(j2.dlss_failed), static_cast<unsigned long long>(j2.cuts),
            static_cast<unsigned long long>(j2.camera_offset), j2.later_passes, static_cast<unsigned long long>(j2.duplicate_submissions), static_cast<unsigned long long>(j2.jitter_writes), static_cast<unsigned long long>(j2.camera_learned_hits), static_cast<unsigned long long>(j2.camera_scans), static_cast<long long>(j2.camera_inv_delta), static_cast<long long>(j2.camera_proj_delta), static_cast<unsigned long long>(j2.jitter_proj_writes), static_cast<unsigned long long>(j2.jitter_rebased), na::observe::SamplerMipBias(), static_cast<unsigned long long>(mb_s), static_cast<unsigned long long>(mb_st), static_cast<unsigned long long>(j2.post_camera_lists), static_cast<unsigned long long>(j2.post_depth_lists), static_cast<unsigned long long>(j2.other_camera_blocks), j2.depth_reversed ? 1u : 0u, dlss.feature_preset, na::settings::Get().j2_sharpness.load(), static_cast<unsigned long long>(j2.nis_frames), j2.scene_batches, j2.scene_batches_max, j2.scene_batches_target, static_cast<unsigned long long>(j2.waited_batches), static_cast<unsigned long long>(j2.post_scene_batches), j2.inline_mode, j2.inline_target, static_cast<unsigned long long>(j2.inline_candidates), static_cast<unsigned long long>(j2.inline_waited), static_cast<unsigned long long>(j2.inline_recorded), static_cast<unsigned long long>(j2.inline_frames), static_cast<unsigned long long>(j2.inline_refused), j2.color_sub, j2.color_mips, j2.color_slices, j2.color_samples, j2.depth_slices, j2.depth_samples, j2.width, j2.height, j2.color_format, j2.reason);
        if (jn > 0) WriteFile(f, jl, static_cast<DWORD>((std::min)(jn, static_cast<int>(sizeof(jl) - 1))), &written, nullptr);
        if (na::j2::ProjectionWindow()) {
            char wl[1800];
            const int wn = snprintf(wl, sizeof wl,
                "j2_window engaged=%u corner=%ux%u mode=%u frames=%llu missed=%llu engagements=%llu render=%ux%u out=%ux%u writes{vp=%llu inv=%llu proj=%llu prev=%llu} post_lists=%llu scissored=%llu restored=%llu derived{forward=%llu inverse=%llu kinds=\"%s\"} unpacked=%llu repeated=%llu fallbacks=%llu stale_repeats=%llu extra_cameras=%llu stale_samples=%llu blocks_capped=%llu blocks_dropped=%llu blocks_per_frame=%.0f slot_per_frame=%.1f probed_out_per_frame=%.0f derived_skipped=%llu patches=%llu refused=%llu cpu_us_per_frame=%.1f cpu_max_us_call=%llu last_unpacked=\"%s\" note=\"%s\"\r\n",
                j2.window_engaged ? 1u : 0u, j2.window_w, j2.window_h, na::settings::Get().j2_scale_mode.load(),
                (unsigned long long)j2.window_frames, (unsigned long long)j2.window_missed, (unsigned long long)j2.window_engagements,
                j2.render_w, j2.render_h, j2.out_w, j2.out_h,
                (unsigned long long)j2.window_vp_writes, (unsigned long long)j2.window_inv_writes, (unsigned long long)j2.window_proj_writes,
                (unsigned long long)j2.window_prev_writes, (unsigned long long)j2.window_post_lists,
                (unsigned long long)na::j2::ProjectionWindowScissored(), (unsigned long long)na::j2::ProjectionWindowScissorRestored(),
                (unsigned long long)j2.window_derived_forward, (unsigned long long)j2.window_derived_inverse, j2.window_derived_note,
                (unsigned long long)j2.window_unpacked, (unsigned long long)j2.window_repeated, (unsigned long long)j2.window_repeat_fallbacks,
                (unsigned long long)j2.window_repeat_stale, (unsigned long long)j2.window_extra_cameras,
                (unsigned long long)j2.window_stale_samples, (unsigned long long)j2.jitter_blocks_capped, (unsigned long long)j2.jitter_blocks_dropped,
                j2.frames ? double(j2.jitter_blocks_scanned) / double(j2.frames) : 0.0, j2.frames ? double(j2.jitter_slot_blocks) / double(j2.frames) : 0.0,
                j2.frames ? double(j2.jitter_blocks_probed_out) / double(j2.frames) : 0.0,
                (unsigned long long)j2.window_derived_skipped, (unsigned long long)j2.jitter_patches,
                (unsigned long long)j2.jitter_patches_refused,
                j2.frames ? double(j2.jitter_cpu_us) / double(j2.frames) : 0.0, (unsigned long long)j2.jitter_cpu_max_us,
                j2.window_unpacked_note, j2.window_note);
            if (wn > 0) WriteFile(f, wl, DWORD((std::min)(wn, int(sizeof wl - 1))), &written, nullptr);
        }
        if (na::native_present::gate::Active()) { // fullscreen gate test
            char gate_text[512] = {}, size_text[512] = {}, screen_text[512] = {}, probe_text[1200] = {}, gate_line[2900];
            na::native_present::gate::FormatStatus(gate_text, sizeof gate_text);
            na::native_present::FormatSizeStatus(size_text, sizeof size_text);
            na::native_present::FormatScreenStatus(screen_text, sizeof screen_text);
            na::native_present::FormatSizeProbe(probe_text, sizeof probe_text);
            const int gate_n = snprintf(gate_line, sizeof gate_line, "%s\r\n%s\r\n%s\r\n%s\r\n", gate_text, size_text, screen_text, probe_text);
            if (gate_n > 0) WriteFile(f, gate_line, DWORD((std::min)(gate_n, int(sizeof gate_line - 1))), &written, nullptr);
        }
        na::screen_colour::Tick(g_color_space.load(std::memory_order_acquire));
        if (na::j2::RenderSmall()) { // render-small S1/S2 counters (the formatters)
            char size_text[512] = {}, input_text[512] = {}, screen_text[512] = {}, size_line[1600];
            na::native_present::FormatSizeStatus(size_text, sizeof size_text);
            na::native_present::FormatInputStatus(input_text, sizeof input_text);
            na::native_present::FormatScreenStatus(screen_text, sizeof screen_text);
            const int size_n = snprintf(size_line, sizeof size_line, "%s\r\n%s\r\n%s\r\n", size_text, input_text, screen_text);
            if (size_n > 0) WriteFile(f, size_line, DWORD((std::min)(size_n, int(sizeof size_line - 1))), &written, nullptr);
        }
        if (na::native_present::SizeProbeInstalled()) { // read-only size-query probe ([present] size_probe=1)
            char probe[2400] = {};
            na::native_present::FormatSizeProbe(probe, sizeof probe - 2);
            const size_t probe_n = std::strlen(probe);
            if (probe_n) { probe[probe_n] = '\r'; probe[probe_n + 1] = '\n'; WriteFile(f, probe, DWORD(probe_n + 2), &written, nullptr); }
        }
        { // Hook cost (2026-11-05): where the CPU time inside our hooks goes
            char hl[2400];
            na::observe::FormatHookCost(hl, sizeof hl - 2);
            const size_t hn = std::strlen(hl);
            if (hn) { hl[hn] = '\r'; hl[hn + 1] = '\n'; WriteFile(f, hl, DWORD(hn + 2), &written, nullptr); }
            char rf[1024];
            const int rn = na::observe::FormatReadFilter(rf, sizeof rf - 2);
            if (rn > 0 && size_t(rn) < sizeof rf - 2) { rf[rn] = '\r'; rf[rn + 1] = '\n'; WriteFile(f, rf, DWORD(rn + 2), &written, nullptr); }
            const int dn = na::observe::FormatDrawRuns(rf, sizeof rf - 2);
            if (dn > 0 && size_t(dn) < sizeof rf - 2) { rf[dn] = '\r'; rf[dn + 1] = '\n'; WriteFile(f, rf, DWORD(dn + 2), &written, nullptr); }
        }
        { // Viewport jitter ([j2] viewport_jitter): real samples through the game's viewports
            const auto vps = na::observe::GetViewportJitterStats();
            char vl[1200];
            const int vn = snprintf(vl, sizeof vl,
                "viewport_jitter mode=%d frames=%llu declared_list=%llu declared_submitted=%llu declared_none=%llu other_frame=%llu scene_draws=%llu sets=%llu restores=%llu unknown_viewports=%llu centered_layer_lists=%llu/%llu "
                "aligned_shader_depth_draws=%llu shader_depth_refused{no_layer=%llu not_read=%llu writes_layer=%llu one_target=%llu viewport=%llu} "
                "referee_still_meshes{asked=%d asks=%llu moved_draws=%llu} variant=%s overlays_moved=%llu "
                "left_on_game_grid{other_target=%llu own_viewport=%llu rule_off=%llu after_handover=%llu stationary_source=%llu} "
                "screen_passes_on_game_grid=%llu small_overlays_moved=%llu\r\n",
                na::settings::Get().j2_viewport_jitter.load(), (unsigned long long)j2.vpj_frames, (unsigned long long)j2.vpj_from_list,
                (unsigned long long)j2.vpj_from_submitted, (unsigned long long)j2.vpj_none, (unsigned long long)j2.vpj_other_frame,
                (unsigned long long)vps.draws, (unsigned long long)vps.sets, (unsigned long long)vps.restores, (unsigned long long)vps.unknown,
                (unsigned long long)vps.local_layers, (unsigned long long)vps.submitted_layers,
                (unsigned long long)vps.shader_depth, (unsigned long long)vps.shader_depth_refused.no_layer,
                (unsigned long long)vps.shader_depth_refused.not_read, (unsigned long long)vps.shader_depth_refused.writes_layer,
                (unsigned long long)vps.shader_depth_refused.one_target, (unsigned long long)vps.shader_depth_refused.viewport,
                vps.still_asked ? 1 : 0, (unsigned long long)vps.still_asks, (unsigned long long)vps.still_moved,
                vps.overlays ? "jitter/scene-overlays" : "jitter/depth-tested-only", (unsigned long long)vps.overlay_moved,
                (unsigned long long)vps.left.other_target, (unsigned long long)vps.left.own_viewport,
                (unsigned long long)vps.left.rule_off, (unsigned long long)vps.left.after_handover,
                (unsigned long long)vps.left.stationary_source, (unsigned long long)na::observe::ScreenPassesLeftStill(),
                (unsigned long long)vps.small_overlays);
            if (vn > 0) WriteFile(f, vl, DWORD((std::min)(vn, int(sizeof vl - 1))), &written, nullptr);
            // WHY (jitter/small-overlays-by-cover): what became of the draws of two triangles or fewer, and for which reason.
            const auto sc = na::smallcover::Get();
            const int sn = snprintf(vl, sizeof vl,
                "small_draws what=\"draws of two triangles or fewer into the scene without a depth test, counted since the start\" "
                "moved_reads_no_frame_picture=%llu moved_measured_small=%llu still_not_measured_yet=%llu still_pipeline_covers_the_screen=%llu "
                "still_scissor_or_stencil_cuts_it=%llu "
                "still_reads_layer_on_game_grid=%llu still_other_viewport_or_rule_off=%llu pipelines{small=%u full_screen=%u small_then_full_screen=%u} "
                "pixel_counts_read=%llu pixel_counts_skipped_busy=%llu pixel_counts_never_returned=%llu pixel_counts_in_bundles=%llu\r\n",
                (unsigned long long)(vps.small_overlays >= vps.small_draws.by_cover ? vps.small_overlays - vps.small_draws.by_cover : 0),
                (unsigned long long)vps.small_draws.by_cover, (unsigned long long)vps.small_draws.unmeasured, (unsigned long long)vps.small_draws.covers_screen,
                (unsigned long long)vps.small_draws.cut,
                (unsigned long long)vps.small_draws.stationary_source, (unsigned long long)vps.small_draws.other_place, sc.small_ones, sc.whole, sc.mixed,
                (unsigned long long)sc.measured, (unsigned long long)sc.busy, (unsigned long long)sc.abandoned, (unsigned long long)sc.unsupported);
            if (sn > 0) WriteFile(f, vl, DWORD((std::min)(sn, int(sizeof vl - 1))), &written, nullptr);
        }
        { // anisotropic filtering (automatic, hidden [j2] anisotropic_filter): level/action = in use;
          // static = changed in the twins in use; af_auto = what the detector saw and decided, and why
            const auto as = na::observe::GetAnisoStats();
            char al[520];
            const auto det = na::af::Global().Get();
            int an = na::af::Detector::Format(det, al, sizeof al - 2);
            if (an > 0 && an < int(sizeof al - 2)) { al[an++] = '\r'; al[an++] = '\n'; WriteFile(f, al, DWORD(an), &written, nullptr); }
            an = snprintf(al, sizeof al, "anisotropic level=%u action=%s setting=%d samplers=%llu static=%llu already=%llu native_surface=%llu native_16=%llu create_sampler=%llu create_sampler2=%llu\r\n",
                as.level, na::af::ActionName(as.action), na::settings::Get().af_mode.load(), (unsigned long long)as.samplers,
                  (unsigned long long)as.static_samplers, (unsigned long long)as.already,
                  (unsigned long long)as.native_surface,(unsigned long long)as.native_16,
                  (unsigned long long)as.sampler_calls,(unsigned long long)as.sampler2_calls);
            if (an > 0) WriteFile(f, al, DWORD((std::min)(an, int(sizeof al - 1))), &written, nullptr);
            const auto drv = na::fg::preset::GetAnisoOverride();
            const int dn = snprintf(al, sizeof al, "driver_af available=%u app_profile=%u selector=%u level=%u start{known=%u selector=%u level=%u} forced_this_run=%u limits16=%u source{selector=%u level=%u}\r\n",
                drv.available ? 1u : 0u, drv.app_profile ? 1u : 0u, drv.selector, drv.level, drv.start_known ? 1u : 0u, drv.start_selector, drv.start_level, drv.ForcedThisRun() ? 1u : 0u, drv.Limits(16) ? 1u : 0u, drv.selector_location,drv.level_location);
            if (dn > 0) WriteFile(f, al, DWORD((std::min)(dn, int(sizeof al - 1))), &written, nullptr);
        }
        if (na::j2::RenderSmall()) { // P4-4 render-small: one line per status write
            const auto ps = na::present::GetStats();
            char sl[900];
            const int sn = snprintf(sl, sizeof sl,
                "native_present mode=%u scale=%.3f proxies=%ux%u native=%ux%u scene=%ux%u deferred=%llu dlss=%llu stretched=%llu failed=%llu dlss_refused=%llu sharpened=%llu sharpness=%u hud_nis_frames=%llu hud_nis=%u presenter_upscaled=%llu presenter_kept_old=%llu presenter_repeated=%llu dlss_in=%ux%u dlss_out=%ux%u jitter_phases=%u mip_bias=%.2f present_source=%llu present_refused=%llu depth_clears=%u dlaa_fresh=%llu jshift=%llu present_why=\"%s\" note=\"%s\"\r\n",
                na::settings::Get().j2_scale_mode.load(), na::present::RenderScale(), ps.scaled_w, ps.scaled_h, ps.native_w, ps.native_h,
                j2.width, j2.height, (unsigned long long)j2.small_deferred, (unsigned long long)j2.small_dlss,
                (unsigned long long)j2.small_stretched, (unsigned long long)j2.small_failed, (unsigned long long)j2.small_dlss_failed,
                (unsigned long long)j2.small_sharpened, na::settings::Get().j2_sharpness.load(),
                (unsigned long long)j2.small_hud, na::settings::Get().j2_hud_nis.load(),
                (unsigned long long)ps.upscaled, (unsigned long long)ps.upscale_failed, (unsigned long long)ps.miss_repeated, j2.small_rw, j2.small_rh, j2.small_ow, j2.small_oh,
                j2.jitter_phases, na::observe::SamplerMipBias(), (unsigned long long)j2.small_present_source,
                (unsigned long long)j2.small_present_refused, j2.depth_clears_last, (unsigned long long)j2.dlaa_fresh_features, (unsigned long long)j2.jitter_shifted, j2.small_present_why, j2.small_note);
            if (sn > 0) WriteFile(f, sl, DWORD((std::min)(sn, int(sizeof sl - 1))), &written, nullptr);
            {
                char wl[320];
                const int wn = snprintf(wl, sizeof wl,
                    "jitter_witness frames=%llu windows=%llu last_window{tested=%llu unshifted=%llu shifted=%llu} unseen_now=%u unseen_count=%llu retests=%llu final_colour{convention=%u epoch=%llu changes=%llu}\r\n",
                    (unsigned long long)j2.witness_frames, (unsigned long long)j2.witness_windows, (unsigned long long)j2.witness_tested,
                    (unsigned long long)j2.witness_unshifted, (unsigned long long)j2.witness_shifted, j2.jitter_unseen ? 1u : 0u,
                    (unsigned long long)j2.jitter_unseen_count, (unsigned long long)j2.jitter_retests,
                    j2.jitter_input_convention, (unsigned long long)j2.jitter_input_epoch, (unsigned long long)j2.jitter_input_changes);
                if (wn > 0) WriteFile(f, wl, DWORD((std::min)(wn, int(sizeof wl - 1))), &written, nullptr);
            }
            {
                char hl[320];
                const int hn = snprintf(hl, sizeof hl,
                    "hud_fallback on=%u frames=%llu applied=%llu learn_only=%llu last{mask_px=%u tested_px=%u cover_permille=%u}\r\n",
                    na::j2::HudMaskEnabled() ? 1u : 0u, (unsigned long long)j2.hud_fb_frames, (unsigned long long)j2.hud_fb_applied,
                    (unsigned long long)j2.hud_fb_learn_only, j2.hud_fb_mask_px, j2.hud_fb_tested_px, j2.hud_fb_cover_permille);
                if (hn > 0) WriteFile(f, hl, DWORD((std::min)(hn, int(sizeof hl - 1))), &written, nullptr);
            }
            char full_hud_status[320]{};
            na::j2::full_hud12::FormatStatus(full_hud_status, sizeof full_hud_status);
            const std::string hud = na::j2::native_hud::StatusLine() + " composited=" + std::to_string(j2.small_hud_layer) +
                " chain_fmt=" + std::to_string(g_presented_format.load(std::memory_order_relaxed)) +
                " color_space=" + std::to_string(g_color_space.load(std::memory_order_acquire)) + " " + full_hud_status + "\r\n";
            WriteFile(f, hud.data(), DWORD(hud.size()), &written, nullptr);
            if (na::j2::hud_unblend::Configured()) {
                const std::string ub = na::j2::hud_unblend::StatusLine() + " composited=" + std::to_string(j2.small_hud_layer) + "\r\n" +
                                       na::diag::crumbs::StatusLine() + "\r\n" + na::gpu::mem::StatusLine() + "\r\n";
        const auto background=na::background::GetStats();char background_line[240];
        const int background_bytes=std::snprintf(background_line,sizeof background_line,"background workers=%u active=%u pending=%u accepted=%llu completed=%llu failed=%llu rejected=%llu\r\n",
            background.workers,background.active,background.pending,(unsigned long long)background.accepted,(unsigned long long)background.completed,
            (unsigned long long)background.failed,(unsigned long long)background.rejected);
        if(background_bytes>0)WriteFile(f,background_line,DWORD((std::min)(background_bytes,int(sizeof background_line-1))),&written,nullptr);
                WriteFile(f, ub.data(), DWORD(ub.size()), &written, nullptr);
            }
            {
                const std::string trace = na::j2::native_hud::TakeTrace();
                if (!trace.empty()) WriteFile(f, trace.data(), DWORD(trace.size()), &written, nullptr);
            }
        }
        if(na::scale::native::Available()) {
            const auto native=na::scale::native::GetStats();char native_line[640];
            const int native_n=std::snprintf(native_line,sizeof native_line,"native_scale mode=%u controlled=%u confirmed=%u fraction=%.7f thread=%u ticks=%llu applies=%llu requests=%llu scene=%ux%u output=%ux%u evaluations=%llu reason=\"%s\"\r\n",
                native.mode,native.controlled,native.confirmed,native.fraction,native.thread,(unsigned long long)native.ticks,(unsigned long long)native.applies,
                (unsigned long long)native.requests,native.render_w,native.render_h,native.out_w,native.out_h,(unsigned long long)native.evaluation,native.reason);
            if(native_n>0)WriteFile(f,native_line,DWORD((std::min)(native_n,int(sizeof native_line-1))),&written,nullptr);
            const auto b=na::j2::GetNativeBridgeStats();char bridge_line[768];
            const int bridge_n=std::snprintf(bridge_line,sizeof bridge_line,"native_bridge reduced=%d hints=%llu examined=%llu candidates=%llu recorded=%llu record_failed=%llu source_size=%llu no_destination=%llu ambiguous=%llu draw_state=%llu viewport=%llu src=%ux%u/%u full_target=%ux%u/%u game_applies=%llu refusals=%llu thread_changes=%llu reason=\"%s\"\r\n",
                b.reduced?1:0,(unsigned long long)b.hints,(unsigned long long)b.examined,(unsigned long long)b.candidates,(unsigned long long)b.recorded,
                (unsigned long long)b.record_failed,(unsigned long long)b.source_size,(unsigned long long)b.no_destination,(unsigned long long)b.ambiguous,
                (unsigned long long)b.draw_state,(unsigned long long)b.viewport,b.src_w,b.src_h,b.src_fmt,b.seen_w,b.seen_h,b.seen_fmt,
                (unsigned long long)native.game_applies,(unsigned long long)native.refusals,(unsigned long long)native.thread_changes,b.reason);
            if(bridge_n>0)WriteFile(f,bridge_line,DWORD((std::min)(bridge_n,int(sizeof bridge_line-1))),&written,nullptr);
            char delivery_line[1600];
            const int delivery_n=std::snprintf(delivery_line,sizeof delivery_line,"native_delivery delivered=%llu first_frame=%llu streak=%llu best_streak=%llu order_refused=%llu later_written=%llu stages{%s} probe{%s} refusals{%s}\r\n",
                (unsigned long long)b.delivered,(unsigned long long)b.first_delivery_frame,(unsigned long long)b.streak,(unsigned long long)b.best_streak,
                (unsigned long long)b.order_refused,(unsigned long long)b.later_written,b.stages,b.probe,b.refusals);
            if(delivery_n>0)WriteFile(f,delivery_line,DWORD((std::min)(delivery_n,int(sizeof delivery_line-1))),&written,nullptr);
            char steps_line[1024];
            const int steps_n=std::snprintf(steps_line,sizeof steps_line,"native_steps gated=%llu full=%llu examined=%llu no_input=%llu ambiguous=%llu partial=%llu candidates=%llu recorded=%llu failed=%llu ungated_full=%llu budget=%llu aux=%llu late{staged=%llu changed=%llu same=%llu resolved=%llu inline=%llu inline_held{producer=%llu state=%llu}} snap{closes=%llu depth_unknown=%llu format=%llu no_slot=%llu taken=%llu} steps{%s}\r\n",
                (unsigned long long)b.st_gated,(unsigned long long)b.st_full,(unsigned long long)b.st_examined,(unsigned long long)b.st_no_input,
                (unsigned long long)b.st_ambiguous,(unsigned long long)b.st_draw_state,(unsigned long long)b.st_candidates,(unsigned long long)b.st_recorded,
                (unsigned long long)b.st_failed,(unsigned long long)b.st_ungated_full,(unsigned long long)b.st_budget,(unsigned long long)b.st_aux,
                (unsigned long long)b.st_late_staged,(unsigned long long)b.st_late_changed,(unsigned long long)b.st_late_same,(unsigned long long)b.st_late_resolved,(unsigned long long)b.st_late_inline,
                (unsigned long long)b.st_late_no_producer,(unsigned long long)b.st_late_no_state,
                (unsigned long long)b.snap_closes,(unsigned long long)b.snap_depth_unknown,(unsigned long long)b.snap_format,(unsigned long long)b.snap_no_slot,(unsigned long long)b.snap_taken,b.steps);
            if(steps_n>0)WriteFile(f,steps_line,DWORD((std::min)(steps_n,int(sizeof steps_line-1))),&written,nullptr);
            char trace_text[4096];uint64_t traces=0;na::j2::NativeTraceResult(trace_text,sizeof trace_text,&traces);
            char trace_line[4400];
            const int trace_n=std::snprintf(trace_line,sizeof trace_line,"native_trace traces=%llu redirect_submitted=%llu producer_state_imported=%llu last{%s}\r\n",
                (unsigned long long)traces,(unsigned long long)b.redirect_submitted,(unsigned long long)b.depth_state_refused,trace_text);
            if(trace_n>0)WriteFile(f,trace_line,DWORD((std::min)(trace_n,int(sizeof trace_line-1))),&written,nullptr);
        }
        if (na::scale::SliderRouteActive()) {
            // P4-4 slider route: what our mode did to the game's render scale (start-up and live).
            const auto rh = na::scale::GetReadHookStats();
            const auto lv = na::scale::GetLiveStats();
            const auto dr = na::scale::GetDriverStats();
            char sl[1400];
            const int sn = snprintf(sl, sizeof(sl),
                "scale mode=%d fraction=%.4f requested=%.4f baseline_w=%u scene=%ux%u judged=%u changed=%u unchanged=%u state=\"%s\" "
                "read files=%llu patched=%llu restored=%llu unpatched=%llu async=%llu utf16=%llu mapped=%llu adopted=%llu key=%s original=%.6f file=\"%s\" note=\"%s\" "
                "live result=%s tagged=%u tag=%.6f hits=%u/%u candidates=%u trying=%d control=%d writes=%u restores=%u scanned_kb=%llu scan_ms=%llu live_note=\"%s\"\r\n",
                dr.mode, dr.fraction, dr.requested, dr.baseline_w, j2.width, j2.height, dr.judged, dr.changed, dr.unchanged, dr.state,
                static_cast<unsigned long long>(rh.files_opened), static_cast<unsigned long long>(rh.reads_patched),
                static_cast<unsigned long long>(rh.writes_restored), static_cast<unsigned long long>(rh.reads_unpatched),
                static_cast<unsigned long long>(rh.reads_async), static_cast<unsigned long long>(rh.reads_utf16),
                static_cast<unsigned long long>(rh.files_mapped),
                static_cast<unsigned long long>(rh.handles_adopted), rh.key, rh.original, rh.file, rh.note,
                na::scale::LiveResultName(lv.result), lv.tagged ? 1u : 0u, lv.tag, lv.float_hits, lv.double_hits, lv.candidates, lv.trying, lv.control,
                lv.writes, lv.restores, static_cast<unsigned long long>(lv.scanned_kb), static_cast<unsigned long long>(lv.scan_ms), lv.note);
            if (sn > 0) WriteFile(f, sl, static_cast<DWORD>((std::min)(sn, static_cast<int>(sizeof(sl) - 1))), &written, nullptr);
        }
        {
            char cl[560]; // camera choice and loss reasons (Sniper steep-view flicker, 2026-11-01)
            const int cn = snprintf(cl, sizeof(cl),
                "j2_camera contested=%llu alternatives=%llu lost_unread=%llu lost_no_vp=%llu lost_no_inverse=%llu lost_capped=%llu other_cam=%llu jitter_slot_other=%llu inverse_computed=%llu bootstrapped=%llu "
                "other_lens=%llu last_other_lens{sx=%.5g sy=%.5g camera_sx=%.5g camera_sy=%.5g} zoom_followed=%llu\r\n",
                static_cast<unsigned long long>(j2.camera_contested), static_cast<unsigned long long>(j2.camera_alternatives),
                static_cast<unsigned long long>(j2.camera_lost_unread), static_cast<unsigned long long>(j2.camera_lost_no_vp),
                static_cast<unsigned long long>(j2.camera_lost_no_inverse), static_cast<unsigned long long>(j2.camera_lost_capped),
                static_cast<unsigned long long>(j2.other_camera_blocks), static_cast<unsigned long long>(j2.jitter_slot_other_camera),
                static_cast<unsigned long long>(j2.camera_inverse_computed), static_cast<unsigned long long>(j2.camera_bootstrapped),
                static_cast<unsigned long long>(j2.camera_other_lens), j2.camera_other_lens_sx, j2.camera_other_lens_sy, j2.camera_lens_sx, j2.camera_lens_sy,
                static_cast<unsigned long long>(j2.camera_zoom_followed));
            if (cn > 0) WriteFile(f, cl, static_cast<DWORD>((std::min)(cn, static_cast<int>(sizeof(cl) - 1))), &written, nullptr);
            // Per present: why a frame had no DLAA / why a DLAA frame had no jitter (SE5 flicker, 2026-11-02).
            char ml[384];
            const int mn = snprintf(ml, sizeof(ml),
                "j2_misses no_dlaa{no_camera=%llu no_state=%llu no_candidate=%llu other=%llu} unjittered{no_sample=%llu not_applied=%llu not_held=%llu} camera_held=%llu extrapolated=%llu depth_assumed=%llu camera_from_j1=%llu\r\n",
                static_cast<unsigned long long>(j2.miss_no_camera), static_cast<unsigned long long>(j2.miss_no_state),
                static_cast<unsigned long long>(j2.miss_no_candidate), static_cast<unsigned long long>(j2.miss_other),
                static_cast<unsigned long long>(j2.unjit_no_sample), static_cast<unsigned long long>(j2.unjit_not_applied),
                static_cast<unsigned long long>(j2.unjit_not_held), static_cast<unsigned long long>(j2.camera_held),
                static_cast<unsigned long long>(j2.camera_extrapolated), static_cast<unsigned long long>(j2.depth_state_assumed),
                static_cast<unsigned long long>(j2.camera_from_j1));
            if (mn > 0) WriteFile(f, ml, static_cast<DWORD>((std::min)(mn, static_cast<int>(sizeof(ml) - 1))), &written, nullptr);
            {
                // Camera-free DLAA on this route: whose motion the delivered frames got, the measured
                // supplier's own resets, and how the depth direction was decided without a camera.
                static const char* const kDepthEnd[] = {"not_proven", "smaller_is_nearer", "larger_is_nearer"};
                char fl[800];
                const int fn = snprintf(fl, sizeof(fl),
                    "j2_camera_free camera_setting=%d motion_supplier{camera=%llu measured=%llu} measured{reset_first_picture=%llu last_no_pair=%u reset_scene_cut=%llu unavailable=%llu camera_back=%llu} "
                    "restart_ramp{frames=%u ramped=%llu} "
                    "depth_direction{counting=%u decided=%s why=%s writes_less=%u writes_greater=%u equal=%u clears=%u clear=%.3f unproven_frames=%llu flips=%llu camera_disagrees=%llu}\r\n",
                    na::settings::Get().j2_camera.load(std::memory_order_relaxed),
                    static_cast<unsigned long long>(j2.supplied_camera), static_cast<unsigned long long>(j2.supplied_measured),
                    static_cast<unsigned long long>(j2.measured_no_pair), j2.measured_last_no_pair,
                    static_cast<unsigned long long>(j2.measured_cut_resets), static_cast<unsigned long long>(j2.measured_unavailable),
                    static_cast<unsigned long long>(j2.cut_after_measured),
                    na::settings::Get().j2_restart_ramp.load(std::memory_order_relaxed), static_cast<unsigned long long>(j2.restart_ramped),
                    j2.depth_evidence ? 1u : 0u, kDepthEnd[j2.depth_near < 3 ? j2.depth_near : 0],
                    na::native11::DepthVerdictName(static_cast<na::native11::DepthVerdict>(j2.depth_verdict)),
                    j2.depth_writes_less, j2.depth_writes_greater, j2.depth_writes_equal, j2.depth_clears, static_cast<double>(j2.depth_clear),
                    static_cast<unsigned long long>(j2.depth_unproven), static_cast<unsigned long long>(j2.depth_flips),
                    static_cast<unsigned long long>(j2.depth_camera_disagrees));
                if (fn > 0) WriteFile(f, fl, static_cast<DWORD>((std::min)(fn, static_cast<int>(sizeof(fl) - 1))), &written, nullptr);
            }
            char sources[640];
            const int sn=snprintf(sources,sizeof sources,
                "j2_input_sources evaluated{depth_local=%llu depth_inherited=%llu depth_supplied=%llu depth_submitted=%llu camera_fresh=%llu camera_j1=%llu camera_still=%llu camera_moving=%llu camera_predicted=%llu camera_saved=%llu} last{depth=%u camera=%u age=%llu max_age=%llu}\r\n",
                (unsigned long long)j2.depth_sources[0],(unsigned long long)j2.depth_sources[1],
                (unsigned long long)j2.depth_sources[2],(unsigned long long)j2.depth_sources[3],
                (unsigned long long)j2.camera_sources[0],(unsigned long long)j2.camera_sources[1],
                (unsigned long long)j2.camera_sources[2],(unsigned long long)j2.camera_sources[3],
                (unsigned long long)j2.camera_sources[4],(unsigned long long)j2.camera_sources[5],
                j2.depth_source_last,j2.camera_source_last,(unsigned long long)j2.camera_age_last,(unsigned long long)j2.camera_age_max);
            if(sn>0)WriteFile(f,sources,static_cast<DWORD>((std::min)(sn,static_cast<int>(sizeof(sources)-1))),&written,nullptr);
            if (j2.camera_lost_evidence[0]) {
                WriteFile(f, "j2_camera_lost ", 15, &written, nullptr);
                WriteFile(f, j2.camera_lost_evidence, static_cast<DWORD>(std::strlen(j2.camera_lost_evidence)), &written, nullptr);
                WriteFile(f, "\r\n", 2, &written, nullptr);
            }
        }
        {
            // P4-0b moving-object motion.
            const auto fs = na::j2::flow::GetStats();
            char fl[640];
            const int fn = snprintf(fl, sizeof(fl),
                "j2flow on=%u available=%u active=%u latched=%u cost=%u size=%ux%u engine=%ux%u grid=%u perf=%u ds=%u pairs=%llu hinted=%llu consumed=%llu encode_only=%llu abandoned=%llu skip_busy=%llu skip_split=%llu skip_msaa=%llu skip_reset=%llu skip_resize=%llu engine_failed=%llu watchdog=%llu px_acc=%llu px_inv=%llu px_small=%llu px_cost=%llu px_off=%llu px_img=%llu px_flk=%llu mean_cost=%.1f ms=%.2f ms_avg=%.2f \"%s\"\r\n",
                fs.enabled, fs.available, fs.active, fs.latched, fs.cost, fs.width, fs.height, fs.engine_w, fs.engine_h, fs.grid, fs.perf, fs.downscale,
                static_cast<unsigned long long>(fs.pairs), static_cast<unsigned long long>(fs.hinted), static_cast<unsigned long long>(fs.consumed), static_cast<unsigned long long>(fs.encode_only),
                static_cast<unsigned long long>(fs.abandoned), static_cast<unsigned long long>(fs.skipped_busy), static_cast<unsigned long long>(fs.skipped_split),
                static_cast<unsigned long long>(fs.skipped_msaa), static_cast<unsigned long long>(fs.skipped_reset), static_cast<unsigned long long>(fs.skipped_resize),
                static_cast<unsigned long long>(fs.engine_failed), static_cast<unsigned long long>(fs.watchdog_trips),
                static_cast<unsigned long long>(fs.px_accepted), static_cast<unsigned long long>(fs.px_invalid), static_cast<unsigned long long>(fs.px_small),
                static_cast<unsigned long long>(fs.px_cost), static_cast<unsigned long long>(fs.px_offscreen), static_cast<unsigned long long>(fs.px_image),
                static_cast<unsigned long long>(fs.px_flicker),
                fs.mean_cost, fs.ms_last, fs.ms_avg, fs.reason);
            if (fn > 0) WriteFile(f, fl, static_cast<DWORD>((std::min)(fn, static_cast<int>(sizeof(fl) - 1))), &written, nullptr);
        }
        char coverage[256];
        if (j2.depth_state_evidence[0]) {
            WriteFile(f, "j2_depth_evidence ", 18, &written, nullptr);
            WriteFile(f, j2.depth_state_evidence, static_cast<DWORD>(std::strlen(j2.depth_state_evidence)), &written, nullptr);
            WriteFile(f, "\r\n", 2, &written, nullptr);
        }
        {   // Why DLSS history restarted.
            char cl2[600];
            const int cn2 = snprintf(cl2, sizeof cl2, "j2_cuts restarts=%llu gap=%llu motion=%llu bridged=%llu interlopers{kept_main=%llu skipped=%llu} velocity_capture{candidates=%llu captured=%llu unknown_state=%llu} now=%llu recent=%s\r\n",
                (unsigned long long)j2.cut_restarts, (unsigned long long)j2.cut_gap, (unsigned long long)j2.cut_motion, (unsigned long long)j2.gap_bridged,
                (unsigned long long)j2.camera_interlopers, (unsigned long long)j2.camera_interloper_picks,
                (unsigned long long)j2.velocity_candidates, (unsigned long long)j2.velocity_captured, (unsigned long long)j2.velocity_capture_unknown_state,
                (unsigned long long)(GetTickCount64() / 100 % 100000000), j2.recent_cuts);
            if (cn2 > 0) WriteFile(f, cl2, static_cast<DWORD>((std::min)(cn2, static_cast<int>(sizeof(cl2) - 1))), &written, nullptr);
            if (j2.game_motion[0]) {
                WriteFile(f, "j2_", 3, &written, nullptr);
                WriteFile(f, j2.game_motion, static_cast<DWORD>(std::strlen(j2.game_motion)), &written, nullptr);
                WriteFile(f, "\r\n", 2, &written, nullptr);
            }
            {
                const char* eff = na::settings::EffectiveSummary();
                if (eff && eff[0]) { WriteFile(f, eff, static_cast<DWORD>(std::strlen(eff)), &written, nullptr); WriteFile(f, "\r\n", 2, &written, nullptr); }
            }
            // aca551b cost: standalone-projection search (cached = blocks skipped, solved = solver windows) and J1 CPU per frame.
            const int psn = snprintf(cl2, sizeof cl2, "j2_pscan cached=%llu solved=%llu cpu_us_per_frame=%.1f cpu_max_us=%llu\r\n",
                (unsigned long long)j2.jitter_p_scan_cached, (unsigned long long)j2.jitter_p_scan_solved,
                j2.frames ? double(j2.jitter_cpu_us) / double(j2.frames) : 0.0, (unsigned long long)j2.jitter_cpu_max_us);
            if (psn > 0) WriteFile(f, cl2, static_cast<DWORD>((std::min)(psn, static_cast<int>(sizeof(cl2) - 1))), &written, nullptr);
        }
        {   // Frames whose DLAA ran before the last scene draw (SE5 pan-only flicker): placement + late writer.
            char ll[1000];
            const int ln = snprintf(ll, sizeof ll, "j2_late frames=%llu now=%llu recent=%s\r\n", (unsigned long long)j2.late_frames,
                (unsigned long long)(GetTickCount64() / 100 % 100000000), j2.late_detail);
            if (ln > 0) WriteFile(f, ll, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(ll) - 1))), &written, nullptr);
        }
        {   // Why carried resource states are lost (SE5 depth no_state: ambiguous_queue_order).
            const auto ps = na::observe::GetProducerStats();
            char ol[192];
            const int on = snprintf(ol, sizeof ol, "observe_order executes=%llu ambiguous=%llu nested_unlocked=%llu known_clears=%llu serialized=%llu\r\n",
                (unsigned long long)ps.executes, (unsigned long long)ps.ambiguous_executes, (unsigned long long)ps.nested_unlocked,
                (unsigned long long)ps.known_state_clears, (unsigned long long)ps.serialized_submissions);
            if (on > 0) WriteFile(f, ol, static_cast<DWORD>((std::min)(on, static_cast<int>(sizeof(ol) - 1))), &written, nullptr);
        }
        {   // What share of the game's command lists the hooks cover (see note_list_hook_coverage).
            const auto v = na::hooking::variants::GetStats(na::hooking::variants::Kind::CommandList);
            char hl[320];
            const int hn = snprintf(hl, sizeof hl, "list_hooks lists=%llu not_fully_hooked=%llu tables{known=%u complete=%u incomplete=%u} targets_hooked=%u "
                "thunks_exhausted=%u installs_failed=%u cross_slot_rejected=%u queue{pushes=%u overflow=%u}\r\n",
                (unsigned long long)g_lists_submitted.load(std::memory_order_relaxed),
                (unsigned long long)g_lists_not_fully_hooked.load(std::memory_order_relaxed), v.tables_known, v.tables_complete, v.tables_incomplete,
                v.targets_hooked, v.thunks_exhausted, v.installs_failed, v.cross_slot_rejected, v.queue_pushes, v.queue_overflow);
            if (hn > 0) WriteFile(f, hl, static_cast<DWORD>((std::min)(hn, static_cast<int>(sizeof(hl) - 1))), &written, nullptr);
        }
        const DWORD trace_len = static_cast<DWORD>(std::strlen(j2.insertion_frame_trace));
        WriteFile(f, "j2_frame", 8, &written, nullptr);
        WriteFile(f, j2.insertion_frame_trace, trace_len, &written, nullptr);
        WriteFile(f, "\r\n", 2, &written, nullptr);
        const int nc = snprintf(coverage, sizeof coverage, "j2_coverage presents=%llu covered=%llu later_writes=%llu jittered=%llu jitter=(%.4f,%.4f)\r\n",
            (unsigned long long)j2.inline_presents, (unsigned long long)j2.inline_covered,
            (unsigned long long)j2.inline_late_writes, (unsigned long long)j2.inline_jittered,
            j2.inline_jitter_x, j2.inline_jitter_y);
        if (nc > 0) WriteFile(f, coverage, static_cast<DWORD>((std::min)(nc, static_cast<int>(sizeof(coverage)-1))), &written, nullptr);
        {
            static const char* kRoutes[] = {"none", "between", "inline", "interceptor"};
            static const char* kModes[] = {"auto", "forced-between", "forced-inline"};
            const auto& rt = j2.route;
            char rl[640];
            const int nroute = snprintf(rl, sizeof rl,
                "j2_route mode=%s route=%s state=%s matches=%u observed=%u gen=%u changes=%llu scene_frames=%llu executed=%llu placement_consistent=%llu contradictions=%llu unstable=%llu contribution=%s reason=\"%s\" missing=\"%s\" change=\"%s\"\r\n",
                kModes[rt.mode < 3 ? rt.mode : 0], kRoutes[rt.route < 4 ? rt.route : 0], rt.state ? "active" : "observing", rt.matches, rt.observed,
                rt.generation, (unsigned long long)rt.changes, (unsigned long long)rt.scene_frames, (unsigned long long)rt.executed_frames,
                (unsigned long long)rt.placement_consistent, (unsigned long long)rt.contradictions, (unsigned long long)rt.unstable_windows,
                rt.contribution_established ? "established" : "unknown", rt.reason, rt.missing, rt.change);
            if (nroute > 0) WriteFile(f, rl, static_cast<DWORD>((std::min)(nroute, static_cast<int>(sizeof rl - 1))), &written, nullptr);
        }
        if (j2.insertion_last_miss[0]) {
            WriteFile(f, "j2_last_miss ", 13, &written, nullptr);
            WriteFile(f, j2.insertion_last_miss, static_cast<DWORD>(std::strlen(j2.insertion_last_miss)), &written, nullptr);
            WriteFile(f, "\r\n", 2, &written, nullptr);
        }
        {
            const auto& rj = j2.inline_rejects;
            char rl[400];
            const int nrej = snprintf(rl, sizeof rl,
                "j2_inline_rejects no_learned=%llu resource=%llu writer=%llu occurrence=%llu transition=%llu candidate=%llu destination=%llu pipeline=%llu pending=%llu last_frame=%u\r\n",
                (unsigned long long)rj[0], (unsigned long long)rj[1], (unsigned long long)rj[2], (unsigned long long)rj[3],
                (unsigned long long)rj[4], (unsigned long long)rj[5], (unsigned long long)rj[6], (unsigned long long)rj[7],
                (unsigned long long)rj[8], j2.inline_frame_rejects);
            if (nrej > 0) WriteFile(f, rl, static_cast<DWORD>((std::min)(nrej, static_cast<int>(sizeof rl - 1))), &written, nullptr);
            char icl[768];
            const int nic = na::j2::FormatInlineCost(icl, sizeof icl);
            if (nic > 0) WriteFile(f, icl, static_cast<DWORD>((std::min)(nic, static_cast<int>(sizeof icl - 1))), &written, nullptr);
            char al[900];
            const int na2 = snprintf(al, sizeof al,
                "j2_profile accepted=%u rejected=%u ambiguous=%u entries=%u matched{class=%llu pair=%llu barrier=%llu legacy=%llu} rejected_skips=%llu barrier_vetoes=%llu barrier_ambiguous=%llu contradictions{class=%llu barrier=%llu} labelled=%llu unlabelled=%llu expired=%llu between{observed=%llu predicted=%llu earlier=%llu late=%llu} note=\"%s\" forgotten=%llu\r\n",
                j2.profile_accepted, j2.profile_rejected, j2.profile_ambiguous, j2.profile_entries,
                (unsigned long long)j2.class_matched, (unsigned long long)j2.class_pair_matched, (unsigned long long)j2.barrier_matched,
                (unsigned long long)j2.legacy_matched, (unsigned long long)j2.class_rejected_skips, (unsigned long long)j2.barrier_vetoes,
                (unsigned long long)j2.barrier_ambiguous_skips, (unsigned long long)j2.class_contradictions, (unsigned long long)j2.barrier_contradictions,
                (unsigned long long)j2.labelled_frames, (unsigned long long)j2.unlabelled_frames, (unsigned long long)j2.expired_inline,
                (unsigned long long)j2.between_observed, (unsigned long long)j2.between_predicted,
                (unsigned long long)j2.between_earlier, (unsigned long long)j2.between_late, j2.class_note,
                (unsigned long long)j2.profile_forgotten);
            if (na2 > 0) WriteFile(f, al, static_cast<DWORD>((std::min)(na2, static_cast<int>(sizeof al - 1))), &written, nullptr);
            const int en=snprintf(al,sizeof al,"j2_entry keys=%u matched=%llu source=actual_operation rejected{new=%llu learning=%llu middle=%llu} rescued_by_boundary=%llu(writer_differs=%llu memory=%llu shapes=%u retired=%llu) context{keys=%u matched=%llu} rescue_fail{learned=%llu res=%llu writer=%llu occ=%llu tr=%llu cand=%llu dst=%llu pso=%llu pending=%llu} last{%s}\r\n",j2.entry_keys,(unsigned long long)j2.entry_matched,
                (unsigned long long)j2.entry_unknown,(unsigned long long)j2.entry_learning,(unsigned long long)j2.entry_middle,(unsigned long long)j2.entry_rescued,(unsigned long long)j2.entry_rescued_writer,(unsigned long long)j2.entry_rescued_memory,j2.entry_shapes,(unsigned long long)j2.entry_shapes_retired,j2.entry_ctx_keys,(unsigned long long)j2.entry_ctx_matched,
                (unsigned long long)j2.rescue_fail[0],(unsigned long long)j2.rescue_fail[1],(unsigned long long)j2.rescue_fail[2],(unsigned long long)j2.rescue_fail[3],
                (unsigned long long)j2.rescue_fail[4],(unsigned long long)j2.rescue_fail[5],(unsigned long long)j2.rescue_fail[6],(unsigned long long)j2.rescue_fail[7],
                (unsigned long long)j2.rescue_fail[8],j2.rescue_note);
            if(en>0)WriteFile(f,al,static_cast<DWORD>(en),&written,nullptr);
            {
                // Burst diagnosis (2026-11-05): every distinct reason given, with counts, and
                // inline placements that fired but could not record DLAA.
                char reasons_line[1200];
                int rn = snprintf(reasons_line, sizeof reasons_line, "j2_reasons inline_record_failed=%llu kinds=%u", (unsigned long long)j2.inline_record_failed, j2.reason_kinds);
                for (uint32_t i = 0; i < j2.reason_kinds && rn > 0 && rn < static_cast<int>(sizeof reasons_line) - 90; ++i) {
                    const int m = snprintf(reasons_line + rn, sizeof reasons_line - static_cast<size_t>(rn), " | %llu:%s", (unsigned long long)j2.reason_counts[i].n, j2.reason_counts[i].text);
                    if (m < 0) break;
                    rn += m;
                }
                if (rn > 0 && rn < static_cast<int>(sizeof reasons_line) - 2) { reasons_line[rn++] = '\r'; reasons_line[rn++] = '\n'; WriteFile(f, reasons_line, static_cast<DWORD>(rn), &written, nullptr); }
            }
            const auto cs = na::capture::j2::GetStats();
            {
                // Four separate outcomes: frames without DLAA, DLAA placed before more
                // scene work, route changes / history resets, captures the recorder skipped.
                const auto& rt = j2.route;
                char sl[320];
                const int ns2 = snprintf(sl, sizeof sl,
                    "j2_summary scene_frames=%llu missed=%llu placed_before_scene_work=%llu route_changes=%llu history_resets=%llu capture_skipped=%u\r\n",
                    (unsigned long long)rt.scene_frames,
                    (unsigned long long)(rt.scene_frames > rt.executed_frames ? rt.scene_frames - rt.executed_frames : 0),
                    (unsigned long long)rt.contradictions, (unsigned long long)rt.changes, (unsigned long long)j2.history_resets,
                    cs.dropped_busy);
                if (ns2 > 0) WriteFile(f, sl, static_cast<DWORD>((std::min)(ns2, static_cast<int>(sizeof sl - 1))), &written, nullptr);
            }
            if (cs.requested) {
                char cl[300];
                const int nc2 = snprintf(cl, sizeof cl, "j2_capture requested=%u recorded=%u submitted=%u written=%u busy=%u discarded=%u retired=%u no_present=%u errors=%u triggers=%u extra_skipped=%u dir=\"%S\"\r\n",
                    cs.requested, cs.recorded, cs.submitted, cs.written, cs.dropped_busy, cs.discarded, cs.retired, cs.without_present, cs.errors,
                    cs.triggers, cs.extra_skipped,
                    na::capture::j2::Directory());
                if (nc2 > 0) WriteFile(f, cl, static_cast<DWORD>((std::min)(nc2, static_cast<int>(sizeof cl - 1))), &written, nullptr);
            }
        }
        char il[320];
        const int ni = snprintf(il, sizeof il, "j2_insertion traces=%llu changed=%llu list=%llu writes=%u reads=%u final=%u destination=%llu pipeline=%llu explicit_inline=%u\r\n",
            (unsigned long long)j2.insertion_traces, (unsigned long long)j2.insertion_changes,
            (unsigned long long)j2.insertion_list, j2.insertion_writes, j2.insertion_reads, j2.insertion_final,
            (unsigned long long)j2.insertion_destination, (unsigned long long)j2.insertion_pipeline,
            na::settings::Get().j2_inline.load() ? 1u : 0u);
        if (ni > 0) WriteFile(f, il, static_cast<DWORD>((std::min)(ni, static_cast<int>(sizeof il - 1))), &written, nullptr);
        na::observe::NativeBiasStats nbs;
        na::observe::NativeMipBiases(&nbs);
        char nl[200];
        const int nn = snprintf(nl, sizeof nl, "mip_native below0=%llu at0=%llu above0=%llu min=%.2f max=%.2f (game's own bias on surface samplers)\r\n",
                                static_cast<unsigned long long>(nbs.negative), static_cast<unsigned long long>(nbs.zero), static_cast<unsigned long long>(nbs.positive), nbs.min, nbs.max);
        if (nn > 0) WriteFile(f, nl, static_cast<DWORD>((std::min)(nn, static_cast<int>(sizeof(nl)-1))), &written, nullptr);
        // Live texture detail: were twins built, and do recordings use them or fall back?
        const auto ml = na::observe::GetMipLiveStats();
        char ml_line[520];
        // chosen = menu/saved; in_use = what recordings bind (differs while preparing);
        // changed_static = the game's static samplers changed in the twins in use (the proof).
        const int mn = snprintf(ml_line, sizeof ml_line, "mip_live enabled=%u chosen=%.2f/af%u in_use=%.2f/af%u preparing=%u (%llu/%llu) changed_static=%llu game=%.2f twin_rs=%llu twin_pso=%llu untwinned_pso=%llu fallbacks=%llu twin_failures=%llu bound{pso_twin=%llu pso_game=%llu rs_twin=%llu rs_game=%llu} warmed=%llu parallel=%llu\r\n",
                                ml.enabled ? 1u : 0u, ml.want_bias, ml.want_aniso, ml.live_bias, ml.live_aniso, ml.preparing ? 1u : 0u,
                                (unsigned long long)ml.prepare_done, (unsigned long long)ml.prepare_total, (unsigned long long)ml.live_static_changed,
                                ml.game_bias, (unsigned long long)ml.twin_root_signatures,
                                (unsigned long long)ml.twin_pipelines, (unsigned long long)ml.untwinned_pipelines, (unsigned long long)ml.fallbacks,
                                (unsigned long long)ml.twin_failures, (unsigned long long)ml.bound_pso_twin, (unsigned long long)ml.bound_pso_game,
                                (unsigned long long)ml.bound_rs_twin, (unsigned long long)ml.bound_rs_game, (unsigned long long)ml.warmed_levels, (unsigned long long)ml.parallel_passes);
        if (mn > 0) WriteFile(f, ml_line, static_cast<DWORD>((std::min)(mn, static_cast<int>(sizeof(ml_line)-1))), &written, nullptr);
    }
    const auto latency = na::latency::GetStats();
    char lm[1280];
    int ln = format_queue_line(lm, sizeof lm, latency, pr);
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    ln = format_path_line(lm, sizeof lm, latency);
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    ln = format_reflex_line(lm, sizeof lm, latency);
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    ln = na::latency::PacerStatusLine(lm, sizeof lm);
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    ln = snprintf(lm, sizeof(lm), "reflex_observers sleep=%u marker=%u dropped=%llu (incoming calls, not engine-placement qualification)\r\n", latency.sleep_observer, latency.marker_observer, static_cast<unsigned long long>(latency.audit_dropped));
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    for (uint32_t kind = 0; kind < na::latency::NativeAudit::Slots; ++kind) {
        const auto& c = latency.audit.calls[kind];
        if (!c.count) continue;
        ln = snprintf(lm, sizeof(lm), "reflex_incoming kind=%u count=%llu ok=%llu device=0x%llX frame=%llu thread=%u caller=0x%llX begin_qpc=%llu end_qpc=%llu result=%d\r\n", kind, static_cast<unsigned long long>(c.count), static_cast<unsigned long long>(c.successes), static_cast<unsigned long long>(c.device), static_cast<unsigned long long>(c.frame), c.thread, static_cast<unsigned long long>(c.caller), static_cast<unsigned long long>(c.begin_qpc), static_cast<unsigned long long>(c.end_qpc), c.result);
        if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    }
    ln = snprintf(lm, sizeof(lm), "reflex_game external=%u pcl=%u\r\n", latency.external_owner, latency.pcl_available);
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    ln=snprintf(lm,sizeof(lm),"gpu_present_copy first_ms=%.3f first_p95=%.3f interval_ms=%.3f interval_p95=%.3f samples=%u independent_queue=%u (GPU completion, not scanout)\r\n",pr.gpu_first_copy.mean,pr.gpu_first_copy.p95,pr.gpu_copy_interval.mean,pr.gpu_copy_interval.p95,pr.gpu_first_copy.count,pr.independent_queue);
    if(ln>0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    const auto fpreset = na::fg::preset::GetStatus();
    ln = snprintf(lm, sizeof(lm), "fg_driver_preset requested=%u stored=%u result=%d pending=%u restart=%u (profile request; active model unverified)\r\n", fpreset.requested, fpreset.stored, fpreset.result, fpreset.pending ? 1u : 0u, fpreset.restart ? 1u : 0u);
    if (ln > 0) WriteFile(f, lm, static_cast<DWORD>((std::min)(ln, static_cast<int>(sizeof(lm)-1))), &written, nullptr);
    write_menu_progress(f);
    char nr_line[256];
    // Read a bounded receipt ring on the logging worker, never write a file
    // from the menu/input callback. Sequence gaps expose overwritten receipts.
    static uint64_t nr_write_logged=0;
    const auto nr_writes=na::settings::GetNrWrites();
    for(uint32_t i=0;i<nr_writes.count;++i) {
        const auto& change=nr_writes.entries[i];
        if(change.sequence<=nr_write_logged) continue;
        const char* source=change.source==na::settings::NrWriteSource::Overlay ? "overlay" :
            (change.source==na::settings::NrWriteSource::SafeStartup ? "safe_start" :
            (change.source==na::settings::NrWriteSource::UserIni ? "user_ini" : "default_ini"));
        const int bytes=snprintf(nr_line,sizeof(nr_line),
            "nr_setting_write seq=%llu tick=%llu thread=%u before=%u after=%u source=%s input_flags=%u\r\n",
            change.sequence,change.tick_ms,change.thread,change.before,change.after,source,change.input_flags);
        if(bytes>0 && WriteFile(f,nr_line,static_cast<DWORD>(bytes),&written,nullptr)) nr_write_logged=change.sequence;
    }
    int nn = snprintf(nr_line, sizeof(nr_line), "nr_inputs seen=%llu overwritten=%llu missing=%llu allocator_busy=%llu untracked_list=%llu\r\n",
                      static_cast<unsigned long long>(nr.inputs_seen), static_cast<unsigned long long>(nr.input_overwrites),
                      static_cast<unsigned long long>(nr.missing_inputs), static_cast<unsigned long long>(nr.busy_slots),
                      static_cast<unsigned long long>(nr.untracked_lists));
    if (nn > 0) WriteFile(f, nr_line, static_cast<DWORD>((std::min)(nn, static_cast<int>(sizeof(nr_line)-1))), &written, nullptr);
    if (nr.active && nr.evaluated.output_w) {
        const auto& e = nr.evaluated;
        nn = snprintf(nr_line, sizeof(nr_line),
                      "nr_last_eval guides=%ux%u color=%ux%u mv_scale=%.6g,%.6g reversed=%u reset=%u encoding=%u white=%u diffuse=%u model=%u style=%u strength=%u\r\n",
                      e.guides_w, e.guides_h, e.output_w, e.output_h, e.motion_x, e.motion_y, e.inverted, e.reset, e.hdr_mode,
                      e.paper_white, e.hdr_mode ? (std::min)(e.paper_white, 200u) : 0u, e.model, e.style, e.strength);
        if (nn > 0 && nn < static_cast<int>(sizeof(nr_line))) WriteFile(f, nr_line, static_cast<DWORD>(nn), &written, nullptr);
    }
    nn = snprintf(nr_line, sizeof(nr_line), "nr_queue_sync input_submitted=%llu input_completed=%llu gpu_waits=%llu\r\n",
                  static_cast<unsigned long long>(nr.input_submitted), static_cast<unsigned long long>(nr.input_completed),
                  static_cast<unsigned long long>(nr.cross_queue_waits));
    if (nn > 0) WriteFile(f, nr_line, static_cast<DWORD>((std::min)(nn, static_cast<int>(sizeof(nr_line)-1))), &written, nullptr);
    char fg_line[256];
    int fn = snprintf(fg_line, sizeof(fg_line), "fg_inputs recorded=%llu submitted=%llu overwritten=%llu missing=%llu forgotten=%llu\r\n",
                      static_cast<unsigned long long>(fg.inputs_recorded), static_cast<unsigned long long>(fg.inputs_submitted),
                      static_cast<unsigned long long>(fg.inputs_overwritten), static_cast<unsigned long long>(fg.missing_inputs),
                      static_cast<unsigned long long>(fg.inputs_forgotten));
    if (fn > 0) WriteFile(f, fg_line, static_cast<DWORD>((std::min)(fn, static_cast<int>(sizeof(fg_line)-1))), &written, nullptr);
    CloseHandle(f);
}

// Consumer (discovery thread only): deliver and release.
void seen_drain(void*)
{
    write_status_line();
    for (;;) {
        uint32_t r = g_seen_read.load(std::memory_order_acquire);
        if (r == g_seen_write.load(std::memory_order_acquire)) return;
        SeenEntry& e = g_seen[r % kSeenCapacity];
        IUnknown* obj = e.object.load(std::memory_order_acquire);
        if (!obj) { // claimed, not yet stored: wait briefly, never for ever
            bool ready = false;
            for (int spins = 0; spins < 1000 && !ready; ++spins) { Sleep(0); ready = e.object.load(std::memory_order_acquire) != nullptr; }
            if (!ready) return;
            continue;
        }
        uint32_t kind = e.kind.load(std::memory_order_relaxed);
        e.object.store(nullptr, std::memory_order_release);
        g_seen_read.store(r + 1, std::memory_order_release);
        if (DiscoverySubscriber* s = g_disc_sub.load(std::memory_order_acquire)) {
            if (kind == static_cast<uint32_t>(SeenKind::Device) && s->device) s->device(static_cast<ID3D12Device*>(obj), s->user);
            else if (kind == static_cast<uint32_t>(SeenKind::Queue) && s->queue) s->queue(static_cast<ID3D12CommandQueue*>(obj), s->user);
            else if (kind == static_cast<uint32_t>(SeenKind::List) && s->list) s->list(static_cast<ID3D12CommandList*>(obj), s->user);
        }
        obj->Release();
        g_seen_delivered.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- Input state written by WndProc / XInput detour, read by render thread
struct InputState {
    std::mutex m;
    float mouse_x = 0, mouse_y = 0;
    bool have_mouse = false;
    bool raw_mouse_seen = false;
    bool buttons[5] = {};
    float wheel = 0;
    struct Key { int vk; bool down; };
    std::vector<Key> keys;
    input::ReleaseBeforeUse mouse_handover[3], pad_handover;
    RECT client{};
};
InputState g_in;

// All photo controls run under g_state.mutex. Each immutable pair stays owned by every
// frame slot using it, including submissions whose completion could not be signalled.
constexpr int kLoupeToggle = 8100, kLoupeSnapshot = 8101, kLoupeRetake = 8102, kSplitToggle = 8103;
std::atomic<bool> g_lens_allowed{true}, g_lens_enabled{false};
// The Loupe and Split screen are picture tools for showing the program, not settings. They stay out of the
// menu until Ctrl+Delete+Home reveals them; the same keys put them away again.
std::atomic<bool> g_lens_revealed{false};
bool lens_offered() { return g_lens_allowed.load() && g_lens_revealed.load(std::memory_order_acquire); }
struct LensSession {
    enum class Stage { Idle, Before, After, Review } stage = Stage::Idle;
    std::shared_ptr<looking_glass::Pair> pair;
    looking_glass::View view;
    IDXGISwapChain* chain = nullptr; // compared only, never dereferenced; cleared on resize/teardown
    uint64_t last_frame = 0, deadline = 0;
    uint64_t began = 0, clean_since = 0; // this picture's wait; the unbroken run of frames that qualify
    bool upscaled = false;               // this frame: a smaller picture made full size by DLSS or FSR
    bool resized = false;                // the game changes size for the pair (a level of the smaller window)
    unsigned settled = 0;
    const char* missing = "";            // what kept the last frame from being the Before picture (gate::Missing)
    unsigned missing_lines = 0;          // log lines about it in this capture
    bool snapshot = false, left_down = false, retire_images = false;
    bool textures_enabled = false, sampler_restore = false, originally_paused = false;
    float saved_bias = 0;
    uint32_t saved_af = 0;
    std::shared_ptr<std::atomic<int>> save;
    std::string note;
};
using LensStage = LensSession::Stage;
LensSession& g_lens = *new LensSession;
void update_menu_backdrop()
{
    na::on12::SetMenuBackdropWanted((g_glass_wanted.load() && g_glass_frost.load()) || g_lens_enabled.load());
}
void restore_lens_settings(bool capturing_after = false)
{
    na::observe::SetComparisonRecording(false);
    na::native11::SetComparisonRecording(false);
    if (g_lens.textures_enabled) na::native11::SetTexturesEnabled(true);
    g_lens.textures_enabled = false;
    if (g_lens.sampler_restore) {
        na::observe::SetSamplerMipBiasLive(capturing_after && g_lens.originally_paused ? na::settings::LodBias(na::settings::Get()) : g_lens.saved_bias);
        na::observe::SetSamplerAfAction(capturing_after && g_lens.originally_paused && !na::settings::SafeStart() ? na::af::Global().Current() : g_lens.saved_af);
        if (!capturing_after) g_lens.sampler_restore = false;
    }
}
void clear_lens_pair()
{
    if (g_lens.stage == LensStage::Before || g_lens.stage == LensStage::After) {
        na::j2::SetComparisonPhase(na::j2::ComparisonPhase::Idle);
        restore_lens_settings();
    }
    g_lens.stage = LensStage::Idle;
    g_lens.retire_images |= bool(g_lens.pair);
    g_lens.pair.reset();
    g_lens.view = {};
    g_lens.chain = nullptr;
    g_lens.snapshot = false;
    g_lens.note.clear();
    g_lens.save.reset();
    g_lens_enabled.store(false);
    update_menu_backdrop();
}
void lens_failed(const char* reason)
{
    na::eventlog::Emit("looking_glass", "capture stopped: %s stage=%s last=\"%s\"", reason, g_lens.stage == LensStage::Before ? "before" : "after",
                       g_lens.missing ? g_lens.missing : "clean");
    clear_lens_pair();
    g_lens.note = reason;
}
// The level the player chose, as 0 DLAA, 1 Quality, 2 Performance.
uint32_t lens_level()
{
    const na::settings::Settings& st = na::settings::Get();
    const uint32_t level = st.small_window.load() ? st.level_window_asked.load() : st.j2_fold_mode.load();
    return level == 0 ? 0u : level == 2 ? 2u : 1u;
}
bool lens_small_level() { return na::settings::Get().small_window.load() && na::native_present::small_window::Current().reduce; }
// Two changes of size on a nearly full card slow the game for good: there the player picks DLAA first.
bool lens_room()
{
    const auto full = na::native_present::FullSize();
    return !na::memory_watch::Crowded() && na::memory_watch::RoomForFullSize(uint64_t(full.w) * full.h);
}
void lens_wait()
{
    g_lens.began = GetTickCount64();
    g_lens.clean_since = 0;
    g_lens.settled = 0;
    g_lens.missing = "";
    g_lens.missing_lines = 0;
    g_lens.deadline = g_lens.began + (g_lens.resized ? looking_glass::gate::kWaitResizeMs : looking_glass::gate::kWaitMs);
}
// What the person does with the pair on screen: the Loupe's two rectangles, or the whole screen in two halves.
const char* lens_review_note()
{
    return g_lens.view.mode == looking_glass::Mode::Split
        ? "The game's own picture is on the left, NeuralAlias on the right. New pair captures current settings."
        : "Click a detail. Scroll to zoom. New pair captures current settings.";
}
void looking_glass_action(int id)
{
    if (!lens_offered()) return;
    if (id == kLoupeSnapshot) {
        if (g_lens.stage == LensStage::Review && (!g_lens.save || g_lens.save->load() != 1))
            g_lens.snapshot = true;
        return;
    }
    // Loupe and Split screen are two switches over the same pair of pictures: one at a time. Selecting the
    // one that is on closes it; selecting the other one shows the same pair its way, with no new capture.
    const bool toggle = id == kLoupeToggle || id == kSplitToggle;
    const auto wanted = id == kSplitToggle ? looking_glass::Mode::Split : looking_glass::Mode::Loupe;
    if (toggle && g_lens.stage != LensStage::Idle) {
        if (g_lens.view.mode == wanted) { clear_lens_pair(); return; }
        g_lens.view.mode = wanted;
        g_lens.save.reset();
        if (g_lens.stage == LensStage::Review) g_lens.note = lens_review_note();
        na::eventlog::Emit("looking_glass", "view=%s", wanted == looking_glass::Mode::Split ? "split" : "loupe");
        return;
    }
    if (!toggle && id != kLoupeRetake) return;
    const auto mode = toggle ? wanted : g_lens.view.mode;
    clear_lens_pair();
    g_lens.view.mode = mode;
    if (!na::j2::Configured() || !na::settings::EffectsReady()) {
        g_lens.note = "Loupe needs the NeuralAlias renderer to be ready.";
        return;
    }
    {
        looking_glass::gate::SmallerPicture fixed;
        fixed.small_level = lens_small_level() && !lens_room();
        fixed.older_small = na::j2::RenderSmall() && !na::settings::Get().small_window.load() && na::present::Scaling();
        fixed.slider = na::scale::SliderRouteActive();
        fixed.slider_fraction = na::scale::GetDriverStats().fraction;
        const auto native = na::scale::native::GetStats();
        fixed.native = native.controlled;
        fixed.native_fraction = native.fraction;
        fixed.window_test = na::native_present::gate::Active();
        fixed.window_fraction = na::native_present::gate::Scale();
        if (looking_glass::gate::FullSizeOutOfReach(fixed)) {
            g_lens.note = fixed.small_level ? "The graphics card's memory is nearly full, so the game can't go to full size for a moment. Choose DLAA first."
                                            : "At this level the game draws a smaller picture, so there is no full-size one to compare with. Choose DLAA first.";
            na::eventlog::Emit("looking_glass", "refused: the game draws a smaller picture (small_level_no_room=%d older_small=%d slider=%d/%.3f native=%d/%.3f window_test=%d/%.3f)",
                               fixed.small_level ? 1 : 0, fixed.older_small ? 1 : 0, fixed.slider ? 1 : 0, fixed.slider_fraction, fixed.native ? 1 : 0, fixed.native_fraction,
                               fixed.window_test ? 1 : 0, fixed.window_fraction);
            return;
        }
    }
    const bool native11 = na::on12::NativeRoute();
    if (native11 ? na::native11::Stats().jitter_written != 0 : na::j2::GetStats().jitter_patches != 0) {
        g_lens.note = "The game may reuse a jittered camera buffer. A native Before picture is unavailable.";
        return;
    }
    g_lens.originally_paused = na::j2::Paused();
    g_lens.stage = LensStage::Before;
    g_lens_enabled.store(true);
    update_menu_backdrop();
    g_lens.resized = lens_small_level(); // the game goes to its full size for the Before picture, and back for the After one
    lens_wait();
    g_lens.last_frame = 0;
    g_lens.left_down = true;
    na::j2::SetComparisonPhase(na::j2::ComparisonPhase::Before);
    if (native11) {
        g_lens.textures_enabled = na::native11::GetTextureStats().enabled;
        if (g_lens.textures_enabled) na::native11::SetTexturesEnabled(false);
    } else if (na::observe::GetMipLiveStats().enabled) {
        g_lens.sampler_restore = true;
        g_lens.saved_bias = na::observe::SamplerMipBias();
        g_lens.saved_af = na::observe::SamplerAfActionWanted();
        na::observe::SetSamplerMipBiasLive(0);
        na::observe::SetSamplerAfAction(0);
    }
    if (native11) na::native11::SetComparisonRecording(true);
    else na::observe::SetComparisonRecording(true);
    g_lens.note = g_lens.resized ? "Hold the camera still. The game goes to full size for its own picture…" : "Hold the camera still. Capturing the game’s own picture…";
}
std::string lens_note()
{
    if (g_lens.save) {
        switch (g_lens.save->load()) {
        case 1: return "Saving snapshot…";
        case 2: return "Snapshot saved in Pictures / NeuralAlias.";
        case 3: return "Snapshot could not be saved. Select Snapshot to retry.";
        }
    }
    return g_lens.note;
}
void add_lens_controls(std::vector<na::glass::DebugItem>& rows, std::string& note)
{
    if (!lens_offered()) return;
    const bool open = g_lens.stage != LensStage::Idle;
    const bool split = open && g_lens.view.mode == looking_glass::Mode::Split;
    rows.push_back({kLoupeToggle,"Loupe",open && !split ? "Close" : "Open",open && !split,true});
    rows.push_back({kSplitToggle,"Split screen",split ? "Close" : "Open",split,true});
    if (g_lens.stage == LensStage::Review) {
        rows.push_back({kLoupeRetake,"New comparison","New pair",false,true});
        rows.push_back({kLoupeSnapshot,"Save comparison","Snapshot",false,!g_lens.save || g_lens.save->load() != 1});
    }
    if (!lens_note().empty()) note = lens_note();
}
struct FrameCtx {
    std::shared_ptr<looking_glass::Pair> photo_pair;
    std::shared_ptr<looking_glass::Export> photo_export;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> back_buffer;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    UINT64 fence_value = 0;
    ComPtr<ID3D12Fence> completion;
    bool signal_failed = false;
    bool Complete() const {
        if (signal_failed) return false;
        if (!fence_value) return true;
        const auto done = completion ? completion->GetCompletedValue() : UINT64_MAX;
        return done != UINT64_MAX && done >= fence_value;
    }
};

struct State {
    std::mutex mutex;
    IDXGISwapChain* swapchain = nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> texture_queue;
    ComPtr<ID3D12DescriptorHeap> rtv_heap, srv_heap;
    ComPtr<ID3D12GraphicsCommandList> list;
    HANDLE fence_event = nullptr;
    UINT64 fence_next = 1;
    std::vector<FrameCtx> frames;
    UINT backbuffer_count = 0;
    uint64_t imgui_draws = 0;
    std::vector<UINT64> imgui_slot_fences;
    // Glass menu (all under `mutex`). Its draws take their slots from their own count, so the earlier
    // menu's backend keeps its one-draw-one-slot order whichever menu drew the frames in between.
    uint64_t glass_draws = 0;
    bool glass_failed = false;   // it could not start: Home opens the earlier menu until it is tried again
    na::door::Door glass_door;   // when that is (core/door.hpp)
    DXGI_FORMAT glass_format = DXGI_FORMAT_UNKNOWN;
    size_t glass_slots = 0;
    bool last_draw_glass = false; // which menu drew last: the other one starts only once those draws have finished
    UINT rtv_stride = 0, srv_stride = 0;
    std::vector<bool> srv_used;
    HWND hwnd = nullptr;
    WNDPROC orig_wndproc = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool imgui_ready = false;
    bool imgui_context_created=false;
    bool buffers_ready = false;
    bool was_open = false;
    LARGE_INTEGER last_present{};
    uint64_t native_generation = 0;
    LARGE_INTEGER qpc_freq{};
    void* dummy_swapchain_identity = nullptr;
};
// Never destroyed: FrameCtx's D3D12 objects would be released by the CRT at exit (c0000005).
State& g_state = *new State;
// Font images detached while earlier menu draws were on the GPU (g_state.mutex).
// Never destroyed, like g_state: it holds D3D12 fences.
na::overlay::MenuTextureKeeper& g_menu_textures = *new na::overlay::MenuTextureKeeper;

// A slot is not signaled again until its previous use completes. Independent
// queues therefore cannot advance one another's completion receipts.
bool menu_draws_complete() {
    for (const auto& f : g_state.frames) if (!f.Complete()) return false;
    return true;
}
UINT64 menu_completed_prefix() {
    UINT64 result = g_state.fence_next - 1;
    for (const auto& f : g_state.frames)
        if (!f.Complete() && f.fence_value) result = (std::min)(result, f.fence_value - 1);
    return result;
}

// Diagnostic polling must never wait on the render thread or on the GPU.
void write_menu_progress(HANDLE log)
{
    const auto cf=na::j2::compute_flow::GetStats();char cfline[1040];DWORD cfw=0;
    const int cfn=snprintf(cfline,sizeof cfline,"j2compute engine=amd recorded=%llu submitted=%llu pairs=%llu busy=%llu accepted=%llu total=%llu ms=%.3f reason=\"%s\" attempts=%llu paired_submissions=%llu unavailable=%llu history_only=%llu last_frame=%llu submit_age_ms=%llu sample_frame=%llu sample_age_ms=%llu samples=%llu excluded{invalid=%llu small=%llu cost=%llu offscreen=%llu image=%llu flicker=%llu} pool{recordings=%u images=%u busy_peak=%u given_back=%u lists_run_again=%u late_commits=%u} flow_loosen=%u sum{pairs=%llu accepted=%llu invalid=%llu small=%llu cost=%llu offscreen=%llu image=%llu flicker=%llu}\r\n",
        static_cast<unsigned long long>(cf.recorded),static_cast<unsigned long long>(cf.submitted),static_cast<unsigned long long>(cf.pairs),
        static_cast<unsigned long long>(cf.busy),static_cast<unsigned long long>(cf.accepted),static_cast<unsigned long long>(cf.total),cf.ms,cf.reason,
        (unsigned long long)cf.attempts,(unsigned long long)cf.submitted_pairs,(unsigned long long)cf.unavailable,(unsigned long long)cf.waiting_history,
        (unsigned long long)cf.last_submitted_frame,(unsigned long long)cf.submit_age_ms,(unsigned long long)cf.sample_frame,(unsigned long long)cf.sample_age_ms,(unsigned long long)cf.samples,
        (unsigned long long)cf.rejected_invalid,(unsigned long long)cf.rejected_small,(unsigned long long)cf.rejected_cost,(unsigned long long)cf.rejected_offscreen,(unsigned long long)cf.rejected_image,(unsigned long long)cf.rejected_flicker,cf.recording_slots,cf.image_slots,cf.images_busy_peak,cf.images_given_back,cf.lists_run_again,cf.late_commits,cf.loosen,
        (unsigned long long)cf.sum_pairs,(unsigned long long)cf.sum[0],(unsigned long long)cf.sum[1],(unsigned long long)cf.sum[2],(unsigned long long)cf.sum[3],
        (unsigned long long)cf.sum[4],(unsigned long long)cf.sum[5],(unsigned long long)cf.sum[6]);
    if(cfn>0)WriteFile(log,cfline,(std::min)(DWORD(cfn),DWORD(sizeof(cfline)-1)),&cfw,nullptr);
    // Measured total motion (no camera; compute_flow.hpp Frame::total). Pixel counts are sums over
    // every completed pair, by the measure program's code; no_pair by Ticket::no_pair's code. approximate_unconfirmed (code 5):
    // since 2026-12-10 the engine's refined vector where the picture check was undecided (motion/engine-answer-where-undecided).
    {char line[700];const int n=snprintf(line,sizeof line,"j2measured mode=%d pictures=%llu pairs=%llu completed_pairs=%llu pixels{moving=%llu still=%llu follows_screen=%llu approximate_unconfirmed=%llu approximate_from_outside=%llu not_known=%llu} "
        "scene_cuts=%llu last_cut_frame=%llu resets_asked=%llu no_pair{reset_asked=%llu no_picture=%llu not_frame_before=%llu other_scene=%llu colour_convention=%llu raster_kind=%llu not_submitted=%llu} last_ms=%.3f\r\n",
        cf.total_mode?1:0,(unsigned long long)cf.total_frames,(unsigned long long)cf.total_pairs,(unsigned long long)cf.total_sum_pairs,
        (unsigned long long)cf.total_sum[0],(unsigned long long)cf.total_sum[7],(unsigned long long)cf.total_sum[2],(unsigned long long)cf.total_sum[5],(unsigned long long)cf.total_sum[4],(unsigned long long)cf.total_sum[1],
        (unsigned long long)cf.total_cuts,(unsigned long long)cf.total_cut_frame,(unsigned long long)cf.total_cut_resets,
        (unsigned long long)cf.no_pair[1],(unsigned long long)cf.no_pair[2],(unsigned long long)cf.no_pair[3],(unsigned long long)cf.no_pair[4],
        (unsigned long long)cf.no_pair[5],(unsigned long long)cf.no_pair[6],(unsigned long long)cf.no_pair[7],cf.total_mode?cf.ms:0.0);
        if(n>0)WriteFile(log,line,DWORD((std::min)(n,int(sizeof(line)-1))),&cfw,nullptr);}
    // VARIANT motion/screen-fit (core/screen_motion.hpp): the screen's own motion that pixels the pictures
    // cannot measure follow. Why pairs had no model, and the newest completed pair's fit: its samples,
    // how many agree, their mean robust error (px^2), the nearest depth distance it answers for, and
    // the eleven terms (a0..a7 the picture's own flow in pixels, c1..c3 the parallax per unit of depth distance).
    {char line[1100];int n=snprintf(line,sizeof line,"j2screenfit on=%d pairs=%llu with_model=%llu no_model{too_few_samples=%llu not_solved=%llu samples_disagree=%llu} "
        "last{frame=%llu model=%d samples=%.0f agree=%.0f error=%.4f nearness_limit=%.6f steps=%u terms=",
        cf.screen_on?1:0,(unsigned long long)cf.screen_pairs,(unsigned long long)cf.screen_valid,(unsigned long long)cf.screen_few,(unsigned long long)cf.screen_unsolved,
        (unsigned long long)cf.screen_disagree,(unsigned long long)cf.screen_frame,cf.screen_last_valid?1:0,cf.screen_samples,cf.screen_agree,cf.screen_energy,
        cf.screen_nearness_limit,cf.screen_steps);
        for(unsigned k=0;k<11 && n>0 && n<int(sizeof line)-24;++k)n+=snprintf(line+n,sizeof line-size_t(n),"%s%.5g",k?",":"",cf.screen_theta[k]);
        // VARIANT motion/screen-fit/depth-layers: split 0 = one group of depths (they run on without an
        // empty stretch, or a side holds too few samples) and the terms above are the one fit.
        if(n>0 && n<int(sizeof line)-4)n+=snprintf(line+n,sizeof line-size_t(n),"} depth_groups{pairs_split=%llu near_with_model=%llu last{split_nearness=%.6g near_model=%d near_samples=%.0f near_agree=%.0f near_error=%.4f near_steps=%u near_terms=",
            (unsigned long long)cf.screen_split,(unsigned long long)cf.screen_near_valid,cf.screen_split_nearness,cf.screen_near_last_valid?1:0,cf.screen_near_samples,cf.screen_near_agree,cf.screen_near_energy,cf.screen_near_steps);
        for(unsigned k=0;k<11 && n>0 && n<int(sizeof line)-24;++k)n+=snprintf(line+n,sizeof line-size_t(n),"%s%.5g",k?",":"",cf.screen_near_theta[k]);
        if(n>0 && n<int(sizeof line)-6){n+=snprintf(line+n,sizeof line-size_t(n),"}}\r\n");WriteFile(log,line,DWORD(n),&cfw,nullptr);}}
    // "A guess only where the picture does not contradict it" (core/screen_motion.hpp): WHY pixels were not handed the
    // screen's motion. A fit that whole regions measure against (layers scrolling by themselves, as in a side view) answers
    // nowhere: a pixel that cannot measure follows its own region's measured motion or is told nothing.
    // regions_not_confirmed: tiles whose measured vectors left the fit while the two pictures did not confirm it; they follow the fit
    // (VARIANT motion/region-confirmed-by-pictures).
    {char line[700];const int n=snprintf(line,sizeof line,"j2regions pairs_not_a_camera_movement=%llu of %llu pixels{follow_own_region=%llu told_nothing_regions_contradict_fit=%llu} "
        "regions_not_confirmed_by_pictures=%llu "
        "last{far{camera_movement=%d regions_contradicting=%u regions_speaking=%u regions_not_confirmed=%u} near{camera_movement=%d regions_contradicting=%u regions_speaking=%u regions_not_confirmed=%u}}\r\n",
        (unsigned long long)cf.screen_pairs_not_one,(unsigned long long)cf.screen_pairs,(unsigned long long)cf.total_sum[3],(unsigned long long)cf.total_sum[6],
        (unsigned long long)cf.screen_unconfirmed_sum,
        cf.screen_not_one?0:1,cf.screen_tiles_out,cf.screen_tiles_speak,cf.screen_tiles_unconfirmed,cf.screen_near_not_one?0:1,cf.screen_near_tiles_out,cf.screen_near_tiles_speak,cf.screen_near_tiles_unconfirmed);
        if(n>0)WriteFile(log,line,DWORD((std::min)(n,int(sizeof(line)-1))),&cfw,nullptr);}
    // VARIANT flow/frame-candidates (core/flow_candidates.hpp): why blocks changed. The newest completed
    // pair's candidates, strongest first, as (x,y)xblocks; a block takes one only when it explains
    // the two pictures clearly better than the block's own vector.
    {char line[560];int n=snprintf(line,sizeof line,"j2candidates on=%d pairs=%llu pairs_changed=%llu blocks_compared=%llu blocks_changed=%llu blocks_settled=%llu last{frame=%llu compared=%u changed=%u settled=%u vectors=",
        cf.cand_on?1:0,(unsigned long long)cf.cand_pairs,(unsigned long long)cf.cand_pairs_changed,(unsigned long long)cf.cand_offered,(unsigned long long)cf.cand_changed,(unsigned long long)cf.cand_settled,
        (unsigned long long)cf.cand_frame,cf.cand_last_offered,cf.cand_last_changed,cf.cand_last_settled);
        for(unsigned k=0;k<8 && cf.cand_top[k] && n>0 && n<int(sizeof line)-40;++k)
            n+=snprintf(line+n,sizeof line-size_t(n),"%s(%d,%d)x%u",k?",":"",int(cf.cand_top[k]&255u)-128,int((cf.cand_top[k]>>8)&255u)-128,cf.cand_top[k]>>16);
        if(n>0 && n<int(sizeof line)-4){n+=snprintf(line+n,sizeof line-size_t(n),"}\r\n");WriteFile(log,line,DWORD(n),&cfw,nullptr);}}
    {char line[160];const int n=snprintf(line,sizeof line,"j2jitter source=flow convention=%u epoch=%llu changes=%llu\r\n",
        cf.colour_jitter_convention,(unsigned long long)cf.colour_jitter_epoch,(unsigned long long)cf.colour_jitter_changes);
        if(n>0)WriteFile(log,line,DWORD((std::min)(n,int(sizeof(line)-1))),&cfw,nullptr);}
    {char line[360];DWORD wrote=0;
        const auto& cfg=na::settings::Get();
        const int n=snprintf(line,sizeof line,"j2motion v=1 checks=%u trace=%u repeat=%u r2=%u far_pairs=%llu far_separated=%llu edge_pairs=%llu edge_rejected=%llu edge_restored=%llu\r\n",
            cfg.motion_checks.load(),unsigned(cfg.motion_trace.load()),unsigned(cfg.motion_repeat.load()),cfg.j2_jitter_r2.load(),
            (unsigned long long)cf.far_pairs,(unsigned long long)cf.far_separated,(unsigned long long)cf.edge_pairs,
            (unsigned long long)cf.edge_rejected,(unsigned long long)cf.edge_restored);
        if(n>0&&n<int(sizeof line))WriteFile(log,line,DWORD(n),&wrote,nullptr);}
    {char fl[700];DWORD fw=0;const double acc=cf.fit_accepted?1.0/double(cf.fit_accepted):0.0;
        const int fn=snprintf(fl,sizeof fl,"j2camfit recorded=%llu collected=%llu accepted=%llu flow_passed=%llu rejected_jitter=%llu rejected_image=%llu depth_pairs=%llu rejected_depth=%llu depth_local_only=%llu fit_only=%llu reconstruct=%d reconstruct_frames=%llu accepted_e0_mean=%.4f accepted_e_mean=%.4f last{accepted=%d e0=%.4f e0_jitter=%.4f n0=%u e=%.4f n=%u t=[%.5f %.5f %.5f] r=[%.6f %.6f %.6f] image{tested=%u better=%u worse=%u e_fit=%.4f e_cam=%.4f regions=%u good=%u}}\r\n",
            (unsigned long long)cf.fit_recorded,(unsigned long long)cf.fit_collected,(unsigned long long)cf.fit_accepted,
            (unsigned long long)cf.fit_flow_passed,(unsigned long long)cf.fit_rejected_jitter,(unsigned long long)cf.fit_rejected_image,(unsigned long long)cf.fit_depth_pairs,(unsigned long long)cf.fit_rejected_depth,(unsigned long long)cf.fit_depth_local_only,(unsigned long long)cf.fit_only,
            cf.camera_reconstruct?1:0,(unsigned long long)cf.reconstruct_frames,cf.fit_e0_sum*acc,cf.fit_e_sum*acc,
            cf.fit_last_accepted?1:0,cf.fit_e0,cf.fit_e_alt,cf.fit_n0,cf.fit_e,cf.fit_n,cf.fit_theta[0],cf.fit_theta[1],cf.fit_theta[2],cf.fit_theta[3],cf.fit_theta[4],cf.fit_theta[5],
            cf.fit_photo_tested,cf.fit_photo_better,cf.fit_photo_worse,cf.fit_photo_e_fit,cf.fit_photo_e_cam,cf.fit_photo_regions,cf.fit_photo_good);
        if(fn>0)WriteFile(log,fl,(std::min)(DWORD(fn),DWORD(sizeof(fl)-1)),&fw,nullptr);}
    auto ps = na::present::GetStats();
    char p_line[256];
    int pn = snprintf(p_line, sizeof(p_line), "present_gpu submitted=%llu completed=%llu owned=%u device_hr=0x%08lX queried_latency_handle=0x%llX\r\n",
        static_cast<unsigned long long>(ps.gpu_submitted), static_cast<unsigned long long>(ps.gpu_completed), ps.slots_owned,
        static_cast<unsigned long>(ps.device_hr), static_cast<unsigned long long>(ps.queried_latency_handle));
    DWORD pw = 0;
    if (pn > 0) WriteFile(log, p_line, static_cast<DWORD>(pn), &pw, nullptr);
    CURSORINFO ci{};ci.cbSize=sizeof(ci);const bool have_cursor=GetCursorInfo(&ci)!=FALSE;
    pn=snprintf(p_line,sizeof(p_line),"menu_cursor open=%u owned=%u window_thread=%lu pending=%u global_visible=%u global_shape=0x%llX game_shape=0x%llX\r\n",
        g_open.load()?1u:0u,g_cursor_owned.load()?1u:0u,g_cursor_thread.load(),g_cursor_message_pending.load()?1u:0u,
        have_cursor && (ci.flags&CURSOR_SHOWING)?1u:0u,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ci.hCursor)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_game_cursor.load())));
    if(pn>0)WriteFile(log,p_line,static_cast<DWORD>(pn),&pw,nullptr);
    std::unique_lock<std::mutex> lock(g_state.mutex, std::try_to_lock);
    if (!lock.owns_lock() || !g_state.device) return;
    if (na::diag::ReportIfRemoved(g_state.device.Get())) na::settings::MarkSessionFailed("crash");
    char line[400];
    int n = snprintf(line, sizeof(line), "menu_gpu draws=%llu submitted=%llu completed=%llu device_hr=0x%08lX observed_queue=0x%llX present_queue=0x%llX swapchain_queues=%u hits=%u buffer_queue=%u misses=%u\r\n",
                     static_cast<unsigned long long>(g_frames.load()),
                     static_cast<unsigned long long>(g_menu_draw_marker.load()),
                     static_cast<unsigned long long>(menu_completed_prefix()),
                     static_cast<unsigned long>(g_state.device->GetDeviceRemovedReason()),
                     static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_direct_queue.load())),
                     static_cast<unsigned long long>(g_last_present_queue.load()), g_swap_queues_recorded.load(),
                     g_swap_queue_hits.load(), g_swap_queue_observed.load(), g_swap_queue_misses.load());
    if (n >= static_cast<int>(sizeof(line))) n = static_cast<int>(sizeof(line)) - 1; // never write past a truncated line
    DWORD written = 0;
    if (n > 0) WriteFile(log, line, static_cast<DWORD>(n), &written, nullptr);
    n = snprintf(line, sizeof(line),
        "menu_skips not_ready=%llu buffer=%llu busy=%llu atlas=%llu empty=%llu command=%llu present_rejected=%llu last_present_hr=0x%08lX"
        " menu_textures{fresh_copies=%llu detached=%llu released=%llu waiting=%llu refused=%llu}\r\n",
        static_cast<unsigned long long>(g_menu_skips.not_ready.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_skips.buffer.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_skips.busy.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_skips.atlas.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_skips.empty.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_skips.command.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_skips.present_rejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(g_menu_skips.last_present_rejection.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_textures.GetStats().fresh_copies.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_textures.GetStats().detached.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_textures.GetStats().released.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_textures.GetStats().pending.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_menu_textures.GetStats().refused.load(std::memory_order_relaxed)));
    if (n >= static_cast<int>(sizeof(line))) n = static_cast<int>(sizeof(line)) - 1;
    if (n > 0) WriteFile(log, line, static_cast<DWORD>(n), &written, nullptr);
    for (int open = 0; open < 2; ++open) {
        auto& t = g_present_timing[open];
        const uint64_t c = t.n.exchange(0), ours = t.ours_us.exchange(0), orig = t.orig_us.exchange(0);
        const uint64_t ours_max = t.ours_max.exchange(0), orig_max = t.orig_max.exchange(0);
        n = snprintf(line, sizeof(line), "present_timing menu=%s presents=%llu ours_us=%llu/max%llu original_present_us=%llu/max%llu\r\n",
                     open ? "open" : "closed", static_cast<unsigned long long>(c),
                     static_cast<unsigned long long>(c ? ours / c : 0), static_cast<unsigned long long>(ours_max),
                     static_cast<unsigned long long>(c ? orig / c : 0), static_cast<unsigned long long>(orig_max));
        if (n > 0) WriteFile(log, line, static_cast<DWORD>((std::min)(n, static_cast<int>(sizeof(line)) - 1)), &written, nullptr);
    }
    {
        const uint64_t c = g_deferred_timing.n.exchange(0), f = g_deferred_timing.flush.exchange(0),
                       l = g_deferred_timing.lock.exchange(0), b = g_deferred_timing.boundary.exchange(0);
        n = snprintf(line, sizeof(line), "on12_boundary presents=%llu flush_us=%llu lock_us=%llu boundary_us=%llu\r\n",
            static_cast<unsigned long long>(c), static_cast<unsigned long long>(c ? f/c : 0),
            static_cast<unsigned long long>(c ? l/c : 0), static_cast<unsigned long long>(c ? b/c : 0));
        if (n > 0) WriteFile(log, line, static_cast<DWORD>((std::min)(n, static_cast<int>(sizeof(line)) - 1)), &written, nullptr);
    }
    auto nr_progress = na::nr::GetStats();
    n = snprintf(line, sizeof(line), "frame_progress nr_submitted=%llu nr_completed=%llu direct_queues=%u present_thread=%u\r\n",
        static_cast<unsigned long long>(nr_progress.gpu_submitted), static_cast<unsigned long long>(nr_progress.gpu_completed),
        g_known_direct_n.load(), ps.real_present_thread);
    if (n > 0) WriteFile(log, line, static_cast<DWORD>(n), &written, nullptr);
}

void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
              D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
{
    for (uint32_t i = 0; i < kSrvHeapSize; ++i) {
        if (!g_state.srv_used[i]) {
            g_state.srv_used[i] = true;
            cpu->ptr = g_state.srv_heap->GetCPUDescriptorHandleForHeapStart().ptr +
                       static_cast<SIZE_T>(i) * g_state.srv_stride;
            gpu->ptr = g_state.srv_heap->GetGPUDescriptorHandleForHeapStart().ptr +
                       static_cast<UINT64>(i) * g_state.srv_stride;
            return;
        }
    }
    cpu->ptr = 0;
    gpu->ptr = 0;
}
void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
             D3D12_GPU_DESCRIPTOR_HANDLE)
{
    SIZE_T base = g_state.srv_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (cpu.ptr < base) return;
    SIZE_T i = (cpu.ptr - base) / g_state.srv_stride;
    if (i < kSrvHeapSize) g_state.srv_used[i] = false;
}

// ---- WndProc: records input only; never calls ImGui. ----
void record_raw_input(HRAWINPUT h)
{
    alignas(8) BYTE buf[sizeof(RAWINPUT) + 64];
    UINT size = sizeof(buf);
    if (real_get_raw_input_data(h, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1))
        return;
    const RAWINPUT* ri = reinterpret_cast<const RAWINPUT*>(buf);
    if (ri->header.dwType != RIM_TYPEMOUSE) return;
    const RAWMOUSE& m = ri->data.mouse;
    std::lock_guard<std::mutex> lock(g_in.m);
    g_in.raw_mouse_seen = true;
    if (m.usFlags & MOUSE_MOVE_ABSOLUTE) {
        // Absolute: 0..65535 over the virtual screen; map into client space.
        int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN), sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        POINT p{static_cast<LONG>(m.lLastX * sw / 65535.0f), static_cast<LONG>(m.lLastY * sh / 65535.0f)};
        ScreenToClient(g_state.hwnd, &p);
        g_in.mouse_x = static_cast<float>(p.x);
        g_in.mouse_y = static_cast<float>(p.y);
    } else {
        g_in.mouse_x += static_cast<float>(m.lLastX);
        g_in.mouse_y += static_cast<float>(m.lLastY);
    }
    float w = static_cast<float>(g_in.client.right - g_in.client.left);
    float hgt = static_cast<float>(g_in.client.bottom - g_in.client.top);
    if (g_in.mouse_x < 0) g_in.mouse_x = 0;
    if (g_in.mouse_y < 0) g_in.mouse_y = 0;
    if (w > 0 && g_in.mouse_x > w - 1) g_in.mouse_x = w - 1;
    if (hgt > 0 && g_in.mouse_y > hgt - 1) g_in.mouse_y = hgt - 1;
    g_in.have_mouse = true;
    USHORT f = m.usButtonFlags;
    if (f & RI_MOUSE_LEFT_BUTTON_DOWN) g_in.buttons[0] = true;
    if (f & RI_MOUSE_LEFT_BUTTON_UP) g_in.buttons[0] = false;
    if (f & RI_MOUSE_RIGHT_BUTTON_DOWN) g_in.buttons[1] = true;
    if (f & RI_MOUSE_RIGHT_BUTTON_UP) g_in.buttons[1] = false;
    if (f & RI_MOUSE_MIDDLE_BUTTON_DOWN) g_in.buttons[2] = true;
    if (f & RI_MOUSE_MIDDLE_BUTTON_UP) g_in.buttons[2] = false;
    if (f & RI_MOUSE_WHEEL) g_in.wheel += static_cast<SHORT>(m.usButtonData) / 120.0f;
}

// A42 cursor model: while the menu is open the REAL Windows cursor is the
// menu cursor. Its position is read every frame (GetCursorPos), buttons via
// GetAsyncKeyState, so nothing depends on which window the game routes
// mouse messages to. The cursor is forced visible and unclipped on the
// window thread (these messages), and restored on close. Raw input and
// legacy mouse messages are still swallowed so the game gets nothing.
constexpr UINT kMsgCursorShow = WM_APP + 31;
constexpr UINT kMsgCursorRestore = WM_APP + 32;
constexpr UINT kMsgFill = WM_APP + 34;         // render-small: make the windowed game cover its monitor, borderless
constexpr UINT kMsgUnfill = WM_APP + 35;       // put the window's own frame, style and place back
int g_cursor_shows = 0;      // ShowCursor(TRUE) calls we made (window thread)
neural_alias::ClipRect real_client_on_screen(HWND hwnd)
{
    const na::native_present::NativeScope native;
    RECT r{};
    POINT at{};
    if (!hwnd || !GetClientRect(hwnd, &r) || !ClientToScreen(hwnd, &at)) return {};
    return {r.left + at.x, r.top + at.y, r.right + at.x, r.bottom + at.y};
}
void request_cursor_sync(HWND hwnd){
    if(hwnd && !g_cursor_message_pending.exchange(true))
        if(!PostMessageW(hwnd,kMsgCursorShow,0,0))g_cursor_message_pending.store(false);
}
// Window thread only. Messages carry no stale open/close command: always
// reconcile with current state, so rapid toggles cannot acquire twice or
// restore a cursor after a subsequent reopen.
void sync_cursor(){
    const bool open=g_open.load(std::memory_order_acquire) && g_initialized.load() &&
        g_menu_enabled.load() && !g_stopping.load();
    if(open){
        if(!g_cursor_owned.load()){
            g_cursor_thread.store(GetCurrentThreadId());g_game_cursor.store(GetCursor());
            {
                RECT held{};
                const bool known=GetClipCursor(&held)!=FALSE;
                const auto window=real_client_on_screen(g_state.hwnd);
                std::lock_guard<std::mutex> lock(g_menu_clip_m);
                g_menu_clip.Open(known?clip_rect(&held):std::nullopt,window);
            }
            POINT frozen{};
            if(real_get_cursor_pos(&frozen)){g_frozen_x.store(frozen.x);g_frozen_y.store(frozen.y);}
            while(g_cursor_shows<64){++g_cursor_shows;if(ShowCursor(TRUE)>=0)break;}
            g_cursor_owned.store(true,std::memory_order_release);
        }
        ClipCursor(nullptr);
        // ImGui caches its last cursor and may not notice another overlay or
        // the game changed it. Reassert on the INPUT owner, not Present's thread.
        real_set_cursor(g_menu_cursor);
    }else if(g_cursor_owned.exchange(false,std::memory_order_acq_rel)){
        while(g_cursor_shows>0){ShowCursor(FALSE);--g_cursor_shows;}
        real_set_cursor(g_game_cursor.load());
        const auto window=real_client_on_screen(g_state.hwnd);
        const bool front=game_in_front();
        bool asked=false;
        std::optional<neural_alias::ClipRect> hold;
        {
            std::lock_guard<std::mutex> lock(g_menu_clip_m);
            asked=g_menu_clip.Asked();
            hold=g_menu_clip.Close(window,front);
        }
        if(hold){const RECT r{hold->left,hold->top,hold->right,hold->bottom};ClipCursor(&r);}
        na::eventlog::Emit("cursor_clip","menu_closed held=%ld,%ld,%ld,%ld window=%ld,%ld,%ld,%ld game_asked_meanwhile=%d in_front=%d",
                           hold?hold->left:0l,hold?hold->top:0l,hold?hold->right:0l,hold?hold->bottom:0l,
                           window.left,window.top,window.right,window.bottom,asked?1:0,front?1:0);
    }
}
bool small_covers_monitor(HWND hwnd, na::native_present::Size client)
{
    const na::native_present::NativeScope native;
    MONITORINFO mi{}; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return true;
    return client.w + 2 >= static_cast<UINT>(mi.rcMonitor.right - mi.rcMonitor.left) &&
           client.h + 2 >= static_cast<UINT>(mi.rcMonitor.bottom - mi.rcMonitor.top);
}
// Every message the GAME's window procedure receives, after our own input handling.
// Render-small: a posted live-size request becomes the game's virtual WM_SIZE, and mouse
// coordinates are mapped once into the game's render-size client.
LRESULT call_game_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (small_screen()) {
        WINDOWPOS scratch{}; // must outlive the game's call
        // A REAL window resize (not our posted request): the new physical size and its render size
        // go together, with the presenter's exact scale and rounding.
        // WM_WINDOWPOSCHANGED comes first, and windowing libraries (SDL) read the size there and never again: the new size
        // must already be the one they are told.
        const bool moved = msg == WM_WINDOWPOSCHANGED && lp && !IsIconic(hwnd);
        if ((msg == WM_SIZE && wp != SIZE_MINIMIZED) || moved) {
            na::native_present::Size out{LOWORD(lp), HIWORD(lp)};
            if (moved) {
                const na::native_present::NativeScope native;
                RECT client{};
                out = {};
                if (GetClientRect(hwnd, &client)) out = {static_cast<UINT>(client.right), static_cast<UINT>(client.bottom)};
            }
            // Gate: the window covers its monitor and the game itself put it at the size it is TOLD (a window
            // call we do not translate: a placement restore, a mode-sized ResizeTarget, a focus handler). That is
            // not a new real screen. Reading it as one would tell the game a second, smaller screen (the double
            // shrink of the first real game run). The game keeps its told size and the window goes back over
            // the monitor once the game has handled the message.
            const auto st = na::native_present::GetSizeState();
            const auto told = na::native_present::ToldSize();
            const auto near_px = [](UINT a, UINT b) { return (a > b ? a - b : b - a) <= 2; };
            const bool game_shrank_covered = g_gate_covered.load() && st.enabled && st.hwnd == hwnd && out.w && out.h &&
                near_px(out.w, told.w) && near_px(out.h, told.h) && !small_covers_monitor(hwnd, out);
            if (game_shrank_covered && !moved) { // the WM_SIZE that follows is where the window is put back
                const LRESULT r = CallWindowProcW(g_state.orig_wndproc, hwnd, msg, wp, lp); // already the told size
                const uint32_t n = g_gate_recovers.fetch_add(1) + 1;
                if (n <= kGateRecoverLimit) gate_recover_window(hwnd);
                na::eventlog::Emit("fullscreen_gate", "window_shrunk_by_game to=%ux%u told=%ux%u real=%ux%u covered_again=%d count=%u",
                                   out.w, out.h, told.w, told.h, st.output.w, st.output.h, n <= kGateRecoverLimit ? 1 : 0, n);
                return r;
            }
            // Without a smaller picture of ours the game simply hears what Windows says; its buffers stay its own.
            if (out.w && out.h && !game_shrank_covered && (small_scale() < 1.0 || st.request || !na::j2::RenderSmall() || small_size_told())) {
                const auto full = st.mode.w ? st.mode : out; // a pretended fullscreen has its display mode's size
                na::native_present::BeginWindowResize(hwnd, full, small_render_for(full, small_scale()));
            }
        }
        if (na::native_present::PrepareSizeMessage(hwnd, msg, wp, lp, scratch) == na::native_present::MessageAction::Consume) return 0;
        na::native_present::MapGameMouseMessage(hwnd, msg, lp);
        if (msg == WM_GETMINMAXINFO && lp) {
            auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
            const MINMAXINFO before = *limits;
            const LRESULT r = CallWindowProcW(g_state.orig_wndproc, hwnd, msg, wp, lp);
            na::native_present::RewriteWindowLimits(hwnd, before, limits);
            return r;
        }
        if (msg == WM_NCCALCSIZE && lp) {
            auto* area = reinterpret_cast<RECT*>(lp); // the first rectangle of NCCALCSIZE_PARAMS as well
            const RECT whole = *area;
            const LRESULT r = CallWindowProcW(g_state.orig_wndproc, hwnd, msg, wp, lp);
            na::native_present::RewriteClientArea(hwnd, whole, area);
            return r;
        }
        return CallWindowProcW(g_state.orig_wndproc, hwnd, msg, wp, lp);
    }
    return CallWindowProcW(g_state.orig_wndproc, hwnd, msg, wp, lp);
}
// ---- Fill screen ----
// In borderless or exclusive full screen the game sizes itself from the monitor and ignores
// our smaller-size request (p36120: resize asked 3, ok 1, failed 2, stayed DLAA). In a window
// it follows every request. So the game stays in its windowed mode and we make that window
// borderless and the size of its monitor: it looks like borderless full screen, while the
// game still believes it is a window. All window changes happen on the window's own thread
// (posted messages), never from Present. If the game keeps putting its frame back, we stop.
struct FillState {
    bool saved = false, filled = false, gave_up = false;
    LONG_PTR style = 0, ex_style = 0;
    RECT rect{};
    uint32_t fills = 0;
    ULONGLONG window_start = 0;
};
FillState g_fill; // window thread only
std::atomic<bool> g_fill_pending{false};
std::atomic<bool> g_fill_active{false};
std::atomic<bool> g_fill_gave_up{false};
constexpr LONG_PTR kFrameStyles = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME;
constexpr LONG_PTR kFrameExStyles = WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE;
bool window_fills_monitor(HWND hwnd, RECT* monitor_rect)
{
    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return true; // unknown: leave it alone
    if (monitor_rect) *monitor_rect = mi.rcMonitor;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return true;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    return !(style & (WS_CAPTION | WS_THICKFRAME)) && EqualRect(&r, &mi.rcMonitor);
}
void handle_fill_message(HWND hwnd, bool fill)
{
    g_fill_pending.store(false, std::memory_order_release);
    if (fill) {
        if (g_fill.gave_up || IsIconic(hwnd)) return;
        RECT mon{};
        if (window_fills_monitor(hwnd, &mon)) { g_fill.filled = true; g_fill_active.store(true); return; }
        const ULONGLONG now = GetTickCount64();
        if (now - g_fill.window_start > 30000) { g_fill.window_start = now; g_fill.fills = 0; }
        if (++g_fill.fills > 5) { // the game restores its frame every time: stop fighting it
            g_fill.gave_up = true;
            g_fill_gave_up.store(true);
            na::eventlog::Emit("fill_screen", "gave_up=1 reason=\"the game keeps restoring its window frame\"");
            return;
        }
        if (!g_fill.saved) {
            g_fill.style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            g_fill.ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            GetWindowRect(hwnd, &g_fill.rect);
            g_fill.saved = true;
        }
        const LONG_PTR style = (GetWindowLongPtrW(hwnd, GWL_STYLE) & ~kFrameStyles) | WS_POPUP;
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & ~kFrameExStyles;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
        const BOOL ok = SetWindowPos(hwnd, nullptr, mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top,
                                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        g_fill.filled = ok != FALSE;
        g_fill_active.store(g_fill.filled);
        na::eventlog::Emit("fill_screen", "filled=%u monitor=%ldx%ld at=%ld,%ld was{%ldx%ld style=0x%llX} attempt=%u error=%lu",
                           ok ? 1u : 0u, long(mon.right - mon.left), long(mon.bottom - mon.top), long(mon.left), long(mon.top),
                           long(g_fill.rect.right - g_fill.rect.left), long(g_fill.rect.bottom - g_fill.rect.top),
                           (unsigned long long)g_fill.style, g_fill.fills, ok ? 0ul : GetLastError());
    } else {
        if (!g_fill.saved) return;
        SetWindowLongPtrW(hwnd, GWL_STYLE, g_fill.style);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, g_fill.ex_style);
        const RECT& r = g_fill.rect;
        SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        na::eventlog::Emit("fill_screen", "restored=1 size=%ldx%ld", long(r.right - r.left), long(r.bottom - r.top));
        g_fill = FillState{};
        g_fill_active.store(false);
        g_fill_gave_up.store(false);
    }
}
// Present thread, cheap: every 30 game frames, ask the window thread to fill or restore.
void fill_screen_tick(IDXGISwapChain* sc)
{
    static uint32_t n = 0;
    if (++n % 30 || !sc || !na::j2::RenderSmall()) return;
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d)) || !d.OutputWindow || !IsWindow(d.OutputWindow)) return;
    const bool want = na::settings::Get().fill_screen.load(std::memory_order_relaxed) != 0;
    if (g_fill_pending.load(std::memory_order_acquire)) return;
    if (want && d.Windowed && !g_fill_gave_up.load() && !IsIconic(d.OutputWindow) && !window_fills_monitor(d.OutputWindow, nullptr)) {
        g_fill_pending.store(true, std::memory_order_release);
        if (!PostMessageW(d.OutputWindow, kMsgFill, 0, 0)) g_fill_pending.store(false);
    } else if (!want && g_fill_active.load()) {
        g_fill_pending.store(true, std::memory_order_release);
        if (!PostMessageW(d.OutputWindow, kMsgUnfill, 0, 0)) g_fill_pending.store(false);
    }
}
std::mutex g_home_m; // a leaf
neural_alias::HomeKey g_home; // core/home_key.hpp: one press, known by its message or by the key's own state
// Home, or Ctrl+Delete held and Home pressed: show or put away the picture tools; the menu stays as it is then.
void home_pressed(bool picture_tools, const char* by)
{
    if (picture_tools) {
        const bool revealed = !g_lens_revealed.load(std::memory_order_relaxed);
        g_lens_revealed.store(revealed, std::memory_order_release);
        na::eventlog::Emit("looking_glass", "revealed=%u by=ctrl_delete_home%s", revealed ? 1u : 0u, by);
        return;
    }
    const bool open = !g_open.load(std::memory_order_relaxed);
    g_open.store(open, std::memory_order_release);
    na::eventlog::Emit("menu_home", "open=%u%s", open ? 1u : 0u, by);
}
LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
// Once a picture. A game can keep the key's message from its window (keys as raw input only, or read on another window).
void look_at_home()
{
    if (!g_menu_enabled.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) return;
    const HWND hwnd = g_pad_hwnd.load(std::memory_order_acquire);
    if (!hwnd) return;
    const bool down = (real_get_async_key_state(VK_HOME) & 0x8000) != 0, in_front = game_in_front();
    {
        std::lock_guard<std::mutex> lock(g_home_m);
        if (!g_home.Look(down, in_front, GetTickCount())) return;
    }
    // WHY log: is our window procedure still the first one, and does the key reach another window?
    GUITHREADINFO ui{};
    ui.cbSize = sizeof ui;
    GetGUIThreadInfo(GetWindowThreadProcessId(hwnd, nullptr), &ui);
    na::eventlog::Emit("menu_home", "the key was pressed and its message did not come: procedure_first=%d focus_here=%d front_here=%d alt=%d",
                       GetWindowLongPtrW(hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&OverlayWndProc) ? 1 : 0, ui.hwndFocus == hwnd ? 1 : 0,
                       GetForegroundWindow() == GetAncestor(hwnd, GA_ROOT) ? 1 : 0, real_get_async_key_state(VK_MENU) & 0x8000 ? 1 : 0);
    home_pressed((real_get_async_key_state(VK_CONTROL) & 0x8000) && (real_get_async_key_state(VK_DELETE) & 0x8000), " by=key_state");
    request_cursor_sync(hwnd); // the pointer belongs to the window's thread
}
std::atomic<bool> g_true_at_close{false}; // [present] true_size_at_close=1
// A game may save the size it has when it closes, or whenever its size changes. Told a smaller one, it gets its full size
// back before it hears that it is to close: for WM_CLOSE as a real change, with time to rebuild and save (the message waits
// for that, 1.2 s at most); where Windows waits for the answer, by the messages alone.
constexpr UINT_PTR kCloseTimer = 0x4E41434C;
constexpr uint64_t kCloseWaitMs = 1200, kCloseHoldMs = 10000;
std::atomic<uint64_t> g_close_at{0}; // GetTickCount64 of the close held back
std::atomic<bool> g_close_waits{false}, g_close_pass{false};
uint32_t g_close_full = 0;           // window thread: looks in a row that found the game at full size
// The level rests: also for a while after the message went on, for a game that asks its player first.
bool small_closing()
{
    const uint64_t at = g_close_at.load(std::memory_order_relaxed);
    return at && GetTickCount64() - at < kCloseHoldMs;
}
void tell_full_size(HWND hwnd)
{
    namespace np = na::native_present;
    const np::Size full = np::FullSize();
    if (!full.w || !full.h || !g_state.orig_wndproc) return;
    RECT w{};
    { const np::NativeScope native; GetWindowRect(hwnd, &w); }
    WINDOWPOS at{hwnd, nullptr, w.left, w.top, static_cast<int>(full.w), static_cast<int>(full.h), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | 0x0800 | 0x1000};
    CallWindowProcW(g_state.orig_wndproc, hwnd, WM_WINDOWPOSCHANGED, 0, reinterpret_cast<LPARAM>(&at));
    CallWindowProcW(g_state.orig_wndproc, hwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(full.w, full.h));
}
// True: the message is not for the game now.
bool small_hold_close(HWND hwnd, UINT msg, WPARAM wp)
{
    namespace np = na::native_present;
    if (msg == WM_TIMER && wp == kCloseTimer) {
        const np::ctl::Status c = np::ctl::Get();
        const bool full = !small_size_told() && !np::GetSizeState().request && c.phase == np::ctl::Phase::Idle && np::ctl::AtOwnSize(c);
        g_close_full = full ? g_close_full + 1 : 0;
        const uint64_t waited = GetTickCount64() - g_close_at.load();
        if (g_close_full < 3 && waited < kCloseWaitMs) return true; // three looks: a picture or two at full size for its own saving
        KillTimer(hwnd, kCloseTimer);
        g_close_waits.store(false);
        g_close_pass.store(true);
        na::eventlog::Emit("small_window", "closing: the game has its full size=%d after_ms=%llu, its WM_CLOSE goes on", full ? 1 : 0, static_cast<unsigned long long>(waited));
        if (!PostMessageW(hwnd, WM_CLOSE, 0, 0)) g_close_pass.store(false);
        return true;
    }
    if (msg != WM_CLOSE) return false;
    if (g_close_pass.exchange(false)) return false;
    if (g_close_waits.load()) return true;
    if (!g_true_at_close.load(std::memory_order_relaxed) || !(small_size_told() || g_stage.load() != kStageNone || g_demote_stage.load() == kDemoteWindowed)) return false;
    if (!SetTimer(hwnd, kCloseTimer, 30, nullptr)) return false;
    g_close_full = 0;
    g_close_at.store(GetTickCount64());
    g_close_waits.store(true);
    na::eventlog::Emit("small_window", "closing: the game gets its full size back before it hears WM_CLOSE");
    return true;
}
LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_CLOSE || msg == WM_DESTROY) refusal_closes();
    if (small_hold_close(hwnd, msg, wp)) return 0;
    const bool closing = msg == WM_CLOSE || msg == WM_DESTROY || msg == WM_QUERYENDSESSION || msg == WM_ENDSESSION;
    if ((msg == WM_CLOSE || msg == WM_QUERYENDSESSION) && g_true_at_close.load(std::memory_order_relaxed) && (small_size_told() || g_demote_stage.load() == kDemoteWindowed)) {
        g_close_at.store(GetTickCount64()); // a shutdown the player calls off: the level comes back after a while
        const na::native_present::TrueSizeScope full(true);
        tell_full_size(hwnd);
        na::eventlog::Emit("small_window", "closing: full size told by messages before %s", msg == WM_CLOSE ? "WM_CLOSE" : "WM_QUERYENDSESSION");
    }
    const na::native_present::TrueSizeScope true_size(closing && g_true_at_close.load(std::memory_order_relaxed));
    na::latency::pcl::Message(msg, wp);
    if (msg == WM_KEYDOWN && wp == VK_HOME && !(lp & (1 << 30))) {
        {
            std::lock_guard<std::mutex> lock(g_home_m);
            if (!g_home.Message(static_cast<uint32_t>(GetMessageTime()))) return 0; // this press counted already, or was another program's
        }
        home_pressed((real_get_key_state(VK_CONTROL) & 0x8000) && (real_get_key_state(VK_DELETE) & 0x8000), "");
        sync_cursor(); // close restores even if the game stops presenting
        return 0;
    }
    if (msg == WM_KEYDOWN && !(lp & (1 << 30)) && na::j2::Enabled()) {
        const uint32_t key = na::settings::Get().j2_capture_key.load(std::memory_order_relaxed);
        if (key && wp == key && !na::capture::j2::Armed()) { // J2 evidence capture, N consecutive frames
            if (GetKeyState(VK_SHIFT) & 0x8000) { if (!na::j2::SmearTestRunning()) na::j2::StartSmearTest(); } // Shift: the smear test
            else {
                const auto frames = na::settings::Get().j2_capture_frames.load();
                if (na::capture::j2::RequestTimestamped(frames)) {
                    const auto* directory = na::capture::j2::Directory();
                    if (na::on12::NativeRoute()) na::native11::hud_free::CaptureFrames(directory, frames);
                    else na::capture::scene_blend::ArmDx12(directory, frames);
                }
            }
        }
    }
    if (msg == WM_KEYDOWN && !(lp & (1 << 30)) && !(GetKeyState(VK_SHIFT) & 0x8000) && na::present::LiveFrameGeneration() &&
        na::settings::Get().fg_enabled.load(std::memory_order_relaxed)) {
        // Live x2: the capture key also saves the pictures actually presented (previous-real / generated / next-real).
        const uint32_t key = na::settings::Get().j2_capture_key.load(std::memory_order_relaxed);
        if (key && wp == key) {
            char why[160] = {};
            if (!na::present::RequestOutputCapture(8, why, sizeof why)) na::eventlog::Emit("fg_capture", "%s", why);
            else na::eventlog::Emit("fg_capture", "requested: 8 generated pictures with the real frames around them");
        }
    }
    if (msg == kMsgCursorShow || msg == kMsgCursorRestore) {
        g_cursor_message_pending.store(false);
        sync_cursor();
        return 0;
    }
    if (msg == kMsgFill || msg == kMsgUnfill) { handle_fill_message(hwnd, msg == kMsgFill); return 0; }
    if (!g_open.load(std::memory_order_acquire) || !g_state.imgui_ready)
        return call_game_wndproc(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_INPUT:
        record_raw_input(reinterpret_cast<HRAWINPUT>(lp));
        return DefWindowProcW(hwnd, msg, wp, lp); // required cleanup; game not called
    case WM_MOUSEMOVE: {
        std::lock_guard<std::mutex> lock(g_in.m);
        if (!g_in.raw_mouse_seen) {
            g_in.mouse_x = static_cast<float>(static_cast<short>(LOWORD(lp)));
            g_in.mouse_y = static_cast<float>(static_cast<short>(HIWORD(lp)));
            g_in.have_mouse = true;
        }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: {
        std::lock_guard<std::mutex> lock(g_in.m);
        if (!g_in.raw_mouse_seen) {
            int b = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) ? 0
                    : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK) ? 1 : 2;
            bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
                        msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK;
            g_in.buttons[b] = down;
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        std::lock_guard<std::mutex> lock(g_in.m);
        if (!g_in.raw_mouse_seen) g_in.wheel += GET_WHEEL_DELTA_WPARAM(wp) / 120.0f;
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        std::lock_guard<std::mutex> lock(g_in.m);
        if (g_in.keys.size() < 64)
            g_in.keys.push_back({static_cast<int>(wp), msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN});
        return 0;
    }
    case WM_CHAR: case WM_SYSCHAR: case WM_MOUSEHWHEEL: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        return 0;
    case WM_SETCURSOR:
        sync_cursor();
        return TRUE;
    default:
        return call_game_wndproc(hwnd, msg, wp, lp);
    }
}

// ---- XInput detour: the game sees a neutral pad while the menu is open;
// the menu polls the original independently (the game may stop polling). ----
DWORD WINAPI xinput_common(int slot, DWORD idx, XINPUT_STATE* st, const void* caller)
{
    game_asks_input(na::latency::InputCall::State, caller);
    DWORD r = g_orig_xinput[slot](idx, st);
    if (r == ERROR_SUCCESS && st) note_game_input();
    if (r == ERROR_SUCCESS && st) {
        // Select is held back while down (it may be the hold that opens the menu); a quick press
        // reaches the game on release (core/gamepad SelectGate). Every player's pad rests while the
        // menu is open. Asked on every read, open or not, so the gate sees each press from its start;
        // the packet number moves on when only our change differs.
        const bool resting = g_open.load(std::memory_order_acquire);
        uint32_t packet = st->dwPacketNumber;
        const WORD shown = na::pad::ForGame(idx, st->Gamepad.wButtons, resting, &packet);
        if (resting) st->Gamepad = XINPUT_GAMEPAD{};
        st->Gamepad.wButtons = shown;
        st->dwPacketNumber = packet;
    }
    return r;
}
DWORD WINAPI XInputDetour0(DWORD i, XINPUT_STATE* s) { return xinput_common(0, i, s, _ReturnAddress()); }
DWORD WINAPI XInputDetour1(DWORD i, XINPUT_STATE* s) { return xinput_common(1, i, s, _ReturnAddress()); }
DWORD WINAPI XInputDetour2(DWORD i, XINPUT_STATE* s) { return xinput_common(2, i, s, _ReturnAddress()); }
// XInputGetStateEx (entry 100 by number, without a name; some libraries prefer it): only the moment of the ask.
XInputGetStateFn g_orig_xinput_ex[2] = {};
template <int I>
DWORD WINAPI DetourXInputEx(DWORD i, XINPUT_STATE* s)
{
    game_asks_input(na::latency::InputCall::State, _ReturnAddress());
    return g_orig_xinput_ex[I](i, s);
}

// Controller thread: Select (View, Back, Share/Create, -) has been held for two seconds.
// The same as Home: opens or closes the menu, while the game is the window in front.
void pad_open_hold()
{
    if (!g_menu_enabled.load(std::memory_order_acquire) || g_stopping.load(std::memory_order_acquire)) return;
    const HWND hwnd = g_pad_hwnd.load(std::memory_order_acquire);
    if (!hwnd || GetForegroundWindow() != GetAncestor(hwnd, GA_ROOT)) return;
    const bool open = !g_open.load(std::memory_order_relaxed);
    g_open.store(open, std::memory_order_release);
    na::eventlog::Emit("menu_home", "open=%u by=controller", open ? 1u : 0u);
    request_cursor_sync(hwnd); // the pointer belongs to the window's thread
}
void pad_log(const char* line) { na::eventlog::Emit("controller", "%s", line); }

ImGuiKey vk_to_key(int vk)
{
    switch (vk) {
    case VK_TAB: return ImGuiKey_Tab;
    case VK_LEFT: return ImGuiKey_LeftArrow;
    case VK_RIGHT: return ImGuiKey_RightArrow;
    case VK_UP: return ImGuiKey_UpArrow;
    case VK_DOWN: return ImGuiKey_DownArrow;
    case VK_PRIOR: return ImGuiKey_PageUp;
    case VK_NEXT: return ImGuiKey_PageDown;
    case VK_END: return ImGuiKey_End;
    case VK_BACK: return ImGuiKey_Backspace;
    case VK_SPACE: return ImGuiKey_Space;
    case VK_RETURN: return ImGuiKey_Enter;
    case VK_ESCAPE: return ImGuiKey_Escape;
    default: return ImGuiKey_None;
    }
}

// Render thread: apply recorded input to ImGui before NewFrame.
void apply_input(bool just_opened)
{
    ImGuiIO& io = ImGui::GetIO();
    // Every controller (Xbox, PlayStation, Nintendo, plain HID), read on its own thread (core/gamepad).
    XINPUT_GAMEPAD fresh_pad=input::FromReader(na::pad::Read());
    std::lock_guard<std::mutex> lock(g_in.m);
    GetClientRect(g_state.hwnd, &g_in.client);
    if (just_opened) {
        g_in.wheel = 0;
        g_in.keys.clear();
    }
    // A42: the real cursor's position and buttons, independent of message routing.
    POINT cp{};
    if (real_get_cursor_pos(&cp) && ScreenToClient(g_state.hwnd, &cp)) {
        float w = static_cast<float>(g_in.client.right - g_in.client.left);
        float hgt = static_cast<float>(g_in.client.bottom - g_in.client.top);
        g_in.mouse_x = static_cast<float>(cp.x);
        g_in.mouse_y = static_cast<float>(cp.y);
        if (g_in.mouse_x < 0) g_in.mouse_x = 0;
        if (g_in.mouse_y < 0) g_in.mouse_y = 0;
        if (w > 0 && g_in.mouse_x > w - 1) g_in.mouse_x = w - 1;
        if (hgt > 0 && g_in.mouse_y > hgt - 1) g_in.mouse_y = hgt - 1;
        g_in.have_mouse = true;
    }
    if (g_in.have_mouse) {
        io.AddMousePosEvent(g_in.mouse_x, g_in.mouse_y);
        g_mouse_x.store(g_in.mouse_x);
        g_mouse_y.store(g_in.mouse_y);
    }
    const int vks[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
    const bool in_front = game_in_front();
    for (int b = 0; b < 3; ++b) {
        bool down = in_front && (real_get_async_key_state(vks[b]) & 0x8000) != 0;
        down = g_in.mouse_handover[b].Update(down, just_opened);
        io.AddMouseButtonEvent(b, down);
    }
    if (g_in.wheel != 0.0f) {
        io.AddMouseWheelEvent(0.0f, g_in.wheel);
        g_in.wheel = 0.0f;
    }
    for (const InputState::Key& k : g_in.keys) {
        ImGuiKey key = vk_to_key(k.vk);
        if (key != ImGuiKey_None) io.AddKeyEvent(key, k.down);
    }
    g_in.keys.clear();
    {
        if (!g_in.pad_handover.Update(input::Navigating(fresh_pad), just_opened)) fresh_pad = {};
        const XINPUT_GAMEPAD& g = fresh_pad;
        // Always send up/zero events on disconnect or failed polling. Skipping
        // these events leaves ImGui's previous buttons/axes held indefinitely.
        auto btn = [&](ImGuiKey key, WORD mask) { io.AddKeyEvent(key, (g.wButtons & mask) != 0); };
        btn(ImGuiKey_GamepadDpadUp, XINPUT_GAMEPAD_DPAD_UP);
        btn(ImGuiKey_GamepadDpadDown, XINPUT_GAMEPAD_DPAD_DOWN);
        btn(ImGuiKey_GamepadDpadLeft, XINPUT_GAMEPAD_DPAD_LEFT);
        btn(ImGuiKey_GamepadDpadRight, XINPUT_GAMEPAD_DPAD_RIGHT);
        btn(ImGuiKey_GamepadFaceDown, XINPUT_GAMEPAD_A);
        btn(ImGuiKey_GamepadFaceRight, XINPUT_GAMEPAD_B);
        btn(ImGuiKey_GamepadFaceLeft, XINPUT_GAMEPAD_X);
        btn(ImGuiKey_GamepadFaceUp, XINPUT_GAMEPAD_Y);
        btn(ImGuiKey_GamepadStart, XINPUT_GAMEPAD_START);
        btn(ImGuiKey_GamepadBack, XINPUT_GAMEPAD_BACK);
        btn(ImGuiKey_GamepadL1, XINPUT_GAMEPAD_LEFT_SHOULDER);
        btn(ImGuiKey_GamepadR1, XINPUT_GAMEPAD_RIGHT_SHOULDER);
        auto axis = [&](ImGuiKey key, SHORT v, SHORT lo, SHORT hi) {
            float t = (static_cast<float>(v) - lo) / static_cast<float>(hi - lo);
            if (t < 0) t = 0; if (t > 1) t = 1;
            io.AddKeyAnalogEvent(key, t > 0.1f, t);
        };
        axis(ImGuiKey_GamepadLStickLeft, g.sThumbLX, -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, -32768);
        axis(ImGuiKey_GamepadLStickRight, g.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, 32767);
        axis(ImGuiKey_GamepadLStickUp, g.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, 32767);
        axis(ImGuiKey_GamepadLStickDown, g.sThumbLY, -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, -32768);
    }
}

// The game resizes its buffers: the pair stays, for it holds pictures of its own. The next menu frame drops it if the picture
// on screen has another size or format (looking_glass::Matches). At a level of the smaller window the game changes size
// between the Before and the After picture while the picture on screen keeps the screen's size.
void release_buffers_locked(bool keep_pair = false)
{
    if (!keep_pair) clear_lens_pair();
    for (FrameCtx& f : g_state.frames) f.back_buffer.Reset();
    g_state.buffers_ready = false;
}

bool ensure_buffers_locked(IDXGISwapChain* sc)
{
    if (g_state.buffers_ready) return true;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc))) return false;
    g_state.backbuffer_count = desc.BufferCount;
    // Draw-resource lifetime follows submitted overlay draws, not the native
    // FG swapchain's image index. Allow a short GPU backlog without dropping
    // the menu, while keeping every allocator/RTV/ImGui slot fenced together.
    UINT count = (std::max)(8u, desc.BufferCount);
    if ((g_state.frames.size() != count || g_state.format != desc.BufferDesc.Format) &&
        !menu_draws_complete()) return false;
    if (g_state.frames.size() != count) {
        std::vector<FrameCtx> frames(count);
        ComPtr<ID3D12DescriptorHeap> rtv_heap;
        D3D12_DESCRIPTOR_HEAP_DESC rh{};
        rh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rh.NumDescriptors = count;
        if (FAILED(g_state.device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_heap))))
            return false;
        for (UINT i = 0; i < count; ++i) {
            if (FAILED(g_state.device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                    IID_PPV_ARGS(&frames[i].completion)))) return false;
            if (FAILED(g_state.device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frames[i].allocator))))
                return false;
            frames[i].rtv.ptr =
                rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr +
                static_cast<SIZE_T>(i) * g_state.rtv_stride;
        }
        g_state.frames=std::move(frames);
        g_state.rtv_heap=std::move(rtv_heap);
    }
    g_state.format = desc.BufferDesc.Format;
    // A71 (the team B-007): back buffers are NOT retained here. A cached buffer
    // reference keeps the swap chain alive past the game's last Release and
    // makes its replacement chain for the same window fail (E_ACCESSDENIED).
    // acquire_back_buffer_locked fetches the current buffer for one frame.
    g_state.buffers_ready = true;
    return true;
}

// The current real back buffer for THIS frame only: fetched, its RTV
// (re)written, used, and released by the caller before the Present returns.
bool acquire_back_buffer_locked(IDXGISwapChain* sc, UINT idx, D3D12_CPU_DESCRIPTOR_HANDLE target_rtv, ComPtr<ID3D12Resource>& out,
                                ID3D12CommandQueue* queue = nullptr, na::on12::Borrowed* borrowed = nullptr)
{
    if (idx >= g_state.backbuffer_count) return false;
    if (FAILED(real_get_buffer(sc, idx, IID_PPV_ARGS(&out)))) {
        // DX11 game on our 11on12 device: borrow the D3D12 buffer underneath for this draw.
        if (!borrowed || !na::on12::UnwrapBackBuffer(sc, idx, queue, g_state.format, out.ReleaseAndGetAddressOf(), *borrowed)) return false;
    }
    D3D12_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = g_state.format;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_state.device->CreateRenderTargetView(out.Get(), &rtv, target_rtv);
    return true;
}

// Only called before any menu draw, or after all old draws retired. Core
// device/queue ownership survives a failed menu allocation/backend startup.
void glass_stop_locked();
void discard_menu_init_locked()
{
    if(g_state.imgui_context_created){
        auto& io=ImGui::GetIO();
        if(io.BackendRendererUserData){g_menu_textures.Collect(true);ImGui_ImplDX12_Shutdown();}
        if(io.BackendPlatformUserData)ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();g_state.imgui_context_created=false;
    }
    if(g_state.hwnd && g_state.orig_wndproc)
        SetWindowLongPtrW(g_state.hwnd,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(g_state.orig_wndproc));
    g_small_wndproc_ready.store(nullptr, std::memory_order_release);
    g_state.orig_wndproc=nullptr;g_state.hwnd=nullptr;g_pad_hwnd.store(nullptr);g_state.swapchain=nullptr;adopt_chain(nullptr);
    g_state.imgui_ready=false;g_state.buffers_ready=false;
    glass_stop_locked();
    g_state.frames.clear();g_state.imgui_slot_fences.clear();g_state.list.Reset();
    g_state.rtv_heap.Reset();g_state.srv_heap.Reset();
    if(g_state.fence_event)CloseHandle(g_state.fence_event);
    g_state.fence_event=nullptr;g_texture_queue.store(nullptr,std::memory_order_release);g_state.texture_queue.Reset();
    g_initialized.store(0,std::memory_order_release);
}
bool ensure_init_locked(IDXGISwapChain* sc)
{
    if (g_state.imgui_ready) {
        // A replacement chain may belong to a NEW graphics device (the game rebuilt it after a driver
        // reset, or a launcher handed over to the game) or to another window. The menu's lists, heaps
        // and textures belong to the old device and its input hook to the old window: drawing with
        // them on the new chain removed the device. Compare both; on a change everything of the menu
        // is discarded and made again below, as at the first start.
        ComPtr<ID3D12Device> now_device;
        DXGI_SWAP_CHAIN_DESC now_desc{};
        const bool device_changed = SUCCEEDED(swapchain_d3d12_device(sc, now_device)) && now_device && now_device.Get() != g_state.device.Get();
        const bool window_changed = SUCCEEDED(sc->GetDesc(&now_desc)) && now_desc.OutputWindow && g_state.hwnd && now_desc.OutputWindow != g_state.hwnd;
        if (device_changed || window_changed) {
            const bool old_lost = g_state.device && FAILED(g_state.device->GetDeviceRemovedReason());
            if (!old_lost && !menu_draws_complete()) return false; // its own draws still run on the old device: next frame; never wait in Present
            na::eventlog::Emit("overlay", "the game's chain now belongs to another %s%s%s: the menu is rebuilt for it (old device %s)",
                               device_changed ? "device" : "", device_changed && window_changed ? " and " : "", window_changed ? "window" : "",
                               old_lost ? "lost" : "alive");
            discard_menu_init_locked();
        }
    }
    if (g_state.imgui_ready) {
        // A78: a replacement chain for the same window (on_chain_gone cleared
        // the slot) must be adopted here; the early return never did, so
        // resizes and later chain deaths went unnoticed and the buffer
        // bookkeeping (format, heap, frame count) stayed stale (the team's
        // lifecycle matrix: menu open across replacement removed the device).
        const DXGI_FORMAT before = g_state.format;
        const size_t frames_before = g_state.frames.size();
        if (!ensure_buffers_locked(sc)) return false;
        g_state.swapchain = sc;
        adopt_chain(sc);
        if (before != g_state.format || frames_before != g_state.frames.size()) {
            // The DX12 backend's pipeline is built for one render-target
            // format and frame count: re-create it for the new chain. The
            // ImGui context, fonts and the Win32 backend stay; device objects
            // are rebuilt right away (eager, as at first init).
            if(!menu_draws_complete())return false; // retry next frame; never wait in Present
            g_menu_textures.Collect(true);
            ImGui_ImplDX12_Shutdown();
            ImGui_ImplDX12_InitInfo info{};
            info.Device = g_state.device.Get();
            info.CommandQueue = g_state.texture_queue.Get();
            info.NumFramesInFlight = static_cast<int>(g_state.frames.size());
            info.RTVFormat = g_state.format;
            info.DSVFormat = DXGI_FORMAT_UNKNOWN;
            info.SrvDescriptorHeap = g_state.srv_heap.Get();
            info.SrvDescriptorAllocFn = &SrvAlloc;
            info.SrvDescriptorFreeFn = &SrvFree;
            if (!ImGui_ImplDX12_Init(&info) || !ImGui_ImplDX12_CreateDeviceObjects()) { discard_menu_init_locked(); return false; }
            g_state.imgui_draws = 0;
            g_state.imgui_slot_fences.assign(g_state.frames.size(), 0);
        }
        return true;
    }
    struct MenuAttempt {
        bool committed=false;
        ~MenuAttempt(){if(!committed)discard_menu_init_locked();}
    } attempt;
    if (FAILED(swapchain_d3d12_device(sc, g_state.device))) return false;
    na::gputime::SetDevice(g_state.device.Get());
    na::smallcover::SetDevice(g_state.device.Get());
    g_state.rtv_stride = g_state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_state.srv_stride = g_state.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC sh{};
    sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    sh.NumDescriptors = kSrvHeapSize;
    sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_state.device->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&g_state.srv_heap)))) return false;
    g_state.srv_used.assign(kSrvHeapSize, false);
    g_state.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ensure_buffers_locked(sc)) return false;
    if (FAILED(g_state.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 g_state.frames[0].allocator.Get(), nullptr,
                                                 IID_PPV_ARGS(&g_state.list))))
        return false;
    g_state.list->Close();

    D3D12_COMMAND_QUEUE_DESC upload_desc{};
    upload_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_state.device->CreateCommandQueue(&upload_desc, IID_PPV_ARGS(&g_state.texture_queue)))) return false;
    g_state.texture_queue->SetName(L"NeuralAlias ImGui texture uploads");
    g_texture_queue.store(g_state.texture_queue.Get(), std::memory_order_release);

    DXGI_SWAP_CHAIN_DESC desc{};
    sc->GetDesc(&desc);
    g_state.hwnd = desc.OutputWindow;
    g_pad_hwnd.store(desc.OutputWindow, std::memory_order_release);
    {
        // GetWindowText sends WM_GETTEXT inside this process. The window
        // thread can be waiting for this Present, so never ask it to reply.
        wchar_t wt[MAX_PATH] = {};
        const wchar_t* name = wt;
        if (GetWindowThreadProcessId(g_state.hwnd, nullptr) == GetCurrentThreadId())
            GetWindowTextW(g_state.hwnd, wt, 96);
        if (!wt[0]) {
            const DWORD n = GetModuleFileNameW(nullptr, wt, MAX_PATH);
            if (n == MAX_PATH) wt[0] = 0;
            if (const wchar_t* slash = wcsrchr(wt, L'\\')) name = slash + 1;
            if (wchar_t* dot = wcsrchr(wt, L'.'); dot && dot >= name) *dot = 0;
        }
        // Keep only symbols the title bar can draw.
        char* o = g_game_name;
        for (const wchar_t* c = name; *c && o < g_game_name + sizeof(g_game_name) - 1; ++c)
            if (*c >= 0x20 && *c < 0x7F) *o++ = static_cast<char>(*c);
        *o = 0;
        while (o > g_game_name && o[-1] == ' ') *--o = 0;
    }
    g_state.orig_wndproc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
        g_state.hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&OverlayWndProc)));
    g_small_wndproc_ready.store(g_state.orig_wndproc ? g_state.hwnd : nullptr, std::memory_order_release);
    QueryPerformanceFrequency(&g_state.qpc_freq);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();g_state.imgui_context_created=true;
    if(g_fail_menu_create.exchange(false))return false;
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    // Gameplay Space/Enter must not activate the last mouse-focused switch.
    // Keep controller navigation; text fields still receive keyboard input.
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    // OS cursor ownership belongs to the window thread. In particular the
    // software fallback must not call SetCursor(NULL) from Present and leave
    // that invisible shape behind when the menu stops rendering.
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    na::ui::SetBoldText(na::settings::Get().text_bold.load() != 0);
    na::ui::ApplyStyle();
    na::ui::LoadFonts();
    if(!ImGui_ImplWin32_Init(g_state.hwnd))return false;
    ImGui_ImplDX12_InitInfo info;
    info.Device = g_state.device.Get();
    // Texture uploads only. The actual menu draw stays on the game's queue,
    // ordered after the presenter copy. ImGui completes its upload before
    // returning, so the later draw may safely read the texture on that queue.
    info.CommandQueue = g_state.texture_queue.Get();
    info.NumFramesInFlight = static_cast<int>(g_state.frames.size());
    info.RTVFormat = g_state.format;
    info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    info.SrvDescriptorHeap = g_state.srv_heap.Get();
    info.SrvDescriptorAllocFn = &SrvAlloc;
    info.SrvDescriptorFreeFn = &SrvFree;
    if (!ImGui_ImplDX12_Init(&info)) return false;
    g_state.imgui_draws = 0;
    g_state.imgui_slot_fences.assign(g_state.frames.size(), 0);
    // Compile/create the menu pipelines before this chain can start generating
    // frames. Do not first initialize the renderer during the transition from
    // the presentation worker to an inline Home frame.
    if (!ImGui_ImplDX12_CreateDeviceObjects()) return false;
    attempt.committed=true;
    looking_glass::Warm(); // the Loupe/Split shader programs, compiled ahead on a thread of their own
    g_state.imgui_ready = true;
    g_state.swapchain = sc;
    adopt_chain(sc);
    g_initialized.store(1, std::memory_order_release);
    g_seen_device.store(g_state.device.Get(), std::memory_order_release);
    if (seen_push(SeenKind::Device, g_state.device.Get())) g_device_announced.store(true, std::memory_order_release); // A49: latch on success only
    return true;
}

// ---- Host-owned pages ----
void draw_page_intro(na::menu::Page page)
{
    na::ui::Heading(na::menu::PageName(page));
    ImGui::Dummy({0, na::ui::S(4)});
}

void draw_preferences()
{
    using namespace na::ui;
    na::settings::Settings& st = na::settings::Get();
    BeginGroupBox("prefs");
    static const char* kWeights[] = {"Standard", "Bold"};
    int weight = st.text_bold.load() ? 1 : 0;
    BeginRow("Text weight", "Bold sets all menu text in the heavier face.", DropdownWidth());
    if (Combo("textweight", &weight, kWeights, 2, DropdownWidth())) {
        st.text_bold.store(weight ? 1u : 0u);
        SetBoldText(weight != 0);
        na::settings::Save();
    }
    EndRow();
    RowDivider();
    BeginRow("Window", "Drag the title bar to move the menu; drag its edges or corner to resize it. The size is remembered.",
             ButtonWidth("Reset"));
    if (Button("Reset")) {
        st.win_x.store(0); st.win_y.store(0); st.win_w.store(0); st.win_h.store(0);
        g_window_reset = true;
        na::settings::Save();
    }
    EndRow();
    RowDivider();
    BeginRow("Always-on information", "No floating window or performance badge appears over your game.", S(60));
    ValueText("Off");
    EndRow();
    RowDivider();
    BeginRow("Menu shortcut", "The game keeps running while this menu is open.", S(80));
    ValueText("Home");
    EndRow();
    EndGroupBox();
    ImGui::Dummy(ImVec2(0, S(8)));
    Hint("The menu takes mouse, keyboard and controller input while it is open. The game receives none until you close it.");
}

void draw_details_host_rows()
{
    if (lens_offered()) {
        std::vector<na::glass::DebugItem> rows;
        std::string note;
        add_lens_controls(rows,note);
        for (const auto& row : rows) {
            ImGui::PushID(row.id);
            ImGui::TextUnformatted(row.label.c_str());
            ImGui::SameLine();
            ImGui::BeginDisabled(!row.available);
            if (ImGui::Button(row.button.c_str())) looking_glass_action(row.id);
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        if (!note.empty()) ImGui::TextWrapped("%s",note.c_str());
    }
    using namespace na::ui;
    char buf[160];
    na::gputime::Stats gt = na::gputime::GetStats();
    BeginGroupBox("perf");
    if (g_frame_ms.load() > 0.0f)
        snprintf(buf, sizeof(buf), "Frames shown: %.0f per second (%.1f ms between frames).",
                 g_fps.load(), g_frame_ms.load());
    else
        snprintf(buf, sizeof(buf), "Frames shown: not measured yet.");
    BeginRow("Performance", buf, S(10));
    EndRow();
    if (gt.samples)
        snprintf(buf, sizeof(buf), "DLSS work on the graphics card: %.1f ms per frame (average %.1f ms). This is not input delay.",
                 gt.last_ms, gt.avg_ms);
    else
        snprintf(buf, sizeof(buf), "DLSS work on the graphics card: not measured (no number means no measurement, not zero cost).");
    Hint(buf);
    EndGroupBox();
}

void draw_details_technical()
{
    using namespace na::ui;
    if (!BeginDetails("Technical details")) return;
    char buf[200];
    snprintf(buf, sizeof(buf), "Route: %s", g_route_tag[0] ? g_route_tag : "A");
    Hint(buf);
    snprintf(buf, sizeof(buf), "Overlay frames drawn %llu, presents seen %llu, controller modules hooked %u.",
             static_cast<unsigned long long>(g_frames.load()),
             static_cast<unsigned long long>(g_presents.load()), g_gamepad_hooked.load());
    Hint(buf);
    na::present::Stats pr = na::present::GetStats(); // A62: the screen-output path in plain words
    if (pr.enabled && pr.proxied)
        snprintf(buf, sizeof(buf), "Screen output: NeuralAlias-owned. Shown %.0f/s from %.0f/s rendered (display %.0f Hz); generated shown %llu, runtime vetoes %llu, pacing misses %llu, dropped %llu.",
                 pr.shown_fps, pr.base_fps, pr.display_hz, static_cast<unsigned long long>(pr.generated_shown),
                 static_cast<unsigned long long>(pr.vetoed), static_cast<unsigned long long>(pr.late), static_cast<unsigned long long>(pr.dropped));
    else
        snprintf(buf, sizeof(buf), "Screen output: the game's own (Frame Generation unavailable on this path).");
    Hint(buf);
    Hint("Frame presentation rate and completed GPU work are different measurements; neither is input latency.");
}

void draw_panel(bool just_opened)
{
    if (just_opened) na::fg::preset::RequestUpscalerOverridesRefresh(); // NVIDIA app changes made while playing
    using namespace na::ui;
    using na::menu::Page;
    ImGuiIO& io = ImGui::GetIO();
    na::settings::Settings& st = na::settings::Get();
    SetDisplayHeight(io.DisplaySize.y);
    // A44: movable and resizable window. Default: centred at the base size,
    // never larger than the screen minus a margin. A remembered placement
    // ([overlay] win_*) is used when it still fits; the window is kept on
    // screen and above the minimum size, and the layout reflows from its
    // ACTUAL size every frame (narrow -> navigation on top, text wraps).
    float margin = S(30);
    float max_w = io.DisplaySize.x - 2 * margin, max_h = io.DisplaySize.y - 2 * margin;
    float min_w = MinWindowWidth(), min_h = MinWindowHeight();
    if (min_w > max_w) min_w = max_w;
    if (min_h > max_h) min_h = max_h;
    float w = WindowWidth(), h = WindowHeight();
    if (w > max_w) w = max_w;
    if (h > max_h) h = max_h;
    bool remembered = st.win_w.load() >= static_cast<int32_t>(min_w) && st.win_h.load() >= static_cast<int32_t>(min_h);
    if (remembered) {
        w = static_cast<float>(st.win_w.load());
        h = static_cast<float>(st.win_h.load());
        if (w > max_w) w = max_w;
        if (h > max_h) h = max_h;
    }
    ImVec2 pos((io.DisplaySize.x - w) * 0.5f, (io.DisplaySize.y - h) * 0.5f);
    if (remembered) pos = ImVec2(static_cast<float>(st.win_x.load()), static_cast<float>(st.win_y.load()));
    if (pos.x + w > io.DisplaySize.x - margin) pos.x = io.DisplaySize.x - margin - w;
    if (pos.y + h > io.DisplaySize.y - margin) pos.y = io.DisplaySize.y - margin - h;
    if (pos.x < margin) pos.x = margin;
    if (pos.y < margin) pos.y = margin;
    ImGuiCond placement = (just_opened || g_window_reset) ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
    g_window_reset = false;
    ImGui::SetNextWindowPos(pos, placement);
    ImGui::SetNextWindowSize(ImVec2(w, h), placement);
    ImGui::SetNextWindowSizeConstraints(ImVec2(min_w, min_h), ImVec2(max_w, max_h));
    if (just_opened) ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##neuralalias", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse
                     | (PicturePreview().dismiss_press ? ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize : 0));
    ImGui::PopStyleVar();
    // Actual placement after the user's drag/resize; keep it on screen and remember it.
    w = ImGui::GetWindowWidth();
    h = ImGui::GetWindowHeight();
    {
        ImVec2 p = ImGui::GetWindowPos();
        ImVec2 clamped = p;
        if (clamped.x + w > io.DisplaySize.x) clamped.x = io.DisplaySize.x - w;
        if (clamped.y + h > io.DisplaySize.y) clamped.y = io.DisplaySize.y - h;
        if (clamped.x < 0) clamped.x = 0;
        if (clamped.y < 0) clamped.y = 0;
        if (clamped.x != p.x || clamped.y != p.y) ImGui::SetWindowPos(clamped);
        bool changed = static_cast<int32_t>(clamped.x) != st.win_x.load() || static_cast<int32_t>(clamped.y) != st.win_y.load() ||
                       static_cast<int32_t>(w) != st.win_w.load() || static_cast<int32_t>(h) != st.win_h.load();
        if (changed) {
            st.win_x.store(static_cast<int32_t>(clamped.x));
            st.win_y.store(static_cast<int32_t>(clamped.y));
            st.win_w.store(static_cast<int32_t>(w));
            st.win_h.store(static_cast<int32_t>(h));
            g_window_dirty = true;
        }
        if (g_window_dirty && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) { // save once the drag ends
            na::settings::Save();
            g_window_dirty = false;
        }
    }
    bool close = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    PushBody();
    const float pad_x = S(26);
    const float tab_gap = S(4);
    Page page = na::menu::CurrentPage();
    float tabs_width = -tab_gap;
    for (Page p : na::menu::kPages) tabs_width += NavButtonWidth(na::menu::PageName(p)) + tab_gap;
    const bool compact = tabs_width > w - pad_x*2;
    const float tab_y = S(20) + BrandPx() + S(13);
    const float chrome_h = tab_y + LabelPx() + S(28);
    const ImVec2 origin = ImGui::GetWindowPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin,{origin.x+w,origin.y+chrome_h}, ImGui::GetColorU32(kBgNav),
                        S(kRadiusWindow),ImDrawFlags_RoundCornersTop);
    draw->AddLine({origin.x,origin.y+chrome_h},{origin.x+w,origin.y+chrome_h},ImGui::GetColorU32(kLine));
    ImGui::SetCursorPos({pad_x,S(20)});
    ImGui::BeginChild("##masthead",{w-pad_x*2,BrandPx()+S(4)},ImGuiChildFlags_None,
                       ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse|ImGuiWindowFlags_NoBackground);
    if (TitleBar(g_game_name)) close = true;
    ImGui::EndChild();
    ImGui::SetCursorPos({pad_x,tab_y});
    if (compact) {
        PushLabel();
        ImGui::SetNextItemWidth((std::min)(w-pad_x*2,S(280)));
        if (ImGui::BeginCombo("##pages",na::menu::PageName(page))) {
            for (Page p : na::menu::kPages) {
                if (ImGui::Selectable(na::menu::PageName(p),page==p)) page=p;
            }
            ImGui::EndCombo();
        }
        PopFont();
    } else {
        for (int i=0; i<na::menu::kPageCount; ++i) {
            const Page p=na::menu::kPages[i];
            if (i) ImGui::SameLine(0,tab_gap);
            const char* label=na::menu::PageName(p);
            if (NavButton(label,p==page,NavButtonWidth(label))) page=p;
        }
    }
    na::menu::SetCurrentPage(page);
    const float foot_h = HelpPx() + S(23);
    ImGui::SetCursorPos({0,chrome_h});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(pad_x,S(15)));
    ImGui::BeginChild("##content",{w,(std::max)(S(36),h-chrome_h-foot_h)},ImGuiChildFlags_AlwaysUseWindowPadding);
    // Also expose the fix if the glass menu could not start.
    if (g_lens.stage == LensStage::Idle && na::j2::Configured()) {
        const auto& guide = na::glass::MsaaGuide();
        if (guide.Visible(GetTickCount64())) {
            ImGui::TextWrapped("%s. %s", guide.Title().c_str(), guide.Help());
            if (guide.Offer()) {
                const bool failed = guide.stage == na::overlay::msaa::Stage::Restored;
                if (failed) ImGui::TextWrapped("To report this issue, choose Report a Bug in the NeuralAlias app.");
                if (ImGui::Button(failed ? "Try again##msaa" : "Override MSAA")) na::glass::ChooseMsaa(true);
                ImGui::SameLine();
            }
            if (ImGui::Button("Dismiss##msaa")) na::glass::DismissMsaa();
        }
        if (na::settings::Get().MsaaRequested() && ImGui::Button("Turn off MSAA Override")) na::glass::ChooseMsaa(false);
    }
    static const uint64_t careful_since = GetTickCount64(); // said for a while, and not once NeuralAlias is on
    if (na::settings::SafeStart() && !na::settings::Get().enabled.load() && GetTickCount64() - careful_since < 15000) {
        na::ui::StatusLine(2,"The last session didn't end normally, so NeuralAlias started off. Your settings are saved; turn features back on when ready. What happened was saved: Report a Bug in the NeuralAlias app sends it.");
        const auto profile=na::fg::preset::GetStatus();
        if(profile.available && profile.result!=0)na::ui::StatusLine(2,"The driver preset could not be restored. Check Frame Generation details.");
    }
    if (g_lens.stage == LensStage::Before || g_lens.stage == LensStage::After) {
        draw_details_host_rows();
    } else if (g_controls) {
        g_controls(); // legacy full-body panel
    } else {
        draw_page_intro(page);
        switch (page) {
        case Page::Picture:
            if (na::menu::PageHasContent(Page::Picture))
                na::menu::DrawPage(Page::Picture, true);
            else
                Hint("This game's picture data still needs to be checked. Picture controls are unavailable.");
            break;
        case Page::Enhancements:
            na::menu::DrawPage(Page::Enhancements, true);
            ImGui::Dummy(ImVec2(0, S(8)));

            break;
        case Page::Experimental:
            na::menu::DrawPage(Page::Experimental, true);
            break;
        case Page::Preferences:
            draw_preferences();
            na::menu::DrawPage(Page::Preferences, true);
            break;
        default:
            draw_details_host_rows();
            ImGui::Dummy(ImVec2(0, S(4)));
            na::menu::DrawPage(Page::Details, true);
            draw_details_technical();
            break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::SetCursorPos({0,h-foot_h});
    ImGui::Separator();
    ImGui::SetCursorPos({pad_x,h-foot_h+S(8)});
    PushHelp();
    ImGui::TextColored(kTextDim,"Home  /  Close menu");
    const float left_end = ImGui::GetItemRectMax().x;
    const uint32_t save = na::settings::LastSaveResult();
    const char* right = save==2 ? "Could not save settings" : save==1 ? "Settings saved" : save==3 ? "Saving settings..." : "";
    const float right_x = w-pad_x-ImGui::CalcTextSize(right).x;
    if (*right && origin.x+right_x>left_end+S(8)) {
        ImGui::SameLine(right_x);
        ImGui::TextColored(save==2 ? kWarn : kTextDim,"%s",right);
    }
    PopFont();
    PopFont();
    ImGui::End();
    if (close) {g_open.store(false, std::memory_order_release);request_cursor_sync(g_state.hwnd);}
}

// ---- Glass Home menu (overlay/glass): the hidden-switch alternative to draw_panel ----
bool GlassSrvAlloc(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
{
    SrvAlloc(nullptr, cpu, gpu);
    return cpu->ptr != 0;
}
void GlassSrvFree(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
    if (g_state.srv_heap) SrvFree(nullptr, cpu, gpu);
}
void glass_log(const char* text) { na::eventlog::Emit("glass_menu", "%s", text); }
void glass_close()
{
    g_open.store(false, std::memory_order_release);
    request_cursor_sync(g_state.hwnd);
    na::eventlog::Emit("menu_home", "open=0 by=glass_menu");
}

// Only when no menu draw is in flight (the callers already hold that proof).
void glass_stop_locked()
{
    na::glass::Stop();
    g_state.glass_format = DXGI_FORMAT_UNKNOWN;
    g_state.glass_slots = 0;
}

// Does the glass menu draw this frame? Starts it on first use and follows a new screen format or
// slot count. A failure is logged once with its reason and Home opens the earlier menu instead.
bool glass_ready_locked(bool& skip_frame)
{
    skip_frame = false;
    if (!g_glass_wanted.load(std::memory_order_relaxed)) return false;
    if (g_state.glass_failed) {
        if (!g_state.glass_door.MayRun(GetTickCount64(), na::door::Ask({static_cast<uint64_t>(g_state.format), g_state.frames.size()}))) return false;
        g_state.glass_failed = false;
    }
    if (!na::glass::Applies()) return false;
    if (!na::glass::Started()) {
        na::glass::MenuHost host{};
        host.device = g_state.device.Get();
        host.upload_queue = g_state.texture_queue.Get();
        host.format = g_state.format;
        host.slots = static_cast<uint32_t>(g_state.frames.size());
        host.alloc_srv = &GlassSrvAlloc;
        host.free_srv = &GlassSrvFree;
        host.log = &glass_log;
        char why[300]{};
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        if (!na::glass::Start(host, why, sizeof why)) {
            g_state.glass_failed = true;
            g_state.glass_door.Fail(GetTickCount64(), na::door::Ask({static_cast<uint64_t>(g_state.format), g_state.frames.size()}));
            na::eventlog::Emit("glass_menu", "started=0 why=\"%s\" result=\"Home opens the earlier menu\"", why);
            return false;
        }
        QueryPerformanceCounter(&t1);
        g_state.glass_format = g_state.format;
        g_state.glass_slots = g_state.frames.size();
        na::eventlog::Emit("glass_menu", "started=1 start_ms=%.1f format=%u slots=%zu",
                       g_state.qpc_freq.QuadPart ? 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(g_state.qpc_freq.QuadPart) : 0.0,
                       unsigned(g_state.format), g_state.frames.size());
    }
    if (g_state.glass_format != g_state.format || g_state.glass_slots != g_state.frames.size()) {
        if (!menu_draws_complete()) { skip_frame = true; return true; } // retry next frame; never wait in Present
        if (!na::glass::Reconfigure(g_state.format, static_cast<uint32_t>(g_state.frames.size()))) {
            g_state.glass_failed = true;
            g_state.glass_door.Fail(GetTickCount64(), na::door::Ask({static_cast<uint64_t>(g_state.format), g_state.frames.size()}));
            na::eventlog::Emit("glass_menu", "started=0 why=\"it could not follow the new screen format\" result=\"Home opens the earlier menu\"");
            return false;
        }
        g_state.glass_format = g_state.format;
        g_state.glass_slots = g_state.frames.size();
    }
    return true;
}

// Render thread: the same recorded input apply_input gives the earlier menu, for the glass menu.
na::glass::MenuInput glass_input(bool just_opened)
{
    na::glass::MenuInput in{};
    in.just_opened = just_opened;
    XINPUT_GAMEPAD fresh_pad = input::FromReader(na::pad::Read()); // every controller (core/gamepad)
    std::lock_guard<std::mutex> lock(g_in.m);
    GetClientRect(g_state.hwnd, &g_in.client);
    if (just_opened) {
        g_in.wheel = 0;
        g_in.keys.clear();
    }
    POINT cp{};
    if (real_get_cursor_pos(&cp) && ScreenToClient(g_state.hwnd, &cp)) {
        const float w = static_cast<float>(g_in.client.right - g_in.client.left);
        const float h = static_cast<float>(g_in.client.bottom - g_in.client.top);
        g_in.mouse_x = (std::max)(0.0f, static_cast<float>(cp.x));
        g_in.mouse_y = (std::max)(0.0f, static_cast<float>(cp.y));
        if (w > 0 && g_in.mouse_x > w - 1) g_in.mouse_x = w - 1;
        if (h > 0 && g_in.mouse_y > h - 1) g_in.mouse_y = h - 1;
        g_in.have_mouse = true;
    }
    in.have_mouse = g_in.have_mouse;
    in.mouse_x = g_in.mouse_x;
    in.mouse_y = g_in.mouse_y;
    if (g_in.have_mouse) {
        g_mouse_x.store(g_in.mouse_x);
        g_mouse_y.store(g_in.mouse_y);
    }
    const int vks[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
    const bool in_front = game_in_front();
    for (int b = 0; b < 3; ++b) {
        const bool down = in_front && (real_get_async_key_state(vks[b]) & 0x8000) != 0;
        in.buttons[b] = g_in.mouse_handover[b].Update(down, just_opened);
    }
    in.wheel = g_in.wheel;
    g_in.wheel = 0.0f;
    for (const InputState::Key& k : g_in.keys)
        if (k.vk == VK_ESCAPE && k.down) in.escape = true;
    g_in.keys.clear();
    if (!g_in.pad_handover.Update(input::Navigating(fresh_pad), just_opened)) fresh_pad = {};
    const XINPUT_GAMEPAD& g = fresh_pad;
    const SHORT dead = XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE * 2; // a clear push, not a resting stick
    if ((g.wButtons & XINPUT_GAMEPAD_DPAD_UP) || g.sThumbLY > dead) in.pad |= na::glass::kPadUp;
    if ((g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) || g.sThumbLY < -dead) in.pad |= na::glass::kPadDown;
    if ((g.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) || g.sThumbLX < -dead) in.pad |= na::glass::kPadLeft;
    if ((g.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) || g.sThumbLX > dead) in.pad |= na::glass::kPadRight;
    if (g.wButtons & XINPUT_GAMEPAD_A) in.pad |= na::glass::kPadAccept;
    if (g.wButtons & XINPUT_GAMEPAD_B) in.pad |= na::glass::kPadBack;
    if (g.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) in.pad |= na::glass::kPadPrevious;
    if (g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) in.pad |= na::glass::kPadNext;
    return in;
}

// Input, clicks and layout for one glass menu frame. False: nothing to draw this frame.
// How the screen reads the picture the menu is drawn onto (SDR, HDR10 or scRGB).
na::color::Encoding glass_screen_locked(DXGI_FORMAT target)
{
    return na::color::Classify(target, static_cast<DXGI_COLOR_SPACE_TYPE>(g_color_space.load(std::memory_order_acquire)));
}

bool glass_frame_locked(bool just_opened, bool frost, bool passive)
{
    if (passive) {
        RECT client{};
        if (!GetClientRect(g_state.hwnd, &client)) return false;
        const float w = static_cast<float>(client.right), h = static_cast<float>(client.bottom);
        if (w < 1 || h < 1) return false;
        bool controller = false;
        na::pad::Read(&controller);
        static na::glass::Snapshot hint;
        na::glass::FillMsaaNotice(hint, true, controller);
        if (hint.msaa_title.empty()) return false;
        const float scale = na::glass::FitScale((na::ui::Cfg().scale / 1.25f) * (std::min)(h, 1440.0f) / 1080.0f, w);
        na::glass::Update({}, hint, {}, w, h, scale);
        return true;
    }
    na::glass::MenuInput in = glass_input(just_opened);
    in.frost = frost;
    {
        // The hardware cursor is the menu's pointer; if the game hid it again the menu draws its own,
        // and a pointer the game locked to one spot is freed so it can reach the menu (as draw_panel's path).
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        in.draw_pointer = !(GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0);
        RECT clip{};
        if (GetClipCursor(&clip) && (clip.right - clip.left) < 8 && (clip.bottom - clip.top) < 8)
            ClipCursor(nullptr);
    }
    const float w = static_cast<float>(g_in.client.right - g_in.client.left);
    const float h = static_cast<float>(g_in.client.bottom - g_in.client.top);
    if (w < 1 || h < 1) {
        g_menu_skips.empty.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Designed on a 1080-line screen at the default menu scale; follows [overlay] scale and the
    // screen like the earlier menu (same size on screen up to 1440 lines, no larger above).
    const float scale = na::glass::FitScale((na::ui::Cfg().scale / 1.25f) * (std::min)(h, 1440.0f) / 1080.0f, w);
    static na::glass::Snapshot snapshot; // reused: its strings and list keep their storage
    na::glass::FillSnapshot(snapshot, g_game_name, g_lens.stage != LensStage::Idle);
    // The HDR brightness reference also places the menu's own white, so it is live on any HDR picture.
    if (na::color::IsHdr(glass_screen_locked(g_state.format))) snapshot.nr_hdr = true;
    {
        na::eventlog::ScopedSource source("panel"); // settings changed by the menu are the user's
        snapshot.loupe_available = lens_offered();
        snapshot.loupe_open = g_lens.stage != LensStage::Idle;
        snapshot.loupe_split = snapshot.loupe_open && g_lens.view.mode == looking_glass::Mode::Split;
        snapshot.loupe_ready = g_lens.stage == LensStage::Review;
        snapshot.loupe_saving = g_lens.save && g_lens.save->load() == 1;
        snapshot.loupe_note = lens_note();
        const bool capturing = snapshot.loupe_open && !snapshot.loupe_ready;
        auto actions = capturing ? na::glass::Actions{} : na::glass::HostActions(&glass_close);
        actions.close = &glass_close;
        if (capturing) snapshot.enabled = !g_lens.originally_paused;
        actions.loupe = [](int action) { looking_glass_action(kLoupeToggle + action); };
        {
            const na::stall::Step step("menu: its clicks and layout");
            na::glass::Update(in, snapshot, actions, w, h, scale);
        }
        if (g_lens.stage == LensStage::Review) {
            const bool outside = !na::glass::PointerOverDock();
            const bool loupe = g_lens.view.mode == looking_glass::Mode::Loupe; // the split view has no spot to pick
            if (loupe && outside && in.have_mouse && in.buttons[0] && !g_lens.left_down) {
                g_lens.view.x = std::clamp(in.mouse_x / w, 0.f, 1.f);
                g_lens.view.y = std::clamp(in.mouse_y / h, 0.f, 1.f);
            }
            if (loupe && outside) g_lens.view.zoom = std::clamp(g_lens.view.zoom + in.wheel, 2.f, 8.f);
            g_lens.left_down = in.buttons[0];
        }
        na::settings::WatchChanges();
    }
    return true;
}

// What the glass menu costs, in the log: at the first frame after opening
// has settled and then every few seconds while it stays open.
void glass_note_cost()
{
    const na::glass::MenuStats st = na::glass::Stats();
    if (st.frames != 120 && st.frames % 600 != 0) return;
    na::eventlog::Emit("glass_menu", "cost frames=%llu layout_ms{last=%.3f avg=%.3f max=%.3f} record_ms{last=%.3f avg=%.3f max=%.3f} draws=%u triangles=%u frame_bytes=%u textures=%u waiting=%u uploads=%llu failures=%llu frost=%d frost_picture=%ux%u frost_why=\"%s\" colours_follow_game=%d game_hue=%.0f hue_strength=%.3f behind_bar{mean=%.3f spread=%.3f} screen=%s menu_white_nits=%.0f",
                   static_cast<unsigned long long>(st.frames), st.update_ms, st.update_ms_avg, st.update_ms_max,
                   st.record_ms, st.record_ms_avg, st.record_ms_max, st.draws, st.triangles, st.upload_bytes, st.textures, st.waiting,
                   static_cast<unsigned long long>(st.texture_uploads), static_cast<unsigned long long>(st.failures),
                   st.frost ? 1 : 0, st.frost_w, st.frost_h, st.frost_why ? st.frost_why : "", st.tint ? 1 : 0, st.game_hue, st.hue_strength, st.bar_mean, st.bar_spread,
                   st.screen == 2 ? "hdr_scrgb" : st.screen == 1 ? "hdr10" : "sdr", st.screen_white);
}

// The earlier menu's frame: input, the panel, and its font images made safe to draw. False: no draw this frame.
bool imgui_frame_locked(bool just_opened, ID3D12Resource* back_buffer, ImDrawData*& draw, bool passive)
{
    if (!passive) apply_input(just_opened);
    if (just_opened) menu_note("menu_open: input applied\r\n");
    // A42: the hardware cursor is the menu cursor. A43 safety nets, checked
    // every frame: if the game re-hid it, draw ImGui's software cursor at the
    // same position instead; if the game re-clipped it to a point (mouse-look
    // lock), unclip again so it can reach the menu.
    if (!passive) {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        bool showing = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
        ImGui::GetIO().MouseDrawCursor = !showing;
        RECT clip{};
        if (GetClipCursor(&clip) && (clip.right - clip.left) < 8 && (clip.bottom - clip.top) < 8)
            ClipCursor(nullptr);
    }
    ImGui_ImplDX12_NewFrame();
    if (!passive) ImGui_ImplWin32_NewFrame();
    else {
        auto& io = ImGui::GetIO();
        io.MouseDrawCursor = false;
        const auto size = back_buffer->GetDesc();
        io.DisplaySize = ImVec2(static_cast<float>(size.Width), static_cast<float>(size.Height));
    }
    ImGui::NewFrame();
    if (passive) {
        const auto& guide = na::glass::MsaaGuide();
        bool controller = false;
        na::pad::Read(&controller);
        const auto size = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(size.x * 0.5f, size.y * 0.94f), ImGuiCond_Always, ImVec2(0.5f, 1));
        ImGui::Begin("##msaa-hint", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PushTextWrapPos(size.x * 0.8f);
        ImGui::TextUnformatted(guide.Title().c_str());
        ImGui::TextUnformatted(guide.Hint(controller));
        ImGui::PopTextWrapPos();
        ImGui::End();
    } else {
        na::eventlog::ScopedSource source("panel"); // settings changed while the panel draws are the user's
        auto& preview = na::ui::PicturePreview();
        preview.BeginFrame(just_opened || na::menu::CurrentPage() != na::menu::Page::Picture);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * preview.opacity);
        ImGui::BeginDisabled(preview.dismiss_press);
        draw_panel(just_opened);
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        na::settings::WatchChanges();
    }
    ImGui::Render();
    if (just_opened) menu_note("menu_open: draw data built\r\n");

    draw = ImGui::GetDrawData();
    if (draw->DisplaySize.x <= 0 || draw->DisplaySize.y <= 0) {
        g_menu_skips.empty.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // ImGui's Win32 coordinates follow the client, while this texture can be
    // larger (borderless scaling, a presenter, or a resized game window).
    // Scale BOTH the viewport and scissors through the backend's supported
    // framebuffer transform; keep layout and mouse coordinates in client units.
    const auto menu_target = back_buffer->GetDesc();
    draw->FramebufferScale = ImVec2(float(menu_target.Width) / draw->DisplaySize.x,
                                   float(menu_target.Height) / draw->DisplaySize.y);
    // New glyphs, a new text size or a regrown font image must never cost the
    // menu a frame (the tester 2026-11-20: the whole menu flickered on page switches,
    // slider drags and switches). The private upload queue still never writes
    // an image an unfinished menu draw may sample: while such draws exist the
    // keeper moves the request to a fresh image and releases the old one by
    // fence (menu_textures.hpp). Completion is checked, never waited for.
    if (draw->Textures) {
        std::vector<na::overlay::MenuDrawInFlight> in_flight;
        bool unreadable = false;
        for (const FrameCtx& slot : g_state.frames) {
            if (slot.Complete()) continue;
            if (slot.signal_failed || !slot.completion) unreadable = true;
            else in_flight.push_back({slot.completion, slot.fence_value});
        }
        g_menu_textures.Collect(in_flight.empty() && !unreadable);
        const uint64_t copies_before = g_menu_textures.GetStats().fresh_copies.load(std::memory_order_relaxed);
        const uint64_t detached_before = g_menu_textures.GetStats().detached.load(std::memory_order_relaxed);
        if (!g_menu_textures.Prepare(draw->Textures, in_flight, unreadable)) {
            const uint64_t skips = g_menu_skips.atlas.fetch_add(1, std::memory_order_relaxed);
            if (skips % 64 == 0) // the first, then every 64th: the reason without flooding the log
                na::eventlog::Emit("menu_texture", "action=skip_draw why=\"%s\" in_flight=%zu detached=%zu skips=%llu",
                               unreadable ? "an earlier menu draw's completion cannot be read" : "too many font images still in use by earlier draws",
                               in_flight.size(), g_menu_textures.Pending(), static_cast<unsigned long long>(skips + 1));
            return false;
        }
        const uint64_t copies = g_menu_textures.GetStats().fresh_copies.load(std::memory_order_relaxed) - copies_before;
        const uint64_t detached = g_menu_textures.GetStats().detached.load(std::memory_order_relaxed) - detached_before;
        if (detached)
            na::eventlog::Emit("menu_texture", "action=fresh_image fresh_copies=%llu retired=%llu in_flight=%zu waiting=%zu why=\"new menu text while earlier menu draws were on the GPU; the menu is drawn this frame\"",
                               static_cast<unsigned long long>(copies), static_cast<unsigned long long>(detached - copies),
                               in_flight.size(), g_menu_textures.Pending());
    }
    return true;
}

void save_lens_photo(const std::shared_ptr<looking_glass::Export>& photo, ComPtr<ID3D12Fence> fence, UINT64 value)
{
    auto result = std::make_shared<std::atomic<int>>(1);
    g_lens.save = result;
    if (!na::background::Submit([photo,fence,value,result] {
        // Publish failure on every early exit, including exceptions in the file writer.
        struct Outcome {
            std::atomic<int>& result;
            bool saved = false;
            ~Outcome() { result.store(saved ? 2 : 3); }
        } outcome{*result};
        const auto done = [&] {
            const auto completed = fence->GetCompletedValue();
            return completed != UINT64_MAX && completed >= value;
        };
        if (!done()) {
            HANDLE event = CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if (!event) return;
            if (SUCCEEDED(fence->SetEventOnCompletion(value,event))) WaitForSingleObject(event,15000);
            CloseHandle(event);
            if (!done()) return;
        }
        const auto path = looking_glass::SaveInPictures(*photo);
        if (!path.empty()) {
            outcome.saved = true;
            na::eventlog::Emit("looking_glass","saved=\"%ls\"",path.c_str());
        }
    })) result->store(3);
}

// A short message while the menu is closed (screen_notice.hpp), laid out in place of the menu: no input, no pointer,
// no frosted backdrop. False: nothing to draw this frame.
bool glass_notice_locked(const na::notice::Shown& notice)
{
    RECT client{};
    if (!g_state.hwnd || !GetClientRect(g_state.hwnd, &client)) return false;
    const float w = static_cast<float>(client.right - client.left);
    const float h = static_cast<float>(client.bottom - client.top);
    if (w < 1 || h < 1) return false;
    const float scale = na::glass::FitScale((na::ui::Cfg().scale / 1.25f) * (std::min)(h, 1440.0f) / 1080.0f, w);
    return na::glass::UpdateNotice(notice.text.c_str(), notice.alpha, w, h, scale);
}

void render_locked(IDXGISwapChain* sc, ID3D12CommandQueue* queue, bool just_opened, bool passive, ID3D12Resource* frame = nullptr,
                   na::referee::gpu::Presentation receipt = {}, const na::notice::Shown* notice = nullptr)
{
    if (just_opened) menu_note("menu_open: render entry\r\n");
    g_render_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    // Only the overlay's own input reads (apply_input, the ImGui Win32 backend)
    // pass the input lock; the game's reads on this same thread do not.
    struct OverlayInputScope {
        bool prev = t_overlay_input;
        OverlayInputScope() { t_overlay_input = true; }
        ~OverlayInputScope() { t_overlay_input = prev; }
    } overlay_input_scope;
    UINT idx = frame ? 0 : real_index(sc);
    if (!frame && idx >= g_state.backbuffer_count) {
        g_menu_skips.buffer.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_state.imgui_slot_fences.empty()) {
        g_menu_skips.not_ready.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    bool glass_skip = false;
    const bool glass = glass_ready_locked(glass_skip);
    static na::eventlog::Edge drawn_menu;
    const int64_t menu_kind = glass ? 0 : g_state.glass_failed ? 1 : !g_glass_wanted.load() ? 2 : 3;
    if (!glass_skip && !notice && !passive && drawn_menu.Changed(menu_kind))
        na::eventlog::Emit("menu", "drawn=%s why=\"%s\"", glass ? "glass" : "earlier",
                           menu_kind == 1 ? "the glass menu could not start" : menu_kind == 2 ? "glass is switched off"
                           : menu_kind == 3 ? "DLAA is not set up for this game" : "");
    if (notice && !glass) return; // the message is drawn by the glass menu only (the earlier menu has no closed form)
    if (glass_skip || (glass != g_state.last_draw_glass && !menu_draws_complete())) {
        g_menu_skips.busy.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto draw_index = glass ? g_state.glass_draws : g_state.imgui_draws;
    const size_t imgui_slot = draw_index % g_state.imgui_slot_fences.size();
    FrameCtx& f = g_state.frames[imgui_slot];
    // Never wait for game-queue work from inside its Present callback. A
    // driver/engine may release that work only after the callback returns.
    // If this allocator is still in use, skip this overlay draw and retry.
    if (!f.Complete()) {
        g_menu_skips.busy.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    f.photo_pair.reset();
    f.photo_export.reset();
    na::on12::Borrowed borrowed; // returned to 11on12 when this function ends (after our submit)
    ComPtr<ID3D12Resource> back_buffer; // A71: this frame only
    if (frame) {
        back_buffer = frame;
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = g_state.format;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_state.device->CreateRenderTargetView(frame, &rtv, f.rtv);
    } else if (!acquire_back_buffer_locked(sc, idx, f.rtv, back_buffer, queue, &borrowed)) {
        g_menu_skips.buffer.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // Frosted glass and colours that follow the game need the game's picture: the render target
    // itself, or, when the menu is drawn on its own sheet (native DX11), the copy handed over with it.
    na::glass::MenuBackdrop picture{};
    if (glass && !passive && g_glass_frost.load(std::memory_order_relaxed)) {
        if (!borrowed.clear) {
            picture.source = back_buffer.Get();
            picture.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        } else if (borrowed.backdrop) {
            picture.source = borrowed.backdrop;
            picture.state = D3D12_RESOURCE_STATE_COMMON;
        }
        picture.target_rtv = f.rtv;
    }
    const auto size = back_buffer->GetDesc();
    const auto encoding = glass_screen_locked(g_state.format);
    if (g_lens.chain && g_lens.chain != sc) {
        lens_failed("The display changed. Select Loupe to compare again.");
    } else if (g_lens.pair && !looking_glass::Matches(*g_lens.pair,queue,UINT(size.Width),size.Height,g_state.format,encoding)) {
        lens_failed("The picture size or format changed. Select Loupe to compare again.");
    }
    // Decide before handling this frame's button clicks: the button-start frame was rendered earlier.
    const LensStage started = g_lens.stage;
    bool pin = false;
    if (started == LensStage::Before || started == LensStage::After) {
        const bool native11 = receipt.native11;
        const uint64_t tick = GetTickCount64(), waited = tick - g_lens.began;
        const uint32_t level = lens_level();
        bool eligible = false;
        if (started == LensStage::After) {
            looking_glass::gate::After after;
            after.small_level = lens_small_level();
            after.scaled = na::present::Scaling();
            after.upscaled = g_lens.upscaled;
            after.submitted = receipt.submitted;
            after.asked = level;
            after.shown = na::settings::Get().j2_level_shown.load(std::memory_order_relaxed);
            after.waited_ms = waited;
            eligible = receipt.swapchain == sc && looking_glass::gate::LevelOnScreen(after);
        } else {
            looking_glass::gate::Before before;
            before.this_chain = receipt.swapchain == sc;
            before.new_frame = receipt.ordinal && receipt.ordinal != g_lens.last_frame;
            before.submitted = receipt.submitted;
            before.jittered = receipt.jittered;
            before.full_size = looking_glass::gate::FullSize(na::present::Scaling(), na::native_present::ctl::Get().ours);
            if (native11) {
                before.scene = receipt.scene; // not eligible: that asks whether DLAA should have run, and it never should here
                before.older_recording = receipt.stale_recording;
                before.small_draws = na::native11::WorldRoute().small_draws != 0;
                before.coarse = na::native11::GetCoarseShadingStats().rate != 0;
            } else {
                using Scene = na::observe::ComparisonScene;
                const auto scene = na::observe::TakeComparisonScene(queue);
                const auto mip = na::observe::GetMipLiveStats();
                before.scene = scene != Scene::NoScene && scene != Scene::NoRecording;
                before.busy = scene == Scene::Busy;
                before.older_recording = scene == Scene::NotNative;
                before.samplers_kept = !na::observe::ComparisonSamplerBaselineAvailable();
                before.samplers_changing = mip.enabled && (mip.preparing || mip.live_bias != 0 || mip.live_aniso);
                before.coarse = na::observe::GetCoarseShadingStats().rate != 0;
            }
            const char* missing = looking_glass::gate::Missing(before);
            eligible = !missing;
            if (missing != g_lens.missing) { // the texts are constants: one address each
                if (g_lens.missing_lines++ < 40) na::eventlog::Emit("looking_glass", "before api=%s frame=%llu waited_ms=%llu %s%s", native11 ? "dx11" : "dx12",
                                   static_cast<unsigned long long>(receipt.ordinal), static_cast<unsigned long long>(waited),
                                   missing ? "not yet: " : "clean frame", missing ? missing : "");
                g_lens.missing = missing;
            }
        }
        if (!receipt.ordinal || receipt.ordinal == g_lens.last_frame) eligible = false;
        if (receipt.ordinal != g_lens.last_frame + 1) g_lens.settled = 0;
        g_lens.last_frame = receipt.ordinal;
        g_lens.settled = eligible ? g_lens.settled + 1 : 0;
        if (g_lens.settled == 1) g_lens.clean_since = tick;
        pin = looking_glass::gate::Settled(g_lens.settled, started == LensStage::Before ? looking_glass::gate::kBeforeFrames : looking_glass::gate::AfterFrames(level, waited),
                                           g_lens.resized, tick - g_lens.clean_since);
    }
    ImDrawData* draw = nullptr;
    if (notice) {
        if (!glass_notice_locked(*notice)) return;
    } else if (glass) {
        if (!glass_frame_locked(just_opened, picture.source != nullptr, passive)) return;
    } else if (!imgui_frame_locked(just_opened, back_buffer.Get(), draw, passive)) return;
    if (g_lens.stage == LensStage::Before && !g_lens.chain) g_lens.chain = sc;
    const bool reviewing = g_lens.stage == LensStage::Review && g_lens.pair && g_lens.pair->after;
    if (reviewing && !glass) {
        const auto& io = ImGui::GetIO();
        if (!ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) && !io.WantCaptureMouse && io.DisplaySize.x > 0 && io.DisplaySize.y > 0) {
            if (ImGui::IsMouseClicked(0)) {
                g_lens.view.x = std::clamp(io.MousePos.x/io.DisplaySize.x,0.f,1.f);
                g_lens.view.y = std::clamp(io.MousePos.y/io.DisplaySize.y,0.f,1.f);
            }
            g_lens.view.zoom = std::clamp(g_lens.view.zoom + io.MouseWheel,2.f,8.f);
        }
    }
    if (FAILED(f.allocator->Reset()) || FAILED(g_state.list->Reset(f.allocator.Get(), nullptr))) {
        g_menu_skips.command.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = back_buffer.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_state.list->ResourceBarrier(1, &b);
    g_state.list->OMSetRenderTargets(1, &f.rtv, FALSE, nullptr);
    if (borrowed.clear) { // 11on12 canvas: the menu goes over transparent, then D3D11 blends it on
        const float transparent[4] = {};
        g_state.list->ClearRenderTargetView(f.rtv, transparent, 0, nullptr);
    }
    ID3D12DescriptorHeap* heaps[] = {g_state.srv_heap.Get()};
    g_state.list->SetDescriptorHeaps(1, heaps);
    std::shared_ptr<looking_glass::Pair> pinned;
    if (pin && started == g_lens.stage) {
        auto* source = borrowed.clear ? borrowed.backdrop : back_buffer.Get();
        if (source) pinned = looking_glass::Pin(g_state.list.Get(),queue,source,
            borrowed.clear ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_RENDER_TARGET,
            g_state.format,encoding,started == LensStage::After ? g_lens.pair : nullptr);
        if (!pinned) lens_failed("The game picture could not be captured. Select Loupe to retry.");
        f.photo_pair = pinned;
    }
    if (reviewing) {
        f.photo_pair = g_lens.pair;
        {   // The NeuralAlias border, the split line and the spot marker take the menu's colour: the game's
            // leading hue while the glass menu's colours follow the game, the menu's own accent otherwise.
            const na::glass::MenuStats menu = na::glass::Stats();
            float accent[3] = {.718f, .812f, .592f};
            if (glass && menu.tint) {
                const float hue = menu.game_hue / 60.f, low = .42f; // full value, a little over half saturation
                for (int i = 0; i < 3; ++i) {
                    const float k = std::fmod(5.f - 2.f * i + hue, 6.f); // red, green, blue
                    accent[i] = 1.f - (1.f - low) * std::clamp((std::min)(k, 4.f - k), 0.f, 1.f);
                }
            }
            std::copy(accent, accent + 3, g_lens.view.accent);
        }
        looking_glass::Draw(g_state.list.Get(), *f.photo_pair, g_lens.view);
        g_state.list->SetDescriptorHeaps(1, heaps);
        // The dock samples the two-lens composition, including when DX11 uses a separate menu canvas.
        if (picture.source) {
            picture.source = back_buffer.Get();
            picture.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
    }
    bool dock_drawn = true;
    if (glass) {
        const na::diag::crumbs::Scope crumb(g_state.list.Get(), "NeuralAlias glass menu");
        bool earlier_complete = true; // every other slot's draw has finished (this slot's has: checked above)
        for (const FrameCtx& slot : g_state.frames) if (&slot != &f && !slot.Complete()) earlier_complete = false;
        const auto target = back_buffer->GetDesc();
        // The menu's white follows the HDR brightness reference, up to 400 nits: a reference turned far up
        // for another purpose must not make the menu glare.
        na::glass::SetScreen(static_cast<uint32_t>(glass_screen_locked(g_state.format)), (std::min)(400.0f, static_cast<float>(na::settings::Get().nr_paper_white.load())));
        dock_drawn = na::glass::Draw(g_state.list.Get(), static_cast<uint32_t>(imgui_slot), static_cast<uint32_t>(target.Width), target.Height, earlier_complete, &picture);
        if (dock_drawn && !notice) {
            g_glass_frames.fetch_add(1, std::memory_order_relaxed);
            glass_note_cost();
        }
        ++g_state.glass_draws; // this slot's frame data is now tied to this submission
        g_state.last_draw_glass = true;
    } else {
        const na::diag::crumbs::Scope crumb(g_state.list.Get(), "NeuralAlias overlay menu");
        ImGui_ImplDX12_RenderDrawData(draw, g_state.list.Get());
        ++g_state.imgui_draws; // backend advances once per RenderDrawData, even if submission fails
        g_state.last_draw_glass = false;
    }
    const bool save_photo = reviewing && g_lens.snapshot && dock_drawn;
    if (save_photo) {
        g_lens.snapshot = false;
        f.photo_export = looking_glass::RecordExport(g_state.list.Get(), *f.photo_pair, back_buffer.Get());
        if (!f.photo_export) { g_lens.save.reset(); g_lens.note = "Snapshot memory unavailable. Select Snapshot to retry."; }
    }
    if (just_opened) menu_note("menu_open: GPU draw recorded\r\n");
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g_state.list->ResourceBarrier(1, &b);
    if (FAILED(g_state.list->Close())) {
        g_menu_skips.command.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ID3D12CommandList* lists[] = {g_state.list.Get()};
    {
        const na::stall::Step step("menu: Windows and the driver taking its work");
        g_orig_execute(queue, 1, lists);
    }
    f.fence_value = g_state.fence_next++;
    g_state.imgui_slot_fences[imgui_slot] = f.fence_value;
    f.signal_failed = FAILED(queue->Signal(f.completion.Get(), f.fence_value));
    g_menu_draw_marker.store(f.fence_value);
    if (!f.signal_failed) {
        borrowed.Submitted(f.completion.Get(), f.fence_value);
        if (dock_drawn && !notice && na::glass::MsaaGuide().stage == na::overlay::msaa::Stage::Blocked)
            na::glass::MsaaDrawn(passive);
        if (pinned) {
            g_lens.pair = std::move(pinned);
            na::eventlog::Emit("looking_glass", "captured=%s api=%s game_frame=%llu qualified_frames=%u waited_ms=%llu picture=%ux%u game_size=%ux%u level=%u shown=%u scaled=%d",
                               started == LensStage::Before ? "before" : "after", receipt.native11 ? "dx11" : "dx12",
                               static_cast<unsigned long long>(receipt.ordinal), g_lens.settled,
                               static_cast<unsigned long long>(GetTickCount64() - g_lens.began), g_lens.pair->width, g_lens.pair->height,
                               na::native_present::ctl::Get().buffers.w, na::native_present::ctl::Get().buffers.h, lens_level(),
                               na::settings::Get().j2_level_shown.load(std::memory_order_relaxed), na::present::Scaling() ? 1 : 0);
            if (started == LensStage::Before) {
                restore_lens_settings(true);
                na::j2::SetComparisonPhase(na::j2::ComparisonPhase::After);
                g_lens.resized |= lens_small_level();
                lens_wait();
                g_lens.stage = LensStage::After;
                g_lens.note = "Hold still. Waiting for the enhanced picture to settle…";
            } else {
                na::j2::SetComparisonPhase(na::j2::ComparisonPhase::Idle);
                if (g_lens.originally_paused) restore_lens_settings();
                g_lens.sampler_restore = false;
                g_lens.stage = LensStage::Review;
                g_lens.note = lens_review_note();
            }
        }
        if (f.photo_export) save_lens_photo(f.photo_export,f.completion,f.fence_value);
    } else if (pinned || save_photo) lens_failed("The GPU submission could not be confirmed. Select Loupe to retry.");
    g_frames.fetch_add(1, std::memory_order_relaxed);
    if (just_opened) menu_note("menu_open: GPU draw submitted\r\n");
}

void render_with_fault_receipt(IDXGISwapChain* sc, ID3D12CommandQueue* queue, bool just_opened, bool passive, ID3D12Resource* frame,
                               const na::referee::gpu::Presentation& receipt, const na::notice::Shown* notice = nullptr) {
    __try { render_locked(sc, queue, just_opened, passive, frame, receipt, notice); }
    __except (menu_fault(GetExceptionInformation())) {} // filter always continues the original exception
}

void capture_present_picture(ID3D12CommandQueue* queue, ID3D12Resource* frame, bool open, bool drawn, bool after_menu)
{
    if (!frame) return;
    if (na::capture::Pending()) {
        // What J2 did on this present (SE5 flashing, 2026-11-02): DLAA frames since the last
        // present, its jitter, and the misses, so a flashing present can be matched to a cause.
        static uint64_t pf = 0, pnc = 0, pns = 0, pcut = 0, pmc = 0, pheld = 0;
        const auto js = na::j2::GetStats();
        char note[320];
        snprintf(note, sizeof note, "j2_frames=%llu jitter=%.3f,%.3f no_camera=%llu no_state=%llu cuts=%llu miss_no_candidate=%llu camera_held=%llu active=%u home_open=%u home_submitted=%u home_in_capture=%u",
                 static_cast<unsigned long long>(js.frames - pf), js.inline_jitter_x, js.inline_jitter_y,
                 static_cast<unsigned long long>(js.no_camera - pnc), static_cast<unsigned long long>(js.no_state - pns),
                 static_cast<unsigned long long>(js.cuts - pcut), static_cast<unsigned long long>(js.miss_no_candidate - pmc),
                 static_cast<unsigned long long>(js.camera_held - pheld), js.active ? 1u : 0u, open ? 1u : 0u, drawn ? 1u : 0u, after_menu ? 1u : 0u);
        pf = js.frames; pnc = js.no_camera; pns = js.no_state; pcut = js.cuts; pmc = js.miss_no_candidate; pheld = js.camera_held;
        na::capture::NotePresent(note);
        na::capture::OnPresent(queue, frame); // phase-1 capture
    }
}

// The finished frame (real back buffer on the old path, the game's proxy on
// the presenter path): Neural Rendering, motion analysis, capture.
void process_frame(ID3D12CommandQueue* queue, ID3D12Resource* frame, na::referee::gpu::Presentation receipt,
                   bool already_traced = false)
{
    if (!frame) return;
    DXGI_COLOR_SPACE_TYPE cs = static_cast<DXGI_COLOR_SPACE_TYPE>(g_color_space.load(std::memory_order_acquire));
    const auto frame_format = frame->GetDesc().Format;
    const bool sdr = cs==DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
        (cs==DXGI_COLOR_SPACE_CUSTOM && frame_format==DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!already_traced) na::j2::NativeTracePresent(queue, frame, sdr, receipt.ordinal, receipt.swapchain);
    na::j2::NativeProbePresent(queue, frame, g_orig_execute, receipt.ordinal, receipt.swapchain, receipt.await_result);
    // Live Neural Rendering (before capture and the menu). With a HUD-free picture for this frame it works on
    // that picture and the interface is put back exactly, so Frame Generation's interface mask stays exact.
    const auto source = !receipt.owns_temporal_inputs ? na::nr::FrameSource::External :
                        receipt.native11 ? na::nr::FrameSource::Dx11 : na::nr::FrameSource::Dx12;
    const bool submitted = receipt.swapchain && receipt.submitted && !receipt.stale_recording;
    na::present::NeuralRendering(queue, frame, cs, {source, receipt.ordinal, submitted});
    {
        // J2 evidence capture: the presented image joins this frame's evaluation (if one
        // was captured). Executed unhooked so J2 never observes our copy as game work.
        if (na::j2::Enabled()) na::capture::j2::ArmFromSettings();
        na::capture::j2::OnPresent(queue, frame, g_orig_execute, receipt);
    }
}

// Common prelude of a game Present: bookkeeping, lazy init, timing. Returns
// false when nothing further should happen (stopping, no queue yet, init
// failed). Takes g_state.mutex on success (caller releases via the guard it
// passes in).
bool present_prelude(IDXGISwapChain* sc, ID3D12CommandQueue*& queue,ComPtr<ID3D12CommandQueue>& retained_queue,
                     ID3D12CommandQueue* queue_hint = nullptr, bool* on12_owned = nullptr,
                     na::on12::GraphicsApi api = na::on12::GraphicsApi::Dx12, uint64_t native_generation = 0)
{
    if (g_stopping.load(std::memory_order_acquire)) return false;
    if (sc == g_state.dummy_swapchain_identity) return false;
    na::host::RendererObserved();
    look_at_home();
    g_presents.fetch_add(1, std::memory_order_relaxed);
    // Use the recorded per-buffer queue or recover it from submitted writes.
    retained_queue = queue_hint ? ComPtr<ID3D12CommandQueue>(queue_hint) : swapchain_queue(sc, on12_owned);
    if (!retained_queue) {
        // The translated chain exposes a D3D11 back buffer. Recover its exact
        // queue via the bridge's device registry, even if its creation predated us.
        retained_queue.Attach(na::on12::QueueForSwapchain(sc));
        if (retained_queue) {
            const bool owned = !na::on12::IsTranslated(sc);
            store_swapchain_queue(retained_queue.Get(), sc, owned, true);
            if (on12_owned) *on12_owned = owned;
            g_swap_queue_on12_recovered.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (retained_queue) g_swap_queue_hits.fetch_add(1, std::memory_order_relaxed);
    else {
        // GetDevice returns the device, not a supported queue-recovery API.
        // Native FG can present on a different queue than the game's last
        // Execute. Writing its real backbuffer on that last queue removes the
        // device with ACCESS_DENIED. Recover per BUFFER from actual submissions.
        DXGI_SWAP_CHAIN_DESC desc{};
        const UINT current=real_index(sc);
        if(SUCCEEDED(sc->GetDesc(&desc)))for(UINT i=0;i<desc.BufferCount;++i){
            ComPtr<ID3D12Resource> buffer;
            if(FAILED(real_get_buffer(sc,i,IID_PPV_ARGS(&buffer))))continue;
            ComPtr<ID3D12CommandQueue> observed;
            observed.Attach(na::nr::states::WatchPresentBuffer(buffer.Get()));
            if(i==current)retained_queue=observed;
        }
        if(retained_queue)g_swap_queue_observed.fetch_add(1,std::memory_order_relaxed);
        else g_swap_queue_misses.fetch_add(1,std::memory_order_relaxed);
    }
    queue=retained_queue.Get();
    if (!queue) return false; // next submitted frame supplies evidence; never guess
    if (!na::on12::AcceptPresentation(api)) return false;
    if (native_generation && native_generation < g_state.native_generation) return false;
    const bool new_owner = native_generation && native_generation != g_state.native_generation;
    g_last_present_queue.store(reinterpret_cast<uintptr_t>(queue), std::memory_order_relaxed);
    na::latency::NoteGameQueue(sc, queue);
    if (g_state.swapchain && (g_state.swapchain != sc || new_owner)) {
        // A31 robustness: a game that recreates its swap chain (HDR toggle,
        // display-mode change) presents from a NEW object. If the one we
        // attached to has been silent for 2 s, re-target: release our
        // per-chain objects and initialise lazily on the new chain.
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        // A native owner already passed window selection. Do not make it
        // wait a second time. Outstanding menu work still has to finish.
        if (!new_owner && (!g_state.last_present.QuadPart || !g_state.qpc_freq.QuadPart ||
            (now.QuadPart - g_state.last_present.QuadPart) < 2 * g_state.qpc_freq.QuadPart))
            return false;
        if (!menu_draws_complete())
            return false; // our last draw on the old chain is still in flight; try next present
        release_buffers_locked();
        g_state.frames.clear();
        g_state.rtv_heap.Reset();
        if (g_state.imgui_ready) { g_menu_textures.Collect(true); ImGui_ImplDX12_InvalidateDeviceObjects(); }
        g_state.swapchain = sc;
        adopt_chain(sc);
        g_state.last_present.QuadPart = 0;
        g_retargets.fetch_add(1, std::memory_order_relaxed);
    }
    if (native_generation) g_state.native_generation = native_generation;
    if(!g_state.device){
        if(SUCCEEDED(swapchain_d3d12_device(sc,g_state.device))){
            na::gputime::SetDevice(g_state.device.Get());
            na::smallcover::SetDevice(g_state.device.Get());
            g_seen_device.store(g_state.device.Get(),std::memory_order_release);
            if(seen_push(SeenKind::Device,g_state.device.Get()))g_device_announced.store(true,std::memory_order_release);
        }
    }
    // ImGui allocation may fail or its buffers may still be retiring. Core
    // frame work continues, but no draw may use a partially prepared menu.
    g_menu_frame_ready=g_menu_enabled.load(std::memory_order_acquire) && ensure_init_locked(sc);
    // Frame timing (smoothed) for the footer readout.
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_state.last_present.QuadPart && g_state.qpc_freq.QuadPart) {
        float ms = 1000.0f * static_cast<float>(now.QuadPart - g_state.last_present.QuadPart) /
                   static_cast<float>(g_state.qpc_freq.QuadPart);
        float prev = g_frame_ms.load();
        float sm = prev > 0 ? prev * 0.9f + ms * 0.1f : ms;
        g_frame_ms.store(sm);
        g_fps.store(sm > 0 ? 1000.0f / sm : 0.0f);
    }
    g_state.last_present = now;
    na::gputime::Poll(queue);
    na::smallcover::Poll();
    na::observe::TellLaidOverScene();
    na::diag::crumbs::OnPresent(g_state.device.Get());
    na::present::RetryOrphans(); // A75: chains whose teardown timed out earlier
    return true;
}

// Menu step (both paths): cursor show/restore messages, then the draw.
// The menu is closed: a short message, if one is up (screen_notice.hpp), drawn over the finished frame. The log says
// when each message is first drawn and when it has gone, so its timing can be checked against the event that posted it.
void notice_step(IDXGISwapChain* sc, ID3D12CommandQueue* queue, ID3D12Resource* frame, const na::referee::gpu::Presentation& receipt)
{
    static uint64_t drawn_id = 0, last_id = 0;
    static bool said_unavailable = false;
    const na::notice::Shown shown = na::notice::Frame();
    if (shown.text.empty()) {
        if (last_id) {
            na::eventlog::Emit("screen_notice", "gone id=%llu drawn=%d", static_cast<unsigned long long>(last_id), drawn_id == last_id ? 1 : 0);
            last_id = 0;
        }
        return;
    }
    last_id = shown.id;
    const uint64_t frames_before = g_frames.load(std::memory_order_relaxed);
    render_with_fault_receipt(sc, queue, false, true, frame, receipt, &shown);
    const bool drawn = g_frames.load(std::memory_order_relaxed) != frames_before;
    if (drawn && drawn_id != shown.id) {
        drawn_id = shown.id;
        na::eventlog::Emit("screen_notice", "drawn id=%llu text=\"%s\"", static_cast<unsigned long long>(shown.id), shown.text.c_str());
    } else if (!drawn && !said_unavailable && (g_state.glass_failed || !g_glass_wanted.load(std::memory_order_relaxed))) {
        said_unavailable = true;
        na::eventlog::Emit("screen_notice", "not_drawn id=%llu text=\"%s\" why=\"the glass menu is not available, and only it draws messages\"",
                           static_cast<unsigned long long>(shown.id), shown.text.c_str());
    }
}

std::atomic<bool> g_present_upscaled{false}; // this Present's smaller picture was made full size by DLSS or FSR (UpscaleAtPresent)
void menu_step(IDXGISwapChain* sc, ID3D12CommandQueue* queue, bool open, ID3D12Resource* frame = nullptr, na::referee::gpu::Presentation receipt = {})
{
    g_lens.upscaled = g_present_upscaled.exchange(false, std::memory_order_relaxed);
    if ((!open || !lens_offered()) && g_lens.stage != LensStage::Idle) clear_lens_pair(); // put away = closed
    if ((g_lens.stage == LensStage::Before || g_lens.stage == LensStage::After) && GetTickCount64() > g_lens.deadline) {
        if (g_lens.stage == LensStage::After) lens_failed("No fresh enhanced frames arrived. Select Loupe to retry.");
        else if (!na::on12::NativeRoute() && !na::observe::ComparisonSamplerBaselineAvailable())
            lens_failed("The game retained modified texture samplers. A native Before picture is unavailable.");
        else if (!looking_glass::gate::FullSize(na::present::Scaling(), na::native_present::ctl::Get().ours))
            lens_failed("The game did not go back to its full size in time, so its own picture could not be taken. Choose DLAA first.");
        else lens_failed("A clean game frame could not be verified. Select Loupe to retry.");
    }
    if (g_lens.retire_images) {
        bool pending = false;
        for (auto& frame_slot : g_state.frames) {
            if (!frame_slot.photo_pair && !frame_slot.photo_export) continue;
            if (!frame_slot.Complete()) { pending = true; continue; }
            frame_slot.photo_pair.reset();
            frame_slot.photo_export.reset();
        }
        g_lens.retire_images = pending;
    }
    na::dlss_debug::Tick(); // releases a held debug hotkey, menu open or not
    const auto& msaa = na::glass::AdvanceMsaa();
    if (!g_menu_enabled.load(std::memory_order_acquire) || !g_state.imgui_ready || !g_menu_frame_ready) {
        if (open) g_menu_skips.not_ready.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    bool just_opened = open && !g_state.was_open;
    bool just_closed = !open && g_state.was_open;
    g_state.was_open = open;
    if(open || just_closed)request_cursor_sync(g_state.hwnd);
    // With Home closed a message is just another draw: input, cursor ownership, levels and FG stay with the game.
    // The hint about the game's MSAA comes first, because DLAA waits for the player there.
    if (!open && !(msaa.Toast(GetTickCount64()) && GetForegroundWindow() == GetAncestor(g_state.hwnd, GA_ROOT))) {
        notice_step(sc, queue, frame, receipt);
        return;
    }
    const na::stall::Step step("menu: drawing it");
    render_with_fault_receipt(sc, queue, just_opened, !open, frame, receipt);
}

// Old path (no presenter): everything on the real back buffer, then the
// original Present by the caller.
// Event log: process/engine identity once, and the swap chain every time it changes
// (size, format, flags, buffers), so every run's log says what it ran on.
void note_identity(IDXGISwapChain* sc, ID3D12CommandQueue* queue)
{
    if (!sc) return;
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d))) return;
    static na::eventlog::Edge chain_edge;
    const int64_t key = int64_t(d.BufferDesc.Width) << 40 ^ int64_t(d.BufferDesc.Height) << 24 ^ int64_t(d.BufferDesc.Format) << 12 ^
                        int64_t(d.Flags) << 4 ^ int64_t(d.BufferCount) ^ int64_t(d.Windowed) << 62;
    if (chain_edge.Changed(key)) {
        RECT client{};
        if (d.OutputWindow) GetClientRect(d.OutputWindow, &client);
        na::eventlog::Emit("swapchain", "chain=%p width=%u height=%u format=%u buffers=%u swap_effect=%u flags=0x%X windowed=%u window=%p client=%ldx%ld refresh=%u/%u",
                           static_cast<void*>(sc), d.BufferDesc.Width, d.BufferDesc.Height, unsigned(d.BufferDesc.Format), d.BufferCount,
                           unsigned(d.SwapEffect), d.Flags, d.Windowed ? 1u : 0u, static_cast<void*>(d.OutputWindow),
                           long(client.right - client.left), long(client.bottom - client.top),
                           d.BufferDesc.RefreshRate.Numerator, d.BufferDesc.RefreshRate.Denominator);
    }
    static std::atomic<bool> once{false};
    if (once.exchange(true)) return;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    FILETIME created{}, ignored{};
    unsigned long long since_start_ms = 0;
    if (GetProcessTimes(GetCurrentProcess(), &created, &ignored, &ignored, &ignored)) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        const ULARGE_INTEGER a{{created.dwLowDateTime, created.dwHighDateTime}}, b{{now.dwLowDateTime, now.dwHighDateTime}};
        since_start_ms = (b.QuadPart - a.QuadPart) / 10000ull;
    }
    char adapter[128] = "?";
    unsigned vendor = 0, device_id = 0, revision = 0;
    unsigned long long vram_mb = 0;
    ComPtr<ID3D12Device> dev;
    if (queue && SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&dev)))) {
        const LUID luid = dev->GetAdapterLuid();
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter1> a;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a)))) {
            DXGI_ADAPTER_DESC1 ad{};
            if (SUCCEEDED(a->GetDesc1(&ad))) {
                WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, adapter, sizeof adapter, nullptr, nullptr);
                vendor = ad.VendorId; device_id = ad.DeviceId; revision = ad.Revision;
                vram_mb = ad.DedicatedVideoMemory >> 20;
            }
        }
    }
    char exe8[MAX_PATH * 2] = {};
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, exe8, sizeof exe8, nullptr, nullptr);
    na::eventlog::Emit("identity", "api=d3d12 exe=\"%s\" pid=%lu first_frame_after_ms=%llu adapter=\"%s\" vendor=0x%04X device=0x%04X rev=%u vram_mb=%llu",
                       exe8, GetCurrentProcessId(), since_start_ms, adapter, vendor, device_id, revision, vram_mb);
}
// Every real game-frame entry shares the source notification, independently
// of whether presentation uses owned proxies or the physical backbuffer.
// TEST/generated presents do not enter either caller.
na::referee::gpu::Presentation game_frame_boundary(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain = nullptr)
{
    na::referee::gpu::Presentation receipt{0, swapchain};
    na::j2::OnPresent(queue, swapchain ? &receipt : nullptr);
    if(na::scale::native::Available()){
        const auto scene=na::j2::GetStats();
        const auto before=na::scale::native::GetStats();
        static uint64_t previous_deliveries=0;
        const bool delivered=scene.native_deliveries>previous_deliveries;
        previous_deliveries=scene.native_deliveries;
        na::scale::native::Observe(!na::j2::Paused()&&na::settings::EffectsReady(),scene.render_w?scene.render_w:scene.width,
            scene.render_h?scene.render_h:scene.height,scene.out_w,scene.out_h,scene.frames,scene.active&&(!before.mode||delivered));
        const auto native=na::scale::native::GetStats();
        na::j2::SetNativeRenderExtent(native.controlled?native.render_w:0,native.controlled?native.render_h:0,native.out_w,native.out_h);
        // Audit 2026-11-06: only on a change, and never 0 for DLAA. Setting it
        // every frame overrode the menu's mip bias (DLAA total -1, the +4
        // check) and re-queued the sampler-variant worker each frame.
        const float user=static_cast<float>(na::settings::Get().j2_mip_bias_x100.load())/100.f;
        const bool reduced=native.controlled&&!na::j2::Paused()&&native.fraction<1.f;
        const float fraction=reduced?native.fraction:1.f;
        static float applied_fraction=1.f;
        if(fraction!=applied_fraction){
            applied_fraction=fraction;
            na::observe::SetSamplerMipBiasLive(reduced?na::j2::SmallMipBias(user,fraction):user);
        }
        static uint64_t bridge_frames=0;
        if(++bridge_frames%300==0){
            const auto b=na::j2::GetNativeBridgeStats();
            na::eventlog::Emit("native_bridge","reduced=%d scene=%ux%u output=%ux%u hints=%llu examined=%llu not_reading=%llu snapshot=%llu source_size=%llu draw_state=%llu viewport=%llu no_destination=%llu ambiguous=%llu candidates=%llu recorded=%llu record_failed=%llu after_skipped=%llu redirected=%llu redirect_failed=%llu src=%ux%u/%u full_target=%ux%u/%u | ticks=%llu applies=%llu game_applies=%llu refusals=%llu thread_changes=%llu controlled=%d confirmed=%d reason=\"%s\" native=\"%s\"",
                b.reduced?1:0,b.rw,b.rh,b.ow,b.oh,(unsigned long long)b.hints,(unsigned long long)b.examined,(unsigned long long)b.not_reading,
                (unsigned long long)b.snapshot,(unsigned long long)b.source_size,(unsigned long long)b.draw_state,(unsigned long long)b.viewport,
                (unsigned long long)b.no_destination,(unsigned long long)b.ambiguous,(unsigned long long)b.candidates,(unsigned long long)b.recorded,
                (unsigned long long)b.record_failed,(unsigned long long)b.after_skipped,(unsigned long long)b.redirected,(unsigned long long)b.redirect_failed,b.src_w,b.src_h,b.src_fmt,b.seen_w,b.seen_h,b.seen_fmt,
                (unsigned long long)native.ticks,(unsigned long long)native.applies,(unsigned long long)native.game_applies,(unsigned long long)native.refusals,
                (unsigned long long)native.thread_changes,native.controlled?1:0,native.confirmed?1:0,b.reason,native.reason);
            na::eventlog::Emit("native_steps","gated=%llu full=%llu examined=%llu no_input=%llu ambiguous=%llu partial=%llu candidates=%llu recorded=%llu failed=%llu ungated_full=%llu budget=%llu aux=%llu late{staged=%llu changed=%llu same=%llu resolved=%llu inline=%llu inline_held{producer=%llu state=%llu}} snap{closes=%llu depth_unknown=%llu format=%llu no_slot=%llu taken=%llu} steps{%s}",
                (unsigned long long)b.st_gated,(unsigned long long)b.st_full,(unsigned long long)b.st_examined,(unsigned long long)b.st_no_input,
                (unsigned long long)b.st_ambiguous,(unsigned long long)b.st_draw_state,(unsigned long long)b.st_candidates,(unsigned long long)b.st_recorded,
                (unsigned long long)b.st_failed,(unsigned long long)b.st_ungated_full,(unsigned long long)b.st_budget,(unsigned long long)b.st_aux,
                (unsigned long long)b.st_late_staged,(unsigned long long)b.st_late_changed,(unsigned long long)b.st_late_same,(unsigned long long)b.st_late_resolved,(unsigned long long)b.st_late_inline,
                (unsigned long long)b.st_late_no_producer,(unsigned long long)b.st_late_no_state,
                (unsigned long long)b.snap_closes,(unsigned long long)b.snap_depth_unknown,(unsigned long long)b.snap_format,(unsigned long long)b.snap_no_slot,(unsigned long long)b.snap_taken,b.steps);
            na::eventlog::Emit("native_delivery","delivered=%llu first_frame=%llu streak=%llu best_streak=%llu order_refused=%llu later_written=%llu stages{%s} probe{%s} refusals{%s}",
                (unsigned long long)b.delivered,(unsigned long long)b.first_delivery_frame,(unsigned long long)b.streak,(unsigned long long)b.best_streak,
                (unsigned long long)b.order_refused,(unsigned long long)b.later_written,b.stages,b.probe,b.refusals);
        }
    }
    na::settings::WatchChanges("code");
    if (receipt.submitted) receipt.msaa_epoch = na::game_msaa::Submission();
    return receipt;
}
void on_present(IDXGISwapChain* sc, ID3D12CommandQueue* queue_hint = nullptr,
                ComPtr<ID3D12CommandQueue>* after_present = nullptr,
                na::referee::gpu::Presentation* observed = nullptr)
{
    std::lock_guard<std::mutex> lock(g_state.mutex);
    ID3D12CommandQueue* queue = nullptr;
    ComPtr<ID3D12CommandQueue> retained_queue;
    bool on12_owned = false;
    if (!present_prelude(sc, queue,retained_queue,queue_hint,&on12_owned)) return;
    // A D3D11On12-owned chain can close and execute the game's last command
    // list inside Present. Learn from that submission in the same frame.
    na::referee::gpu::Presentation receipt;
    if (on12_owned && after_present) *after_present = retained_queue;
    else receipt = game_frame_boundary(queue, sc);
    if (observed && receipt.swapchain) {
        receipt.await_result = true;
        *observed = receipt;
    }
    note_identity(sc, queue);
    fill_screen_tick(sc);
    if (na::scale::SliderRouteActive()) na::scale::TickLive(na::j2::GetStats().width); // P4-4: confirm a live render-scale change
    UINT idx = real_index(sc);
    ComPtr<ID3D12Resource> bb; // A71: this frame only
    if (SUCCEEDED(real_get_buffer(sc, idx, IID_PPV_ARGS(&bb)))) process_frame(queue, bb.Get(), receipt);
    else na::referee::gpu::OnPresent(receipt, queue, nullptr, g_orig_execute);
    na::present::PictureOver(); // nothing after this asks for the picture without the interface
    const bool open = g_open.load(std::memory_order_acquire);
    const auto draws = g_frames.load(std::memory_order_relaxed);
    menu_step(sc, queue, open, nullptr, receipt);
    // The game-facing Present capture must include Home. Keep the separate
    // J2 evaluation capture before Home so its image can be compared to DLSS.
    capture_present_picture(queue, bb.Get(), open, g_frames.load(std::memory_order_relaxed) != draws, true);
}

void finish_deferred_present(IDXGISwapChain* sc, ID3D12CommandQueue* queue)
{
    if (!queue || g_stopping.load(std::memory_order_acquire)) return;
    // Present can return while the translation worker still has commands for
    // the same frame. Keep the host lock out of that worker's submission path.
    // Flush includes waiting for that worker's DLAA callback; it is not an
    // additional independent cost to add to j2_inline_cost.
    const uint64_t begin = qpc_us();
    if (na::j2::Enabled() && !na::j2::Paused()) na::on12::FlushPresentedWork(sc);
    const uint64_t flushed = qpc_us();
    std::lock_guard<std::mutex> lock(g_state.mutex);
    const uint64_t locked = qpc_us();
    if (!g_stopping.load(std::memory_order_acquire) && (!g_state.swapchain || g_state.swapchain == sc))
        game_frame_boundary(queue);
    const uint64_t ended = qpc_us();
    g_deferred_timing.n.fetch_add(1, std::memory_order_relaxed);
    g_deferred_timing.flush.fetch_add(flushed - begin, std::memory_order_relaxed);
    g_deferred_timing.lock.fetch_add(locked - flushed, std::memory_order_relaxed);
    g_deferred_timing.boundary.fetch_add(ended - locked, std::memory_order_relaxed);
}

// A59 presenter path: the game drew into its proxy; the presenter copies,
// generates and presents. Composite the menu on the proxy, after NR and
// before copying to the worker's owned frame. No real-buffer access here.
struct PresenterFrameContext {
    bool menu_open;
    na::referee::gpu::Presentation receipt;
    bool traced = false;
};
void presenter_reduced_input_cb(ID3D12CommandQueue* queue, ID3D12Resource* frame, void* user)
{
    auto& context = *static_cast<PresenterFrameContext*>(user);
    const auto cs = static_cast<DXGI_COLOR_SPACE_TYPE>(g_color_space.load(std::memory_order_acquire));
    const auto format = frame->GetDesc().Format;
    const bool sdr = cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
        (cs == DXGI_COLOR_SPACE_CUSTOM && format == DXGI_FORMAT_R8G8B8A8_UNORM);
    na::j2::NativeTracePresent(queue, frame, sdr, context.receipt.ordinal, context.receipt.swapchain);
    context.traced = true;
}
void presenter_frame_cb(ID3D12CommandQueue* queue, ID3D12Resource* frame, void* user)
{
    const auto& context = *static_cast<const PresenterFrameContext*>(user);
    process_frame(queue, frame, context.receipt, context.traced); // the picture as shown is saved after the menu (presenter_menu_cb)
}
void presenter_menu_cb(IDXGISwapChain* sc, ID3D12CommandQueue* queue, ID3D12Resource* frame, void* user)
{
    const auto& context = *static_cast<const PresenterFrameContext*>(user);
    menu_step(sc, queue, context.menu_open, frame, context.receipt);
    // "Frames as shown": the full-size picture that goes to the screen, with whatever the presenter did to it.
    capture_present_picture(queue, frame, context.menu_open, true, true);
}

// Render-small mode changes: one change at a time through the
// size controller. A choice only ASKS the game (virtual WM_SIZE); the mode, mip bias and status
// apply when the game's scene is seen at the new size (3 fresh samples after its buffers were
// rebuilt). A game that ignores the request keeps native DLAA and the whole picture; one that
// rebuilt but whose scene did not follow is asked back. No retry loop: a new choice re-asks.
// Native DLAA (scale_mode 0, the "Off" of upscaling) is the same path with target = output.
uint64_t g_small_token = 0;      // size_spoof token of the controller's current ask
bool g_small_scene_seen = false; // the first scene sample: asking before it would race the game's start
int g_small_mode_now = 0;         // the user's mode this present
uint64_t g_small_ask_after = 0;   // ms: no new ask before this (an ask the size layer refused backs off)
int g_small_refused_mode = -1;    // a mode the game did not follow (for g_small_refused_output)
na::native_present::Size g_small_refused_output{};
uint64_t g_small_display_generation = 0;
bool g_small_revalidate_display = false;
uint32_t g_small_returns = 0; // the player's returns to the game seen so far
void small_learn_rounding(na::native_present::ctl::Extent scene)
{
    namespace ctl = na::native_present::ctl;
    const ctl::Status c = ctl::Get();
    if (c.phase != ctl::Phase::Allocated || c.contradictions < 3 || !scene.w || !scene.h || c.target_scale >= 1.f) return;
    if (small_rounded_from(c.target).w || small_is_rounded(c.target)) return; // tried: the judge decides
    const auto off = [](uint32_t a, uint32_t b) { return a > b ? a - b : b - a; };
    if (off(scene.w, c.target.w) > 16 || off(scene.h, c.target.h) > 16 || scene.w >= c.output.w || scene.h >= c.output.h) return;
    small_note_rounding(c.target, scene);
    na::eventlog::Emit("small_window", "rounds_its_picture told=%ux%u drawn=%ux%u: told the size it draws", c.target.w, c.target.h, scene.w, scene.h);
}
void small_send_second(uint64_t now)
{
    namespace np = na::native_present;
    if (g_small_all_sent.load(std::memory_order_relaxed) && np::GetSizeState().request_delivered && g_small_all_sent.exchange(false))
        np::small_window::AllSent(now);
    uint64_t token = g_small_second_token.load();
    if (!token || now < g_small_second_at.load() || !g_small_second_token.compare_exchange_strong(token, 0)) return;
    if (np::ctl::Get().phase != np::ctl::Phase::Asked && np::ctl::Get().phase != np::ctl::Phase::Restoring) return; // already followed
    if (!np::FollowWithResize(token)) return;
    g_small_second_sent.store(now ? now : 1);
    g_small_all_sent.store(true);
    status_note("small_window told by=position_and_resize_messages (the display change was not followed)\r\n");
}
void small_note_line(const char* what, const na::native_present::ctl::Status& c)
{
    char row[256];
    snprintf(row, sizeof(row), "mode_change %s applied=%ux%u (%.3f) target=%ux%u buffers=%ux%u output=%ux%u matches=%u contradictions=%u\r\n", what,
             c.applied.w, c.applied.h, static_cast<double>(c.applied_scale), c.target.w, c.target.h, c.buffers.w, c.buffers.h,
             c.output.w, c.output.h, c.matches, c.contradictions);
    status_note(row);
}
// ---- Smaller-window upscaling: the menu's level, the judge, the Fold fallback ------------------
// The menu's pick (level_window_asked) goes to the judge once per game Present; its plan sets the size the
// game is told (through the changeover controller below) and the Fold (j2_fold_mode), never both on.
std::atomic<bool> g_sw_dx12{true}; // written on the game's thread (and at boot), read by the watch thread
uint32_t g_sw_fold = UINT32_MAX;          // the Fold level last set from the plan
na::native_present::ctl::Extent g_sw_buffers{};
// A DX11 proxy chain: the game's own back buffer is the size it is told (the presenter's render-size buffers),
// while the real chain keeps the window's size. The same advertisement the presenter's buffers follow.
bool small_game_buffer(IDXGISwapChain*, unsigned real_w, unsigned real_h, unsigned* w, unsigned* h)
{
    if (!w || !h || !na::j2::RenderSmall() || !na::present::Enabled()) return false;
    na::native_present::Size adv = na::native_present::LevelSize();
    if (const auto late = na::native_present::ctl::LateAnswer(); !adv.w && late.w) adv = {late.w, late.h};
    if (!adv.w || !adv.h || adv.w > real_w || adv.h > real_h || (adv.w == real_w && adv.h == real_h)) return false;
    *w = adv.w;
    *h = adv.h;
    return true;
}
// The game's API is known for certain only once it presents (a game choosing DX11 or DX12 at start): a DX11 game without
// NeuralAlias's own chain cannot have the small window.
void sw_follow_api()
{
    namespace sw = na::native_present::small_window;
    const bool dx12 = !na::on12::NativeRoute();
    static bool checked = false;
    if (checked && dx12 == g_sw_dx12.load()) return;
    checked = true;
    if (dx12 != g_sw_dx12.load()) {
        g_sw_dx12 = dx12;
        sw::Reset();
    }
    if (!dx12 && !na::on12::NativeProxyOn()) {
        sw::Unavailable(na::native_present::front::Now());
        status_note("small_window route=unavailable api=dx11 why=\"the DX11 picture is not shown through NeuralAlias's own chain ([present] dx11_proxy=0)\"\r\n");
    }
}
void sw_take_verdict()
{
    namespace sw = na::native_present::small_window;
    sw::Verdict v{}; sw::Why why{};
    if (!sw::TakeVerdictChange(v, why)) return;
    const sw::Status s = sw::Get();
    char row[320];
    snprintf(row, sizeof row, "small_window verdict=%s why=%s level=%u dlaa_fps=%.1f level_fps=%.1f dlaa_work_ms=%.2f level_work_ms=%.2f slower_ms=%llu told=%ux%u%s\r\n",
             sw::VerdictName(v), sw::WhyName(why), s.level, s.dlaa_fps, s.level_fps, s.dlaa_work_ms, s.level_work_ms,
             static_cast<unsigned long long>(s.slower_ms), s.told_w, s.told_h, v != sw::Verdict::Fold ? "" : why == sw::Why::Unsettled ? " (until the game changes between fullscreen and a window)" : " (until the game is closed)");
    status_note(row);
    na::eventlog::Emit("small_window", "verdict=%s why=%s level=%u dlaa_fps=%.1f level_fps=%.1f fullscreen=%d", sw::VerdictName(v), sw::WhyName(why),
                       s.level, s.dlaa_fps, s.level_fps, s.fullscreen ? 1 : 0);
}
// Every 250 ms, off the game's thread: stopped responding (the judge counts only around a told change and
// only while the window is visible and in front), and the verdict's log line.
DWORD WINAPI sw_watch(void*)
{
    namespace np = na::native_present;
    for (;;) {
        Sleep(250);
        np::front::Held(na::stall::Held(1000));
        const np::SizeState s = np::GetSizeState();
        bool away = false;
        uint64_t now = np::front::Now();
        if (s.enabled && s.hwnd) {
            const np::NativeScope native;
            now = np::front::Look(s.hwnd, &away);
        }
        demote_watch();
        if (!away) { stage_messages(now); demote_send(); }
        if (!away) small_send_second(now); // also for a game that stops presenting until its window is resized
        na::native_present::small_window::Poll(now, !away, !away);
        sw_take_verdict();
    }
}
// The judge's plan for this Present. Returns the changeover controller's mode (0 full size, 1 Quality 0.667,
// 3 Performance 0.5) and sets the Fold.
int small_window_mode(uint64_t now, na::native_present::ctl::Extent scene, bool away)
{
    namespace sw = na::native_present::small_window;
    namespace ctl = na::native_present::ctl;
    na::settings::Settings& st = na::settings::Get();
    sw_follow_api();
    const uint32_t level = st.level_window_asked.load(std::memory_order_relaxed);
    {   // Two seconds after each level picked: what the game asked Windows about sizes, and what it was answered last.
        static uint32_t s_level = UINT32_MAX;
        static uint64_t s_probe_at = 0;
        if (level != s_level) { s_level = level; ++g_small_pick; s_probe_at = now + 2000; na::native_present::MarkSizePick(); }
        if (s_probe_at && now >= s_probe_at) {
            s_probe_at = 0;
            note_size_answers();
            char probe[3600] = {};
            na::native_present::FormatSizeProbe(probe, sizeof probe - 2);
            if (probe[0]) { strcat_s(probe, "\r\n"); status_note(probe); }
        }
    }
    const bool fg = na::present::LiveFrameGeneration() && st.fg_enabled.load(std::memory_order_relaxed) != 0;
    if (na::dlss::BoundDeviceRemoved()) sw::DeviceLost(now);
    // Rule (c) at the refresh cap: the game thread's own work this frame (GameWorkClock), the same on DX11 and DX12.
    const double work_ms = g_game_work_us.load(std::memory_order_relaxed) / 1000.0;
    {
        const na::native_present::SizeState size = na::native_present::GetSizeState();
        sw::RoomForFullSize(na::memory_watch::RoomForFullSize(uint64_t(size.output.w) * size.output.h));
        sw::Fullscreen(now, size.mode.w != 0);
    }
    const sw::Plan p = sw::Frame(now, level, scene.w && scene.h, away || g_open.load(std::memory_order_relaxed), fg, work_ms,
                                 static_cast<double>(na::present::GetStats().display_hz), !away && !na::j2::Paused(), na::j2::Paused());
    {   // The level seemed slower than DLAA: the game goes to full size for a few seconds, and what came of it.
        static sw::Status said;
        const sw::Status s = sw::Get();
        if (s.checks_no_room != said.checks_no_room)
            na::eventlog::Emit("small_window", "check put off: level=%u fps=%.1f dlaa_fps=%.1f, but the graphics card has no room for full size (%u of %u MB in use)",
                               level, s.level_fps, s.dlaa_fps, na::memory_watch::UsageMb().load(), na::memory_watch::BudgetMb().load());
        if (s.checking && !said.checking)
            na::eventlog::Emit("small_window", "check begins: level=%u fps=%.1f dlaa_fps=%.1f, DLAA is measured here (%u of %u MB in use)",
                               level, s.level_fps, s.dlaa_fps, na::memory_watch::UsageMb().load(), na::memory_watch::BudgetMb().load());
        else if (!s.checking && said.checking)
            na::eventlog::Emit("small_window", "check ends: %s dlaa_fps=%.1f level_fps=%.1f", s.verdict == sw::Verdict::Fold ? "the level is slower" :
                               s.checks_passed != said.checks_passed ? "the level stays" : "no answer, the level comes back", s.checked_dlaa_fps, s.checked_level_fps);
        said = s;
    }
    {   // The level waits at the game's full size, and why.
        static uint32_t s_held = 0;
        const sw::Status s = sw::Get();
        const uint32_t held = (s.held_game_aa ? 1u : 0u) | (s.held_off ? 2u : 0u);
        if (held != s_held) {
            s_held = held;
            char row[200];
            snprintf(row, sizeof row, "small_window held=%u level=%u why=%s\r\n", held ? 1u : 0u, level,
                     held & 2u ? (na::j2::PausedByPlayer() ? "switched_off" : "comparison_picture") : held ? "game_anti_aliasing_on" : "none");
            status_note(row);
        }
    }
    {   // Seems slower than DLAA: DLAA is measured at the same place first. Said at the start and the end of each check.
        static uint32_t s_checks = 0, s_passed = 0;
        const sw::Status s = sw::Get();
        char row[260];
        if (s.checks != s_checks && s.checking) {
            s_checks = s.checks;
            snprintf(row, sizeof row, "small_window check=%u level=%u seems_slower dlaa_last_fps=%.1f level_fps=%.1f: DLAA is measured at this place\r\n",
                     s.checks, level, s.dlaa_fps, s.level_fps);
            status_note(row);
        }
        if (s.checks_passed != s_passed) {
            s_passed = s.checks_passed;
            snprintf(row, sizeof row, "small_window check=%u level=%u not_slower dlaa_fps=%.1f level_fps=%.1f: the smaller window goes on\r\n",
                     s.checks, level, s.checked_dlaa_fps, s.checked_level_fps);
            status_note(row);
        }
    }
    if (const ctl::Extent picture = ctl::PictureOf(scene); picture.w && picture.h) sw::Scene(picture.w, picture.h);
    const ctl::Status c = ctl::Get();
    // A game that saved a size it was told in an earlier session (its own settings) starts at that size. Nothing here
    // changes its settings: it is said once, with the screen it is on, so the log shows why the picture is small.
    static std::atomic<bool> s_start_checked{false};
    if (c.buffers.w && c.buffers.h && c.commits == 0 && !s_start_checked.exchange(true)) {
        const na::native_present::SizeState ss = na::native_present::GetSizeState();
        MONITORINFO mi{sizeof mi};
        bool on_screen = false;
        if (ss.hwnd) {
            const na::native_present::NativeScope native; // the real screen, not the one the game is told
            on_screen = GetMonitorInfoW(MonitorFromWindow(ss.hwnd, MONITOR_DEFAULTTONEAREST), &mi) != FALSE;
        }
        const LONG mw = mi.rcMonitor.right - mi.rcMonitor.left, mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        const auto near_fraction = [&](double f) {
            return std::abs(double(c.buffers.w) - mw * f) <= 2.0 && std::abs(double(c.buffers.h) - mh * f) <= 2.0;
        };
        if (on_screen && mw > 0 && mh > 0 && (near_fraction(0.5) || near_fraction(2.0 / 3.0) || near_fraction(0.667))) {
            char row[240];
            snprintf(row, sizeof row, "small_window start_size=%ux%u screen=%ldx%ld: the game starts at a smaller-window size "
                     "(it may have saved one it was told before); shown as it is\r\n", c.buffers.w, c.buffers.h, mw, mh);
            status_note(row);
        }
    }
    // Buffers given in place of the size the game asked for are no answer of the game's.
    if (!ctl::Insisting(c) && !ctl::Same(c.buffers, g_sw_buffers)) {
        g_sw_buffers = c.buffers;
        const uint64_t was = sw::Get().followed_at;
        sw::Buffers(now, c.buffers.w, c.buffers.h, c.output.w, c.output.h);
        const sw::Status f = sw::Get();
        if (f.followed_at && f.followed_at != was) {
            char row[200];
            snprintf(row, sizeof row, "small_window followed=1 size=%ux%u screen=%ux%u by=%s after_ms=%llu\r\n", c.buffers.w, c.buffers.h, c.output.w, c.output.h,
                     g_small_second_token.load() ? "display_change" : "resize_message", static_cast<unsigned long long>(f.followed_at - f.told_at));
            status_note(row);
            std::lock_guard<std::mutex> lock_ladder(g_ladder_m);
            if (g_ladder.Running()) na::eventlog::Emit("small_window", "way=%s: the game follows it, own_size_asked=%u", na::native_present::ladder::Name(g_ladder.Now()), g_ladder.Asks());
            g_ladder.Followed();
        }
    }
    const uint32_t fold = p.fold ? (level == 2 ? 2u : 1u) : 0u;
    if (fold != g_sw_fold) {
        g_sw_fold = fold;
        st.j2_fold_mode.store(fold);
        // The Fold's texture detail (the same step as picking a level in the menu without this route).
        if (st.j2_texture_detail_x100.load() <= 0) st.j2_texture_detail_x100.store(na::settings::kTextureDetailAuto);
        if (!na::j2::Paused() && (fold || na::present::RenderScale() >= 1.f)) na::observe::SetSamplerMipBiasLive(na::settings::LodBias(st));
        const sw::Status s = sw::Get();
        char row[200];
        snprintf(row, sizeof row, "small_window level=%u fold=%u why=%s%s\r\n", level, fold, sw::WhyName(s.why), s.fg_fold ? " fg_on -> fold" : "");
        status_note(row);
    }
    // DX11: DLSS runs at Present while the presenter shows the picture drawn small (from the first frame at the
    // smaller size, also on the way back to full size), and inside the frame otherwise.
    // On the way back to DLAA `level` is 0 already while the last smaller pictures are shown: they keep the level they had.
    static na::asked::ShownLevel s_shown;
    const uint32_t shown_small = s_shown.Of(level, na::present::Scaling());
    if (!g_sw_dx12.load()) na::native_d3d11::SetPresentDeferred(shown_small);
    return p.reduce ? (level == 2 ? 3 : 1) : 0;
}
void small_follow_mode()
{
    namespace np = na::native_present;
    namespace ctl = na::native_present::ctl;
    static bool crash_capture_on = false;
    if (!crash_capture_on) { crash_capture_on = true; AddVectoredExceptionHandler(0, &crash_capture); }
    const np::SizeState st = np::GetSizeState();
    if (!st.enabled) return;
    // Full size for this game: its window, or the display mode of its fullscreen. Its own buffers may be another size.
    const np::Size full = st.request && st.request_window ? st.request_output : np::FullSize();
    if (!full.w || !full.h) return;
    if (st.mode_generation != g_small_display_generation) {
        // An ignored request in one display mode says nothing about another.
        // A same-size mode transition may also have rebuilt the native scene.
        g_small_revalidate_display = g_small_display_generation != 0;
        g_small_display_generation = st.mode_generation;
        g_small_refused_mode = -1;
    }
    // The player's time at the game: it stands still while they are in another program, and with it every deadline below.
    bool away = false;
    uint32_t returns = 0;
    uint64_t now = 0;
    { const np::NativeScope native; now = np::front::Look(st.hwnd, &away, &returns); }
    if (returns != g_small_returns) {
        g_small_returns = returns;
        // Back in the game: a smaller size is told once more (the game may have rebuilt itself for another screen).
        if (na::present::RenderScale() < 1.f || ctl::Get().phase != ctl::Phase::Idle) g_small_revalidate_display = true;
    }
    g_small_mode_now = (std::min)(static_cast<int>(na::settings::Get().j2_scale_mode.load()), 3);
    {
        const ctl::Status c = ctl::Get();
        if (!(st.request && st.request_window) && !ctl::Same(c.output, {full.w, full.h})) { // a resize under way settles first
            // First attach, or full size changed (window resized by the user, another display mode): start from what the game has.
            ctl::Reset({full.w, full.h}, {st.render.w, st.render.h}, na::present::RenderScale());
        }
    }
    // One scene sample per present: J2's selected scene colour for this frame (0x0 = UNKNOWN).
    // Fresh only: written in this frame or the previous one (OnPresent may already have advanced).
    ctl::Extent scene{};
    if (na::on12::NativeRoute()) { // DX11: the scene colour the DX11 route was handed (this frame or the one before)
        uint32_t w = 0, h = 0;
        if (na::native_d3d11::SceneSize(&w, &h)) scene = {w, h};
    } else {
        const auto js = na::j2::GetStats();
        const bool fresh = js.seen_scene_frame && js.frame_now >= js.seen_scene_frame && js.frame_now - js.seen_scene_frame <= 1;
        if (fresh) scene = {js.seen_scene_w, js.seen_scene_h};
    }
    if (scene.w && scene.h) g_small_scene_seen = true;
    ctl::Observe(scene);
    small_learn_rounding(scene);
    // Smaller-window upscaling: the judge picks the size (or the Fold) from the menu's level.
    const bool closing = small_closing();
    if (g_sw_route.load(std::memory_order_relaxed)) { // another window or monitor: a refusal met on the last one is history
        static HWND s_window = nullptr;
        static int64_t s_monitor = 0;
        static uint64_t s_look = 0;
        if (st.hwnd != s_window || now - s_look >= 1000) {
            s_look = now;
            if (const int64_t monitor = real_monitor(st.hwnd); monitor && (monitor != s_monitor || st.hwnd != s_window)) {
                if (s_window) na::native_present::small_window::PlaceChanged(now);
                s_window = st.hwnd; s_monitor = monitor;
            }
        }
    }
    const int asked_mode = g_sw_route.load(std::memory_order_relaxed) ? small_window_mode(now, scene, away) : -1;
    if (g_small_token_over.exchange(false)) g_small_token = 0; // the game got its own size back while that ask was under way
    const uint64_t taken_back = g_taken_back_at.load();
    const bool pause = taken_back && since(now, taken_back) < kTakenBackMs;
    if (taken_back && !pause) { uint64_t t = taken_back; g_taken_back_at.compare_exchange_strong(t, 0); }
    const int route_mode = (closing || pause) && asked_mode > 0 ? 0 : asked_mode;
    if (route_mode >= 0) g_small_mode_now = route_mode;
    auto carry_out = [&](const ctl::Action& a) {
        const ctl::Status c = ctl::Get();
        switch (a.kind) {
        case ctl::ActionKind::Ask:
        case ctl::ActionKind::Restore: {
            bool staged = g_staged_on.load() && a.kind == ctl::ActionKind::Ask && a.scale < 1.f && g_stage_pick.load() != g_small_pick.load();
            if (g_stage.load() != kStageNone || a.scale >= 1.f) experiments_cancel("another size is asked for");
            // The game drew its world at another size than it was told: the level goes to the Fold instead of silently staying at DLAA.
            if (a.kind == ctl::ActionKind::Restore && route_mode > 0) na::native_present::small_window::NotDrawnAtSize(now);
            if (g_small_token) np::CompleteResize(g_small_token, false, {}); // supersede the old ask's advertisement
            g_small_second_token.store(0);
            g_small_second_sent.store(0);
            g_small_refusals.store(0);
            g_small_all_sent.store(false);
            g_small_all_sent_early.store(false);
            if (g_ladder_on.load() && g_sw_route.load(std::memory_order_relaxed)) {
                if (a.kind == ctl::ActionKind::Ask && a.scale < 1.f) {
                    np::ladder::Way way;
                    { std::lock_guard<std::mutex> lock(g_ladder_m); way = g_ladder.Begin({reinterpret_cast<uint64_t>(st.hwnd), real_monitor(st.hwnd), st.mode.w != 0}); }
                    na::eventlog::Emit("small_window", "way=%s begins: %ux%u is told, fullscreen=%d", np::ladder::Name(way), a.size.w, a.size.h, st.mode.w ? 1 : 0);
                    if (way == np::ladder::Way::None) {
                        na::native_present::small_window::KeepsResizing(now);
                        g_small_token = 0;
                        ctl::Asked(0, now);
                        break;
                    }
                    staged |= way == np::ladder::Way::Staged;
                } else { std::lock_guard<std::mutex> lock(g_ladder_m); g_ladder.Stop(); }
            }
            g_small_token = staged ? np::RequestStaged({a.size.w, a.size.h}) : np::RequestRenderSize({a.size.w, a.size.h}, true, true);
            if (staged && g_small_token) {
                experiment_began(st.hwnd);
                g_stage_pick.store(g_small_pick.load());
                g_stage_contrary.store(0); g_stage_after.store(0);
                g_stage_at.store(now); g_stage_last.store(now);
                g_stage.store(kStageClient);
                na::eventlog::Emit("small_window", "staged_answers begins: only the client area is told %ux%u", a.size.w, a.size.h);
            }
            ctl::Asked(g_small_token, now);
            if (!g_small_token) { // refused by the size layer: say so once, try again in a second
                g_small_ask_after = now + 1000;
                small_note_line("ask_refused", ctl::Get());
                break;
            }
            if (g_sw_route.load(std::memory_order_relaxed)) na::native_present::small_window::Told(now, a.size.w, a.size.h, true, true);
            // What the new size needs is made while the game rebuilds itself.
            na::present::PrepareNext(st.hwnd, a.size.w, a.size.h);
            na::j2::compute_flow::PrepareNext(a.size.w, a.size.h);
            g_small_second_at.store(now + na::native_present::small_window::Limits::kSecondMessageMs);
            g_small_second_token.store(staged ? 0 : g_small_token);
            if (a.kind == ctl::ActionKind::Restore) { g_small_refused_mode = g_small_mode_now; g_small_refused_output = full; }
            small_note_line(a.kind == ctl::ActionKind::Ask ? "ask" : "restore", ctl::Get());
            break;
        }
        case ctl::ActionKind::Commit: {
            if (g_small_token) np::CompleteResize(g_small_token, true, {a.size.w, a.size.h});
            g_small_token = 0;
            g_small_second_token.store(0); // followed without it: the game hears its size now, not when that message was due
            na::present::SetRenderScale(a.scale, &na::overlay::UpscaleAtPresent, nullptr);
            // Texture detail follows the applied mode's total, including the
            // native sampler bias once. DLAA restores the menu's Texture mip bias
            // choice (automatic = total -1).
            if (g_sw_route.load(std::memory_order_relaxed)) {
                // The level carried by the window or by the Fold, or the total picked by hand; NeuralAlias switched off
                // leaves the game's own (the switch sets the level's again).
                const na::settings::Settings& detail = na::settings::Get();
                const uint32_t fold_level = detail.j2_fold_mode.load();
                if (!na::j2::Paused())
                    na::observe::SetSamplerMipBiasLive(
                        static_cast<float>(na::settings::LodBiasX100(detail, fold_level ? fold_level : na::j2::SmallLevelFor(a.scale))) / 100.f);
            } else na::observe::SetSamplerMipBiasLive(na::j2::SmallMipBias(static_cast<float>(na::settings::Get().j2_mip_bias_x100.load()) / 100.f, a.scale));
            small_note_line(a.scale < 1.f ? "applied" : "applied_native_dlaa", c);
            if (c.by_proportion)
                na::eventlog::Emit("small_window", "world_keeps_its_proportion picture=%ux%u world=%ux%u, before: picture=%ux%u world=%ux%u%s",
                                   a.size.w, a.size.h, scene.w, scene.h, c.base_canvas.w, c.base_canvas.h, c.base_scene.w, c.base_scene.h,
                                   a.scale < 1.f ? "; DLSS at Present takes the picture and needs depth, motion and jitter at the picture's size: they have the world's" : "");
            if (c.by_proportion && a.scale < 1.f && g_ladder_on.load()) na::native_present::small_window::NoDlssHere(now); // at once: no seconds of a merely stretched picture
            break;
        }
        case ctl::ActionKind::Ignored: {
            if (g_small_token) np::CompleteResize(g_small_token, false, {});
            g_small_token = 0;
            g_small_refused_mode = g_small_mode_now; g_small_refused_output = full;
            small_note_line("not_followed", c);
            break;
        }
        default: break;
        }
    };
    const int mode = route_mode >= 0 ? route_mode : (std::min)(static_cast<int>(na::settings::Get().j2_scale_mode.load()), 3); // no Ultra Performance here
    carry_out(ctl::Tick(now));
    if (away && !closing) return; // nothing is asked of a game the player is not at
    if (experiment_active()) {
        const np::SizeState is = np::GetSizeState();
        if (real_monitor(st.hwnd) != g_experiment_screen.load()) experiments_cancel("the real display changed");
        else if (g_stage.load() != kStageNone && is.request != g_small_token) experiments_cancel("a newer request");
    }
    if (g_small_all_sent_early.exchange(false)) g_small_all_sent.store(true);
    stage_messages(now);
    if (g_stage.load() == kStageScreen && since(now, g_stage_last.load()) >= kStageSilentMs) stage_over(st.hwnd, "the game stays at its own size", now);
    small_send_second(now);
    if (const uint64_t sent = g_small_second_sent.load(); sent && g_ladder_on.load() && !experiment_active() && small_size_told() &&
        ctl::Get().phase == ctl::Phase::Asked && since(now, sent) >= kWaySilentMs) {
        np::ladder::Next next;
        uint32_t asks = 0;
        { std::lock_guard<std::mutex> lock(g_ladder_m); next = g_ladder.Now() == np::ladder::Way::Display ? g_ladder.Failed() : np::ladder::Next::Go; asks = g_ladder.Asks(); }
        if (next != np::ladder::Next::Go && !(next == np::ladder::Next::Staged && stage_turn(st.hwnd, "it followed no message", asks)))
            np::small_window::KeepsResizing(now);
    }
    if (const uint64_t sent = g_small_second_sent.load(); sent && !g_ladder_on.load() && ctl::Get().phase == ctl::Phase::Asked && now - sent >= 700)
        (void)(demote_begin(st.hwnd, "it followed no message") || switch_begin(st.hwnd, "it followed no message"));
    if (g_demote_stage.load() == kDemoteWindowed && mode == 0) {
        g_demote_stage.store(kDemoteOver);
        na::eventlog::Emit("small_window", "windowed_demotion ends: full size, fullscreen is granted again; denied=%u", g_demote_denied.load());
    }
    // The game noticed the loss because it asks whether it is in fullscreen; the same answer gives it back once its picture has
    // full size again, for a game that asked for fullscreen only once. Its window is held until then: it still thinks it is in one.
    if (g_demote_stage.load() == kDemoteOver) {
        const ctl::Status back = ctl::Get();
        const bool full_again = back.phase == ctl::Phase::Idle && ctl::AtOwnSize(back);
        if (full_again || mode != 0) {
            uint32_t over = kDemoteOver;
            const bool mine = g_demote_stage.compare_exchange_strong(over, kDemoteNone);
            np::HoldGameWindow(false);
            if (mine && full_again) {
                g_demote_send.store(true);
                na::eventlog::Emit("small_window", "windowed_demotion: the game is told it is in fullscreen again");
            }
        }
    }
    if (g_switch_stage.load() == kSwitchLost && now - g_switch_at.load() >= 3000) {
        experiments_cancel("the game has not asked for fullscreen again in 3 s");
    }
    // Full size wanted and nothing of ours at work: the size is the game's. It may well be smaller than the window (its own
    // resolution setting in a borderless window), and it is neither asked for another one nor told what its window is.
    static bool s_told = false; // a size was asked for, and the game has not been brought back into step since
    const bool own_size = mode == 0 && ctl::AtOwnSize(ctl::Get()) && na::present::RenderScale() >= 1.f;
    if (g_small_token || !own_size) s_told = true;
    const bool settled_now = (s_told || np::SizeOwed()) && !g_small_second_token.load() && np::SettleHeardSize();
    // Not before the game has heard it. One that follows the display change is back before our second message is due, and
    // SettleHeardSize waits for that one: its no ended the matter here, and the mouse stayed on the smaller size for good.
    if (own_size && !g_small_token && !settled_now && !np::SizeOutOfStep()) s_told = false;
    if (settled_now) {
        const np::Size told = np::ToldSize();
        char row[160];
        snprintf(row, sizeof row, "small_window settled=%ux%u: the game had last heard another size\r\n", told.w, told.h);
        status_note(row);
    }
    if (!g_small_scene_seen) return;
    {
        // Another request (a real window resize) is pending: never ask over it. One that never
        // reached an allocation expires, so it cannot hold the changeover forever.
        const np::SizeState now_st = np::GetSizeState();
        if (now_st.request && now_st.request != g_small_token) {
            if (np::ExpireResize(5000, GetTickCount64())) status_note("mode_change window_resize_expired\r\n");
            return;
        }
    }
    if (now < g_small_ask_after) return;
    if (own_size) { g_small_revalidate_display = false; return; }
    const float f = mode > 0 ? static_cast<float>(na::scale::FractionForMode(mode)) : 1.f;
    np::Size want = small_render_for(full, static_cast<double>(f));
    if (const ctl::Extent taken = small_rounded_from({want.w, want.h}); f < 1.f && taken.w) want = {taken.w, taken.h};
    // A choice the game did not follow is not asked again for this output until the user changes it.
    if (g_small_refused_mode >= 0 && (g_small_refused_mode != mode || g_small_refused_output.w != full.w ||
                                      g_small_refused_output.h != full.h)) g_small_refused_mode = -1;
    // A game that did not come back from a smaller size is asked again, ever more rarely.
    static uint32_t s_back_tries = 0;
    static uint64_t s_back_at = 0;
    const bool left_small = mode == 0 && ctl::LeftSmall(ctl::Get());
    if (!left_small) {
        if (mode != 0) { s_back_tries = 0; s_back_at = 0; }
    } else if (!s_back_at) s_back_at = now + (std::min<uint64_t>)(1000ull << (std::min)(s_back_tries, 5u), 30000);
    const bool ask_back = left_small && now >= s_back_at;
    if (ask_back) {
        s_back_at = 0; ++s_back_tries;
        char row[160];
        snprintf(row, sizeof row, "small_window back_again=%u size=%ux%u: the game stayed at the size it was told before\r\n", s_back_tries,
                 ctl::Get().buffers.w, ctl::Get().buffers.h);
        status_note(row);
    }
    if (g_small_refused_mode == mode && !g_small_revalidate_display && !ask_back) return;
    const auto change = ctl::Choose({want.w, want.h}, f, now, g_small_revalidate_display || ask_back);
    if (change.kind == ctl::ActionKind::Ask && g_small_revalidate_display) {
        g_small_refused_mode = -1; // the old mode's timeout may have completed during Tick above
        g_small_revalidate_display = false;
    }
    carry_out(change);
}
void presenter_picture_result(na::referee::gpu::Presentation picture, bool accepted)
{
    na::game_msaa::Presented(picture.msaa_epoch, accepted && picture.submitted && !picture.stale_recording);
    if (picture.native11) {
        na::native11::ObservePresentResult(const_cast<void*>(picture.swapchain), picture.ordinal, accepted);
        if (accepted) na::native_d3d11::NoteGamePresent();
    } else {
        na::j2::NativeProbeResult(picture.swapchain, picture.ordinal, accepted);
    }
}

HRESULT presenter_present(IDXGISwapChain* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp,
                          na::on12::GraphicsApi api = na::on12::GraphicsApi::Dx12,
                          na::referee::gpu::Presentation native_receipt = {})
{
    std::unique_lock<std::mutex> lock(g_state.mutex, std::defer_lock);
    if (flags & DXGI_PRESENT_DO_NOT_WAIT) {
        if (!lock.try_lock()) return DXGI_ERROR_WAS_STILL_DRAWING;
    } else lock.lock();
    ID3D12CommandQueue* queue = nullptr;
    ComPtr<ID3D12CommandQueue> retained_queue;
    const bool dx11 = api == na::on12::GraphicsApi::Dx11; // a DX11 proxy chain: no DX12 scene path on its frames
    if (!present_prelude(sc, queue,retained_queue, nullptr, nullptr, api)) {
        // Once the game drew into an owned proxy, forwarding could show a different picture.
        return (flags & DXGI_PRESENT_DO_NOT_WAIT) ? DXGI_ERROR_WAS_STILL_DRAWING : S_OK;
    }
    na::present::PresentArgs a;
    DXGI_SWAP_CHAIN_DESC picture_desc{};
    const HRESULT picture_desc_hr = sc->GetDesc(&picture_desc);
    if (na::j2::RenderSmall() && SUCCEEDED(picture_desc_hr))
        na::native_present::ObserveWindowMode(picture_desc.OutputWindow, picture_desc.Windowed != FALSE);
    auto receipt = dx11 ? native_receipt : game_frame_boundary(queue, sc); // generated frames bypass this game-facing entry
    receipt.presenter_owned = true;
    receipt.await_result = true;
    a.picture = receipt;
    a.picture_result = &presenter_picture_result;
    if (!dx11) note_identity(sc, queue);
    fill_screen_tick(sc);
    if (na::j2::RenderSmall()) {
        const na::stall::Step step("level: following the size the game is asked for");
        small_follow_mode();
    }
    if (na::scale::SliderRouteActive()) na::scale::TickLive(na::j2::GetStats().width); // P4-4: confirm a live render-scale change
    g_present_caller.store(GetCurrentThreadId());
    g_present_queue_identity.store(reinterpret_cast<uintptr_t>(queue));
    if (!dx11) na::latency::NoteGameQueue(sc, queue);
    a.sc = sc;
    a.sync = sync;
    a.flags = flags;
    a.pp = pp;
    a.queue = queue;
    g_presented_format.store(uint32_t(picture_desc.BufferDesc.Format), std::memory_order_relaxed);
    a.color_space = static_cast<DXGI_COLOR_SPACE_TYPE>(g_color_space.load(std::memory_order_acquire));
    a.hdr = na::color::IsHdr(na::color::Classify(picture_desc.BufferDesc.Format, static_cast<DXGI_COLOR_SPACE_TYPE>(g_color_space.load(std::memory_order_acquire)))); // A60
    bool open = g_open.load(std::memory_order_acquire);
    a.menu_open = open || g_state.was_open; // closing frame still processes cursor restoration
    a.frame = dx11 ? nullptr : &presenter_frame_cb; // DX11: the native route handled the frame before Present
    a.reduced_input = dx11 ? nullptr : &presenter_reduced_input_cb;
    a.menu = &presenter_menu_cb;
    // MenuFn runs on this recording thread before the owned frame copy. A
    // Home message after this snapshot is handled next frame.
    PresenterFrameContext context{open, receipt};
    a.user = &context;
    HRESULT hr = na::present::Present(a);
    g_present_result.store(hr);
    g_present_returns.fetch_add(1);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING && !(flags & DXGI_PRESENT_DO_NOT_WAIT)) {
        // "Still drawing" is only a legal answer to a Present that asked not to wait. A game that did not ask
        // treats it as fatal (Call of Duty WWII 0bd0894b, 2026-12-02: its error box, then it closed). The frame
        // was not shown; the game is told its Present went through and carries on.
        static std::atomic<uint64_t> swallowed{0};
        const uint64_t n = swallowed.fetch_add(1) + 1;
        if (n == 1 || n % 60 == 0)
            na::eventlog::Emit("present", "a frame could not be handed to the presenter in time (%llu so far); the game is not given the 'still drawing' error it did not ask for",
                               static_cast<unsigned long long>(n));
        hr = S_OK;
    }
    return hr;
}

HANDLE STDMETHODCALLTYPE DetourGetFrameLatencyWaitableObject(IDXGISwapChain2* sc)
{
    HANDLE handle = g_orig_get_latency_object(sc);
    g_game_latency_handle.store(reinterpret_cast<uintptr_t>(handle));
    return handle; // observe exactly what the game receives; never signal/replace/close it
}

void note_menu_present_result(bool open, UINT flags, HRESULT result) {
    if (open && !(flags & DXGI_PRESENT_TEST) && result != S_OK) {
        g_menu_skips.last_present_rejection.store(result, std::memory_order_relaxed);
        g_menu_skips.present_rejected.fetch_add(1, std::memory_order_relaxed);
    }
}
thread_local bool t_native11_present = false;
bool accepted_picture(UINT flags, HRESULT result, const DXGI_PRESENT_PARAMETERS* parameters = nullptr)
{
    return result == S_OK && !(flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE)) &&
        (!parameters || (!parameters->DirtyRectsCount && !parameters->pScrollRect));
}

void acknowledge_picture(na::referee::gpu::Presentation receipt, UINT flags, HRESULT result,
                         const DXGI_PRESENT_PARAMETERS* parameters = nullptr)
{
    if (!receipt.swapchain || !receipt.await_result) return;
    const bool accepted = accepted_picture(flags, result, parameters);
    na::game_msaa::Presented(receipt.msaa_epoch, accepted && receipt.submitted && !receipt.stale_recording);
    na::j2::NativeProbeResult(receipt.swapchain, receipt.ordinal, accepted);
    na::referee::gpu::PresentResult(receipt.swapchain, receipt.ordinal, accepted);
}

na::on12::GraphicsApi presentation_api(IDXGISwapChain* chain)
{
    if (na::on12::Automatic()) return na::on12::SwapchainApi(chain);
    if (!na::on12::NativeRoute()) return na::on12::GraphicsApi::Unknown;
    // A DX11 install whose game chose DirectX 12 in its own settings: that chain takes the DX12 path, which
    // shows the stand-in back buffers the game drew into (as DX11 it was presented unwritten: a black screen).
    return na::on12::GameChainOnD3D12(chain) ? na::on12::GraphicsApi::Unknown : na::on12::GraphicsApi::Dx11;
}

struct Native11Present {
    bool outer = !t_native11_present;
    bool observed = false;
    na::native11::PresentReceipt receipt{};
    uint64_t msaa_epoch = 0;
    na::referee::gpu::Presentation Picture(IDXGISwapChain* sc) const {
        na::referee::gpu::Presentation p{receipt.ordinal, observed ? sc : nullptr, observed && receipt.EligibleForDlaa(), observed && receipt.submitted, true};
        p.owns_temporal_inputs = observed;
        p.jittered = receipt.jittered;
        p.scene = receipt.scene;
        p.stale_recording = receipt.stale_recording;
        p.msaa_epoch = msaa_epoch;
        return p;
    }
    Native11Present(IDXGISwapChain* sc, UINT flags, bool menu_by_presenter = false) {
        if (!outer) return;
        t_native11_present = true;
        if (flags & DXGI_PRESENT_TEST) return;
        uint64_t generation = 0;
        if (!na::on12::AttachNativePresentation(sc, &generation)) return;
        na::on12::NotePresentedChain(sc); // a chain made before we could take it over: the menu says why x2 cannot run
        na::native_d3d11::SyncCameraUse(); // [j2] camera, live: before this present closes the frame
        na::native11::SetScreenCheck(na::j2::Enabled() && !na::j2::Paused() &&
            na::settings::Get().referee_enabled.load(std::memory_order_relaxed),
            na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
        observed = na::native11::ObservePresent(sc, &receipt, generation);
        if (!observed && !na::native11::StoodBack()) return; // a game that is left alone still gets the menu, which says why
        if (observed && receipt.submitted && !receipt.stale_recording) msaa_epoch = na::game_msaa::Submission();
        std::lock_guard<std::mutex> lock(g_state.mutex);
        ComPtr<ID3D12CommandQueue> retained;
        ID3D12CommandQueue* queue = nullptr;
        const bool ready = present_prelude(sc, queue, retained, nullptr, nullptr, na::on12::GraphicsApi::Dx11, generation);
        using na::native_d3d11::PresentPicture;
        // The Referee and evaluator need the game picture. The diagnostic
        // burst separately saves the composed frame, including our own menu.
        if (observed) na::native_d3d11::CapturePresent(sc, queue, receipt, PresentPicture::Game, menu_by_presenter);
        if (ready && !menu_by_presenter)
            menu_step(sc, queue, g_open.load(std::memory_order_acquire), nullptr, Picture(sc));
        // With the presenter, its own full-size picture is saved instead (presenter_menu_cb).
        if (observed && !menu_by_presenter) na::native_d3d11::CapturePresent(sc, queue, receipt, PresentPicture::WithHome);
    }
    void Complete(IDXGISwapChain* chain, UINT flags, HRESULT result, const DXGI_PRESENT_PARAMETERS* parameters = nullptr)
    {
        if (!observed) return;
        const bool accepted = accepted_picture(flags, result, parameters);
        na::game_msaa::Presented(msaa_epoch, accepted);
        na::native11::ObservePresentResult(chain, receipt.ordinal, accepted);
        if (accepted) na::native_d3d11::NoteGamePresent();
        na::referee::gpu::PresentResult(chain, receipt.ordinal, accepted);
    }
    ~Native11Present() { if (outer) t_native11_present = false; }
};

// A DX11 proxy chain the presenter serves (live Frame Generation): the HUD-free picture is wanted while x2 is on.
bool dx11_served(IDXGISwapChain* sc, UINT flags)
{
    if ((flags & DXGI_PRESENT_TEST) || !na::on12::NativeProxy(sc)) return false;
    const bool live = na::present::LiveFrameGeneration();
    // Wanted by Frame Generation (its back buffer) and by Neural Rendering (it works on the picture without the interface).
    // Neural Rendering wants it only while it can run: switched on, strength above zero and NVIDIA's file present
    // (the same test presenter.cpp NeuralRendering starts with). The switch alone kept up to eight full-screen
    // copies a frame going for a picture nothing read.
    // And by the smaller window while the game draws small: DLSS is given the picture without the interface, and the
    // interface is laid over the full-size result (native_d3d11 PresentUpscale).
    const bool drawn_small = na::j2::RenderSmall() && na::present::GetStats().scaled_w != 0;
    const bool wanted = (live && (na::settings::Get().fg_enabled.load(std::memory_order_relaxed) != 0 ||
                                  (na::nr::Requested(na::settings::Get()) && na::nr::HasRuntime()))) || drawn_small;
    // Wanting it only for the smaller window is given back when the game draws its whole screen again.
    static std::atomic<bool> s_for_small{false};
    if (live || drawn_small) na::native11::hud_free::SetWanted(wanted);
    else if (s_for_small.load(std::memory_order_relaxed)) na::native11::hud_free::SetWanted(false);
    s_for_small.store(drawn_small && !live, std::memory_order_relaxed);
    if (!live && na::settings::Get().nr_enabled.load(std::memory_order_relaxed))
        na::nr::NoteWaiting("Neural Rendering needs NeuralAlias's own presentation, which is not active for this game's picture.");
    // Render-small (the smaller window): the presenter owns the full-size picture the small one is upscaled into,
    // and draws the Home menu on it afterwards.
    return (live || na::j2::RenderSmall()) && na::present::Enabled();
}

// NVIDIA Reflex for every DX11 and DX12 game (latency/present_timed.hpp): the real and generated markers
// wrap DXGI, including on the worker. The driver wait runs once at the end of the outer game hook
// (the object lives for the whole hook). The presenter's own presents are not the game's frames.
// Stall watch (core/stall_watch.hpp): a Present or a command submission that held a game thread
// for a quarter of a second or more is written to the log with the step that took the time.
// It only observes.
struct StallFrame {
    explicit StallFrame(const char* where) { na::stall::Enter(where); }
    ~StallFrame()
    {
        na::stall::Report r;
        if (na::stall::Leave(r))
            na::eventlog::Emit("stall", "state=returned where=%s held_ms=%llu slowest_step=\"%s\" step_ms=%llu why=\"a game thread was held inside NeuralAlias; the named step took the largest share\"",
                               r.where, static_cast<unsigned long long>(r.total_ms), r.slowest, static_cast<unsigned long long>(r.slowest_ms));
    }
};
// The game thread's own work per frame: from the moment our Present hook returned to the game to the moment the game
// calls Present again. The time inside Present (the display's wait under V-Sync, a full flip queue) and our own waits
// before returning (Reflex's sleep, the pacer: ReflexFrame is destroyed before this) are left out. The smaller
// window's judge compares this at the refresh cap, where frame rates say nothing (rule c). A gap over a second
// (loading, a pause, the window in the background) is no frame's work.
struct GameWorkClock {
    bool counted = false;
    explicit GameWorkClock(UINT flags)
    {
        if (na::present::IsPresentThread() || (flags & DXGI_PRESENT_TEST)) return;
        counted = true;
        const uint64_t now = qpc_us(), exit = g_game_exit_us.load(std::memory_order_relaxed);
        g_game_work_us.store(exit && now > exit && now - exit < 1000000 ? static_cast<uint32_t>(now - exit) : 0u, std::memory_order_relaxed);
    }
    ~GameWorkClock() { if (counted) g_game_exit_us.store(qpc_us(), std::memory_order_relaxed); }
    GameWorkClock(const GameWorkClock&) = delete;
    GameWorkClock& operator=(const GameWorkClock&) = delete;
};
struct ReflexFrame {
    bool counted = false;
    na::latency::PresentToken token;
    ReflexFrame(IDXGISwapChain* sc, UINT flags)
    {
        if (na::present::IsPresentThread()) return;
        counted = true;
        const na::stall::Step step("latency: the graphics driver's own calls before the picture is shown");
        token = na::latency::GamePresentBegin(sc, flags, g_open.load(std::memory_order_acquire));
    }
    ~ReflexFrame()
    {
        if (!counted) return;
        const na::stall::Step step("latency: the wait before the game's next frame");
        na::latency::GamePresentEnd(token);
    }
    ReflexFrame(const ReflexFrame&) = delete;
    ReflexFrame& operator=(const ReflexFrame&) = delete;
};

HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    const DemoteSend demotion; // first here, so after everything of ours at the end
    na::native_present::gate::NotePresent();
    na::native_present::gate::NoteLevel(na::settings::Get().level_window_asked.load(std::memory_order_relaxed)); // level window test only
    StallFrame stall_frame("present");
    GameWorkClock work_clock(flags); // before ReflexFrame: its exit time includes Reflex's sleep
    ReflexFrame reflex(sc, flags);
    if (!na::present::IsPresentThread()) stretch::Note(sc, flags); // is Windows enlarging this picture afterwards?
    const auto api = presentation_api(sc);
    if (api == na::on12::GraphicsApi::Dx11On12) return na::latency::DirectPresent(sc, [&] { return g_orig_present(sc, sync, flags); });
    if (api == na::on12::GraphicsApi::Dx11) {
        // DX11 proxy chain: the game's picture into the real D3D12 buffer first (or into the presenter's
        // buffer when the presenter serves the chain: live Frame Generation); the Home menu then draws on
        // that D3D12 picture as it does for a DX12 game.
        const bool served = dx11_served(sc, flags);
        na::stall::Step hand_step("DX11: the game's picture handed over to the D3D12 screen");
        na::on12::BeforePresent(sc, flags);
        hand_step.End();
        na::stall::Step scene_step("DX11: NeuralAlias work before the picture is shown");
        Native11Present frame(sc, flags, served);
        scene_step.End();
        const uint64_t tp = qpc_us();
        HRESULT hr;
        na::native11::PresentClockBegin(); // processor stopwatch (native11_cpu_frame_split) on the proxy route
        if (served) { hr = presenter_present(sc, sync, flags, nullptr, na::on12::GraphicsApi::Dx11, frame.Picture(sc)); na::on12::AfterPresenterFrame(sc); }
        else { const na::present::ScreenSyncScope ours(sc, sync, flags); hr = na::latency::DirectPresent(sc, [&] { return g_orig_present(sc, ours.sync, ours.flags); }); } // our own V-Sync
        na::native11::PresentClockEnd();
        na::on12::AfterPresent(sc, flags, qpc_us() - tp);
        if (!served) frame.Complete(sc, flags, hr);
        return hr;
    }
    if (na::present::IsPresentThread()) return na::latency::DirectPresent(sc, [&] { return g_orig_present(sc, sync, flags); }); // never re-entered by design; safety
    na::observe::RefreshReadFilter(); // no observer lock is held here; cheap unless the scene colour or its copies changed
    if (!(flags & DXGI_PRESENT_TEST)) { g_native_game_presents.fetch_add(1, std::memory_order_acq_rel); na::observe::CpuSplitPicture(); }
    na::dlss::ReleaseIfDeviceRemoved(); // G2-004: never pin a removed device across the game's recovery
    na::on12::BeforePresent(sc, flags); // DX11 bridge: the game's picture reaches the D3D12 chain as an observed copy
    if (!(flags & DXGI_PRESENT_TEST) && na::present::Proxied(sc)) {
        // Discovery must see the game's Present here too: without it, its frame never ends (scores add up
        // from boot) and the swapchain size stays unknown, so after a render-size change a shadow map won
        // the depth pick and the scene was never found again (Anno, 2026-11-03).
        const auto observed = na::observe::PresentBegin(sc);
        const uint64_t tp = qpc_us();
        const HRESULT result = presenter_present(sc, sync, flags, nullptr);
        na::on12::AfterPresent(sc, flags, qpc_us() - tp);
        na::observe::PresentEnd(observed, sync, flags, result);
        return result;
    }
    const auto observed = na::observe::PresentBegin(sc);
    na::nr::trace::Record("present_begin",sc);
    const bool menu_open = g_open.load(std::memory_order_acquire);
    const uint64_t t0 = qpc_us();
    ComPtr<ID3D12CommandQueue> after_present;
    na::referee::gpu::Presentation witness;
    na::stall::Step work_step("NeuralAlias work before the picture is shown (menu, hand-over to the screen)");
    if (!(flags & DXGI_PRESENT_TEST)) on_present(sc, nullptr, &after_present, &witness);
    work_step.End();
    const uint64_t t1 = qpc_us();
    na::stall::Step show_step("the game's own present call (driver and display)");
    const na::present::ScreenSyncScope ours(sc, sync, flags); // our own V-Sync (fg/our-own-screen-sync)
    const HRESULT result = na::latency::DirectPresent(sc, [&] { return g_orig_present(sc, ours.sync, ours.flags); });
    show_step.End();
    const uint64_t t2 = qpc_us();
    acknowledge_picture(witness, flags, result);
    finish_deferred_present(sc, after_present.Get());
    note_present_timing(menu_open, (t1 - t0) + (after_present ? qpc_us() - t2 : 0), t2 - t1);
    na::on12::AfterPresent(sc, flags, t2 - t1);
    note_menu_present_result(menu_open, flags, result);
    na::nr::trace::Record("present_end",sc,nullptr,0,0,result);
    na::observe::PresentEnd(observed,sync,flags,result);
    return result;
}
HRESULT STDMETHODCALLTYPE DetourPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                         const DXGI_PRESENT_PARAMETERS* pp)
{
    const DemoteSend demotion;
    na::native_present::gate::NotePresent();
    na::native_present::gate::NoteLevel(na::settings::Get().level_window_asked.load(std::memory_order_relaxed)); // level window test only
    StallFrame stall_frame("present");
    GameWorkClock work_clock(flags); // before ReflexFrame: its exit time includes Reflex's sleep
    ReflexFrame reflex(sc, flags);
    if (!na::present::IsPresentThread()) stretch::Note(sc, flags); // is Windows enlarging this picture afterwards?
    const auto api = presentation_api(sc);
    if (api == na::on12::GraphicsApi::Dx11On12) return na::latency::DirectPresent(sc, [&] { return g_orig_present1(sc, sync, flags, pp); });
    if (api == na::on12::GraphicsApi::Dx11) {
        const bool served = dx11_served(sc, flags);
        na::stall::Step hand_step("DX11: the game's picture handed over to the D3D12 screen"); // DX11 proxy chain (see DetourPresent)
        na::on12::BeforePresent(sc, flags);
        hand_step.End();
        na::stall::Step scene_step("DX11: NeuralAlias work before the picture is shown");
        Native11Present frame(sc, flags, served);
        scene_step.End();
        const uint64_t tp = qpc_us();
        HRESULT hr;
        na::native11::PresentClockBegin(); // processor stopwatch on the proxy route
        if (served) { hr = presenter_present(sc, sync, flags, pp, na::on12::GraphicsApi::Dx11, frame.Picture(sc)); na::on12::AfterPresenterFrame(sc); }
        else { const na::present::ScreenSyncScope ours(sc, sync, flags); hr = na::latency::DirectPresent(sc, [&] { return g_orig_present1(sc, ours.sync, ours.flags, pp); }); } // our own V-Sync
        na::native11::PresentClockEnd();
        na::on12::AfterPresent(sc, flags, qpc_us() - tp);
        if (!served) frame.Complete(sc, flags, hr, pp);
        return hr;
    }
    if (na::present::IsPresentThread()) return na::latency::DirectPresent(sc, [&] { return g_orig_present1(sc, sync, flags, pp); });
    na::observe::RefreshReadFilter(); // no observer lock is held here; cheap unless the scene colour or its copies changed
    if (!(flags & DXGI_PRESENT_TEST)) { g_native_game_presents.fetch_add(1, std::memory_order_acq_rel); na::observe::CpuSplitPicture(); }
    na::dlss::ReleaseIfDeviceRemoved(); // G2-004: never pin a removed device across the game's recovery
    na::on12::BeforePresent(sc, flags); // DX11 bridge: the game's picture reaches the D3D12 chain as an observed copy
    if (!(flags & DXGI_PRESENT_TEST) && na::present::Proxied(sc)) {
        // Discovery must see the game's Present here too: without it, its frame never ends (scores add up
        // from boot) and the swapchain size stays unknown, so after a render-size change a shadow map won
        // the depth pick and the scene was never found again (Anno, 2026-11-03).
        const auto observed = na::observe::PresentBegin(sc);
        const uint64_t tp = qpc_us();
        const HRESULT result = presenter_present(sc, sync, flags, pp);
        na::on12::AfterPresent(sc, flags, qpc_us() - tp);
        na::observe::PresentEnd(observed, sync, flags, result);
        return result;
    }
    const auto observed = na::observe::PresentBegin(sc);
    na::nr::trace::Record("present1_begin",sc);
    const bool menu_open = g_open.load(std::memory_order_acquire);
    ComPtr<ID3D12CommandQueue> after_present;
    na::referee::gpu::Presentation witness;
    na::stall::Step work_step("NeuralAlias work before the picture is shown (menu, hand-over to the screen)");
    if (!(flags & DXGI_PRESENT_TEST)) on_present(sc, nullptr, &after_present, &witness);
    work_step.End();
    const uint64_t t1 = qpc_us();
    na::stall::Step show_step("the game's own present call (driver and display)");
    const na::present::ScreenSyncScope ours(sc, sync, flags); // our own V-Sync (fg/our-own-screen-sync)
    const HRESULT result = na::latency::DirectPresent(sc, [&] { return g_orig_present1(sc, ours.sync, ours.flags, pp); });
    show_step.End();
    const uint64_t t2 = qpc_us();
    acknowledge_picture(witness, flags, result, pp);
    finish_deferred_present(sc, after_present.Get());
    na::on12::AfterPresent(sc, flags, t2 - t1);
    note_menu_present_result(menu_open, flags, result);
    na::nr::trace::Record("present1_end",sc,nullptr,0,0,result);
    na::observe::PresentEnd(observed,sync,flags,result);
    return result;
}
HRESULT STDMETHODCALLTYPE DetourGetBuffer(IDXGISwapChain* sc, UINT index, REFIID riid, void** out)
{
    HRESULT hr = S_OK;
    // DX11 bridge: a D3D11 interface asked of a translated chain is the game's virtual back buffer.
    if (sc != g_state.dummy_swapchain_identity && na::on12::HandleGetBuffer(sc, index, riid, out, &hr)) return hr;
    if (!t_native_buffer_read && sc != g_state.dummy_swapchain_identity && na::present::HandleGetBuffer(sc, index, riid, out, &hr)) return hr;
    return g_orig_get_buffer(sc, index, riid, out);
}
using GetDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, REFIID, void**);
GetDeviceFn g_orig_get_device = nullptr;
HRESULT STDMETHODCALLTYPE DetourGetDevice(IDXGISwapChain* sc, REFIID riid, void** out)
{
    const HRESULT hr = g_orig_get_device(sc, riid, out);
    if (FAILED(hr) && out && na::on12::HandleGetDevice(sc, riid, out)) return S_OK; // the game's D3D11 device
    return hr;
}
UINT STDMETHODCALLTYPE DetourGetCurrentBackBufferIndex(IDXGISwapChain3* sc)
{
    UINT idx = 0;
    if (!t_native_buffer_read && na::present::HandleGetIndex(sc, &idx)) return idx;
    return g_orig_get_index(sc);
}
// A62: a game that paces itself with the frame-latency waitable object would
// be starved by the presenter's extra presents (each consumes a slot). With
// the presenter on, the real chain gets room for the generated pictures; the
// game is told the value it asked for.
HRESULT STDMETHODCALLTYPE DetourSetMaximumFrameLatency(IDXGISwapChain2* sc, UINT n)
{
    // A63: the game's value is applied unchanged; the presenter raises it only
    // while generating (game value + count) and lowers it back afterwards.
    // A76: never lower the real chain below what the presenter already
    // applied (lowering starved the game's waitable object: session 14 freeze).
    UINT apply = n;
    if (sc != g_state.dummy_swapchain_identity && na::present::Enabled()) {
        UINT floor_n = na::present::LatencyFloor(sc);
        if (floor_n > apply) apply = floor_n;
    }
    HRESULT hr = g_orig_set_max_latency(sc, apply);
    if (SUCCEEDED(hr) && sc != g_state.dummy_swapchain_identity && na::present::Enabled()) {
        g_game_max_latency.store(n, std::memory_order_relaxed);
        na::present::NoteGameLatency(sc, n);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourGetMaximumFrameLatency(IDXGISwapChain2* sc, UINT* out)
{
    HRESULT hr = g_orig_get_max_latency(sc, out);
    UINT asked = g_game_max_latency.load(std::memory_order_relaxed);
    if (!asked && sc != g_state.dummy_swapchain_identity && na::present::Enabled()) asked = na::present::UntouchedLatency(sc);
    if (SUCCEEDED(hr) && out && asked && sc != g_state.dummy_swapchain_identity && na::present::Enabled()) *out = asked;
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourSetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE cs)
{
    HRESULT hr = g_orig_set_color_space(sc, cs);
    if(SUCCEEDED(hr)) {std::lock_guard<std::mutex> lock(g_swap_queue_m);
        const void* shown = g_shown_chain.load(std::memory_order_acquire);
        if (sc != g_state.dummy_swapchain_identity && (!shown || shown == sc)) g_color_space.store(static_cast<int>(cs), std::memory_order_release);
        for(auto& binding:g_swap_queues)if(binding.sc==sc)binding.color_space=cs;
    }
    return hr;
}
// A71 (the team B-007): a chain the game let go of. Forget it at once so the
// next Present (from a replacement chain on the same window) initialises
// immediately instead of after the 2 s silence rule.
void on_chain_gone(IDXGISwapChain* sc)
{
    g_chain_gone.fetch_add(1, std::memory_order_relaxed);
    na::present::ForgetChain(sc);
    { pretended_fullscreen_ended(); na::native_present::ClearFullscreenMode(sc); }
    {std::lock_guard<std::mutex> lock(g_swap_queue_m);for(auto& binding:g_swap_queues)if(binding.sc==sc)binding={};}
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (g_state.swapchain != sc) return;
    release_buffers_locked();
    // A chain's destruction is not completion of injected draw submissions.
    // Keep their slot receipts and renderer objects until completion; the next
    // chain can reuse them or rebuild them through ensure_buffers_locked.
    g_state.swapchain = nullptr;
    adopt_chain(nullptr);
    g_state.last_present.QuadPart = 0;
    // The colour space belongs to the chain that was just destroyed. A game that leaves HDR by
    // making a new chain, without calling SetColorSpace1 again, was still read as HDR10 (wrong menu
    // brightness, wrong colour handling in Frame Generation and Neural Rendering). The next chain
    // starts as "not said"; its own SetColorSpace1 sets it again.
    g_color_space.store(DXGI_COLOR_SPACE_CUSTOM, std::memory_order_release);
}
// IUnknown::Release on the game's swap chain. The count the ORIGINAL returns
// tells who is left: 0 = destroyed (we held nothing); HeldReferences(sc) = only
// the presenter's own reference remains, so it is dropped here and now, on
// the game's thread, and the game sees 0 as it should. Our own Release calls
// made inside that teardown carry t_in_our_release and pass straight through.
ULONG STDMETHODCALLTYPE DetourRelease(IUnknown* obj)
{
    if (t_in_our_release || na::present::InTeardownRelease() || !obj || obj == g_state.dummy_swapchain_identity) return g_orig_release(obj);
    auto* sc = static_cast<IDXGISwapChain*>(obj);
    if (na::present::OnPresentThread()) { // Windows' own reference of a Present we make: never a teardown from here
        const ULONG left = g_orig_release(obj);
        const uint32_t ours = left ? na::present::HeldReferences(sc) : 0;
        if (ours && left == ours) na::present::NoteLetGoOnPresentThread(sc);
        return left;
    }
    if (na::on12::IsTranslated(sc)) { // our copies may still run on the chain's buffers
        obj->AddRef();
        if (g_orig_release(obj) == 1) na::on12::BeforeFinalRelease(sc);
    }
    ULONG n = g_orig_release(obj);
    if (n == 0) {
        na::on12::ForgetSwapChain(sc);
        on_chain_gone(sc);
        return 0;
    }
    uint32_t held = na::present::HeldReferences(sc);
    if (held && n == held) {
        t_in_our_release = true;
        bool released = na::present::ReleaseChain(sc);
        t_in_our_release = false;
        if (released) {
            on_chain_gone(sc);
            return 0;
        }
    }
    return n;
}
// Render-small: every fullscreen switch the game asks for is logged (one mechanism for all
// window modes; the event shows whether exclusive fullscreen ever needs its own handling).
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
SetFullscreenStateFn g_orig_set_fullscreen = nullptr;
// Keep the original window state on its owning swap chain. Secondary chains
// must neither inherit fullscreen nor restore another window's rectangle.
constexpr GUID kBorderlessState = {0x2d57dc1b, 0x1803, 0x45d3, {0x9b,0x04,0xe3,0x20,0x8f,0x16,0x74,0xcc}};
struct BorderlessState { HWND window; LONG_PTR style; RECT rect; };
bool borderless_fullscreen(IDXGISwapChain* sc)
{
    BorderlessState state{};
    UINT size = sizeof state;
    return SUCCEEDED(sc->GetPrivateData(kBorderlessState, &size, &state)) && state.window;
}
bool gate_cover_monitor(IDXGISwapChain* sc, HWND w, bool on, IDXGIOutput* output)
{
    if (!w || !IsWindow(w)) return false;
    const na::native_present::NativeScope native;
    if (!on && g_gate_cover_sticky) { // our own cover (window at the told size): the game leaving fullscreen keeps it
        g_gate_game_fullscreen.store(false);
        if (na::native_present::gate::Active()) na::native_present::gate::SetFakeFullscreen(false);
        na::eventlog::Emit("fullscreen_gate", "set_fullscreen want=0 kept_windowed=1 cover_kept=1");
        return true;
    }
    BorderlessState state{};
    UINT size = sizeof state;
    const bool saved = SUCCEEDED(sc->GetPrivateData(kBorderlessState, &size, &state)) && state.window == w;
    if (!on && !saved) return false;
    const LONG_PTR before = GetWindowLongPtrW(w, GWL_STYLE);
    if (!saved) {
        state.window = w;
        state.style = before;
        if (!GetWindowRect(w, &state.rect)) return false;
    }
    RECT target = state.rect;
    if (on) {
        DXGI_OUTPUT_DESC d{};
        HMONITOR monitor = output && SUCCEEDED(output->GetDesc(&d)) ? d.Monitor : MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{}; mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(monitor, &mi)) return false;
        target = mi.rcMonitor;
        if (!saved && FAILED(sc->SetPrivateData(kBorderlessState, sizeof state, &state))) return false;
        if (IsIconic(w)) ShowWindowAsync(w, SW_RESTORE);
    }
    // Told before the window moves: the messages Windows sends for the move already carry the mode's size.
    if (!on) { pretended_fullscreen_ended(); na::native_present::ClearFullscreenMode(sc); }
    else if (!saved && na::j2::RenderSmall()) {
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(sc->GetDesc(&d)))
            small_set_fullscreen_mode(sc, w, small_fullscreen_mode(sc, output, d.BufferDesc.Width, d.BufferDesc.Height, d.Flags, d.BufferDesc.Format), "fullscreen");
    }
    const LONG_PTR style = on ? (before & ~LONG_PTR(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZE)) | WS_POPUP : state.style;
    SetLastError(0);
    const bool styled = SetWindowLongPtrW(w, GWL_STYLE, style) != 0 || GetLastError() == 0;
    if (!styled || !SetWindowPos(w, HWND_TOP, target.left, target.top, target.right - target.left,
                                 target.bottom - target.top, SWP_FRAMECHANGED | SWP_NOACTIVATE |
                                 SWP_ASYNCWINDOWPOS | (on ? 0u : SWP_NOZORDER))) {
        if (styled) SetWindowLongPtrW(w, GWL_STYLE, before);
        if (!saved) { sc->SetPrivateData(kBorderlessState, 0, nullptr); { pretended_fullscreen_ended(); na::native_present::ClearFullscreenMode(sc); } }
        return false;
    }
    if (!on) sc->SetPrivateData(kBorderlessState, 0, nullptr);
    g_gate_covered.store(on);
    if (na::native_present::gate::Active()) na::native_present::gate::SetFakeFullscreen(on);
    na::eventlog::Emit("fullscreen_gate", "set_fullscreen want=%d kept_windowed=1 window=%ldx%ld",
                       on ? 1 : 0, target.right - target.left, target.bottom - target.top);
    return true;
}
// Gate test: a covered window the game shrank by itself goes back over its monitor (window thread).
void gate_recover_window(HWND w)
{
    if (!w || !IsWindow(w)) return;
    const na::native_present::NativeScope native;
    MONITORINFO mi{}; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return;
    const LONG_PTR before = GetWindowLongPtrW(w, GWL_STYLE);
    SetWindowLongPtrW(w, GWL_STYLE, (before & ~LONG_PTR(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZE)) | WS_POPUP);
    SetWindowPos(w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}
HRESULT STDMETHODCALLTYPE DetourSetFullscreenState(IDXGISwapChain* sc, BOOL fullscreen, IDXGIOutput* target)
{
    const bool game = na::native_present::GameCaller(_ReturnAddress());
    if (game && g_demote_stage.load() == kDemoteWindowed) {
        if (!fullscreen) return S_OK; // it is in a window already, as far as it knows
        namespace rf = na::native_present::refusal;
        const rf::Proof proof = refusal_proof(_ReturnAddress());
        const bool followed = demote_followed();
        rf::Answer answer;
        {
            std::lock_guard<std::mutex> lock(g_refusal_m);
            answer = g_refusal.Asked(proof, followed, pictures_shown(), na::native_present::front::Now());
        }
        if (answer == rf::Answer::No) {
            const uint32_t n = ++g_demote_denied;
            if (n <= 2 || !(n & (n - 1))) na::eventlog::Emit("small_window", "windowed_demotion: SetFullscreenState(1) answered not now, its window stays; times=%u proof=%s", n, rf::Name(proof));
            return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        }
        demote_give_back(proof == rf::Proof::Unknown ? "the game asks for its fullscreen, and nothing says that it can take a no" : "the game asks for its fullscreen again and again");
        // granted below, as if nothing had been
    }
    if (game && use_borderless() && (fullscreen || !target)) {
        DXGI_SWAP_CHAIN_DESC d{};
        const na::native_present::NativeScope native;
        if (SUCCEEDED(sc->GetDesc(&d)) && d.Windowed &&
            gate_cover_monitor(sc, d.OutputWindow, fullscreen != FALSE, target)) {
            g_gate_game_fullscreen.store(fullscreen != FALSE);
            if (g_demote_stage.exchange(kDemoteNone) == kDemoteOver) na::native_present::HoldGameWindow(false);
            if (!fullscreen) g_switch_stage.store(kSwitchNone);
            else if (uint32_t lost = kSwitchLost; g_switch_stage.compare_exchange_strong(lost, kSwitchRegained)) {
                const bool sent = na::native_present::TellScreenAgain();
                na::eventlog::Emit("small_window", "monitor_switch: the game has fullscreen again, screen=%ux%u messages=%d",
                                   na::native_present::ToldSize().w, na::native_present::ToldSize().h, sent ? 1 : 0);
            }
            return S_OK;
        }
    }
    const HRESULT hr = g_orig_set_fullscreen(sc, fullscreen, target);
    BOOL now = FALSE;
    { const na::native_present::NativeScope native; ComPtr<IDXGIOutput> o; sc->GetFullscreenState(&now, &o); }
    na::eventlog::Emit("swapchain", "set_fullscreen want=%d target=%p hr=0x%08lx now=%d caller=%s advertised=%ux%u",
        fullscreen ? 1 : 0, static_cast<void*>(target), static_cast<unsigned long>(hr), now ? 1 : 0, game ? "game" : "other",
        na::native_present::ToldSize().w, na::native_present::ToldSize().h);
    return hr;
}
using GetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
GetFullscreenStateFn g_orig_get_fullscreen = nullptr;
HRESULT STDMETHODCALLTYPE DetourGetFullscreenState(IDXGISwapChain* sc, BOOL* fullscreen, IDXGIOutput** target)
{
    const HRESULT hr = g_orig_get_fullscreen(sc, fullscreen, target);
    if (SUCCEEDED(hr) && fullscreen && na::native_present::GameCaller(_ReturnAddress())) demote_questioned(_ReturnAddress());
    if (SUCCEEDED(hr) && fullscreen && use_borderless() && game_told_fullscreen(sc) &&
        na::native_present::GameCaller(_ReturnAddress())) {
        *fullscreen = TRUE;
        if (target && !*target) { const na::native_present::NativeScope native; sc->GetContainingOutput(target); }
    }
    if (const void* caller = _ReturnAddress(); SUCCEEDED(hr) && fullscreen && na::native_present::GameCaller(caller))
        na::native_present::NoteFullscreenAnswer(caller, *fullscreen != FALSE);
    return hr;
}
using GetFullscreenDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*);
GetFullscreenDescFn g_orig_get_fullscreen_desc = nullptr;
HRESULT STDMETHODCALLTYPE DetourGetFullscreenDesc(IDXGISwapChain1* sc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc)
{
    const HRESULT hr = g_orig_get_fullscreen_desc(sc, desc);
    if (SUCCEEDED(hr) && desc && na::native_present::GameCaller(_ReturnAddress())) demote_questioned(_ReturnAddress());
    if (SUCCEEDED(hr) && desc && na::native_present::GameCaller(_ReturnAddress()) && game_told_fullscreen(sc)) // as GetFullscreenState
        desc->Windowed = FALSE;
    return hr;
}
HRESULT STDMETHODCALLTYPE DetourResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* requested)
{
    if (requested && na::native_present::GameCaller(_ReturnAddress())) {
        DXGI_SWAP_CHAIN_DESC desc{};
        HRESULT hr;
        { const na::native_present::NativeScope native;
          hr = sc->GetDesc(&desc); }
        DXGI_MODE_DESC physical = *requested;
        if (SUCCEEDED(hr) && na::native_present::gate::Borderless() && borderless_fullscreen(sc)) {
            // The desktop keeps its mode; the game is told the one it asked for, as if the display had changed to it.
            if (g_demote_stage.load() != kDemoteNone) return S_OK; // a window that stays as it is
            if (g_switch_stage.load() != kSwitchNone && small_size_told()) {
                // The screen it was moved to has no larger mode: the closest one is the size it is told.
                na::eventlog::Emit("small_window", "monitor_switch: resize_target asked=%ux%u, the closest mode of the new screen is %ux%u", requested->Width, requested->Height,
                                   na::native_present::ToldSize().w, na::native_present::ToldSize().h);
                (void)na::native_present::SendSizeNow(); // the call has no way to answer the mode chosen: Windows says it with the window's size
                return S_OK;
            }
            if (na::j2::RenderSmall()) {
                const auto meant = na::native_present::MeantMode({requested->Width, requested->Height});
                small_set_fullscreen_mode(sc, desc.OutputWindow, small_fullscreen_mode(sc, nullptr, meant.w, meant.h, desc.Flags, desc.BufferDesc.Format), "resize_target");
            }
            return S_OK;
        }
        if (SUCCEEDED(hr) && na::native_present::RewriteResizeTarget(desc.OutputWindow, &physical)) {
            na::eventlog::Emit("virtual_screen", "resize_target game=%ux%u physical=%ux%u", requested->Width, requested->Height,
                               physical.Width, physical.Height);
            return g_orig_resize_target(sc, &physical);
        }
    }
    return g_orig_resize_target(sc, requested);
}
// Asks one part of ours to let go of the game's buffers. A refusal leaves that part unchanged, so asking again is safe.
template <class Release>
bool let_go_for_resize(const char* part, Release release)
{
    const ULONGLONG began = GetTickCount64();
    for (uint32_t tries = 1;; ++tries) {
        const ULONGLONG at = GetTickCount64();
        const bool done = release();
        const ULONGLONG now = GetTickCount64();
        if (done) {
            if (tries > 1) na::eventlog::Emit("resize_waited", "%s let go of the game's buffers after %llu ms (%u waits): the graphics card was that far behind", part, static_cast<unsigned long long>(now - began), tries);
            return true;
        }
        if (na::native_present::ResizePatience::Again(now - at, now - began)) continue;
        na::eventlog::Emit("resize_refused", "the game's ResizeBuffers got DXGI_ERROR_INVALID_CALL from us: %s did not let go in %llu ms (%u tries, last one %llu ms; a short one = device lost or a failed submission)",
            part, static_cast<unsigned long long>(now - began), tries, static_cast<unsigned long long>(now - at));
        return false;
    }
}
// The size the game asks for; 0 when it is none of ours to follow.
uint64_t resize_asked(UINT w, UINT h)
{
    if (!w || !h) { // "as large as my window": the size the game is told
        const auto st = na::native_present::GetSizeState();
        if (!st.enabled) return 0;
        const auto told = na::native_present::ToldSize();
        w = told.w; h = told.h;
    }
    return w < 256 || h < 256 ? 0 : uint64_t(w) << 32 | h; // under 256: our own check windows
}
std::atomic<uint64_t> g_followed_size{0};
// Before the buffers change: see LetGoForResize of each route. The game stands still for the change anyway.
void make_room_for_resize(bool dx11, UINT asked_w, UINT asked_h)
{
    if (!dx11) na::j2::late_overlays12::LetGoForResize(); // it may hold the screen's own picture
    const uint64_t now = resize_asked(asked_w, asked_h);
    const UINT w = UINT(now >> 32), h = UINT(now);
    if (!now || g_followed_size.load(std::memory_order_relaxed) == now || na::memory_watch::RoomForFullSize(uint64_t(w) * h)) return;
    const auto size = na::native_present::GetSizeState();
    if (size.output.w == w && size.output.h == h) na::present::KeepNoFullSize();
    if (dx11) na::native_d3d11::LetGoForResize();
    else na::j2::LetGoForResize();
    na::j2::compute_flow::ScreenSizeChanged(w, h);
    na::j2::compute_flow::WaitFreed(150);
}
// A game's screen buffers took another size: DLSS of the size before is over (dlss::ScreenSizeChanged).
void dlss_follow_resize(UINT asked_w, UINT asked_h)
{
    const uint64_t now = resize_asked(asked_w, asked_h);
    const UINT w = UINT(now >> 32), h = UINT(now);
    if (!now || g_followed_size.exchange(now, std::memory_order_relaxed) == now) return;
    na::door::OpenAll(); // what failed at the size before has not failed at this one (core/door.hpp)
    na::j2::compute_flow::ScreenSizeChanged(w, h);
    na::dlss::ScreenSizeChanged(w, h);
}
HRESULT STDMETHODCALLTYPE DetourResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w,
                                              UINT h, DXGI_FORMAT fmt, UINT flags)
{
    const DemoteSend demotion;
    const UINT asked_w = w, asked_h = h; // the size the game asked for, before it is translated for the real chain
    flags = na::present::KeepTearing(sc, flags);
    gate_resize_dims(sc, w, h, _ReturnAddress());
    na::referee::gpu::InvalidatePresentation(sc);
    const auto api = presentation_api(sc);
    if (api == na::on12::GraphicsApi::Dx11On12) return g_orig_resize(sc, count, w, h, fmt, flags);
    if (api == na::on12::GraphicsApi::Dx11) {
        na::native11::BeforeResize(sc);
        {
            std::lock_guard<std::mutex> lock(g_state.mutex);
            if (g_state.swapchain == sc) release_buffers_locked(true);
        }
        // The presenter serves a proxied DX11 chain as it serves a DX12 one: it has bound the real buffers
        // to its own presentation queue, and DXGI gives the resized buffers back to the creation queue.
        // It drains, lets go of that binding and its size-dependent pictures, and binds again at the next
        // Present. Without this its next write of the back buffer removes the device (ACCESS_DENIED).
        if (na::on12::NativeProxy(sc)) make_room_for_resize(true, asked_w, asked_h);
        if (!let_go_for_resize("the presenter", [&] { return na::present::BeforeResize(sc); })) { na::native11::AfterResize(sc, DXGI_ERROR_INVALID_CALL); return DXGI_ERROR_INVALID_CALL; }
        // Render-small: the real chain follows the window; the game's own back buffer is rebuilt at the told size.
        if (na::on12::NativeProxy(sc)) small_translate_resize(sc, &w, &h);
        // DX11 proxy chain: D3D12 chain parameters; the shared back buffer is rebuilt on success.
        if (!let_go_for_resize("the DX11 bridge", [&] { return na::on12::BeforeResize(sc, &count, &fmt, &flags); })) {
            na::present::AfterResize(sc, DXGI_ERROR_INVALID_CALL);
            na::native11::AfterResize(sc, DXGI_ERROR_INVALID_CALL);
            return DXGI_ERROR_INVALID_CALL;
        }
        const auto result = g_orig_resize(sc, count, w, h, fmt, flags);
        na::on12::AfterResize(sc, result);
        na::present::AfterResize(sc, result);
        na::native11::AfterResize(sc, result);
        if (SUCCEEDED(result)) { gate_note_buffers(sc, "resized"); dlss_follow_resize(asked_w, asked_h); }
        return result;
    }
    // Reset may have retired the native FG recording without another Present.
    // Drop its completed image references before DXGI checks ResizeBuffers.
    na::recordings::Maintain();
    {
        std::lock_guard<std::mutex> lock(g_state.mutex);
        if (g_state.swapchain == sc) release_buffers_locked(true);
    }
    make_room_for_resize(false, asked_w, asked_h);
    if(!let_go_for_resize("the presenter", [&] { return na::present::BeforeResize(sc); }))return DXGI_ERROR_INVALID_CALL; // outstanding buffer use; size unchanged
    small_translate_resize(sc, &w, &h); // render-small: the real chain follows the window for a size of ours
    // DX11 bridge: D3D12 chain parameters; the game's buffer waits for the verdict. Our copies
    // still running refuse the resize with nothing changed; the presenter's transaction closes too.
    if(!let_go_for_resize("the DX11 bridge", [&] { return na::on12::BeforeResize(sc, &count, &fmt, &flags); })){na::present::AfterResize(sc,DXGI_ERROR_INVALID_CALL);return DXGI_ERROR_INVALID_CALL;}
    const auto result=g_orig_resize(sc,count,w,h,fmt,flags);
    na::on12::AfterResize(sc,result);
    na::present::AfterResize(sc,result);
    if(SUCCEEDED(result)){gate_note_buffers(sc,"resized");dlss_follow_resize(asked_w,asked_h);}
    na::observe::SwapchainResized(sc,result);return result;
}
HRESULT STDMETHODCALLTYPE DetourResizeBuffers1(IDXGISwapChain3* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                                               const UINT* node_masks, IUnknown* const* queues)
{
    const DemoteSend demotion;
    const UINT asked_w = w, asked_h = h; // the size the game asked for, before it is translated for the real chain
    flags = na::present::KeepTearing(sc, flags);
    gate_resize_dims(sc, w, h, _ReturnAddress());
    na::referee::gpu::InvalidatePresentation(sc);
    const auto api = presentation_api(sc);
    if (api == na::on12::GraphicsApi::Dx11On12)
        return g_orig_resize1(sc, count, w, h, fmt, flags, node_masks, queues);
    if (api == na::on12::GraphicsApi::Dx11) {
        na::native11::BeforeResize(sc);
        {
            std::lock_guard<std::mutex> lock(g_state.mutex);
            if (g_state.swapchain == sc) release_buffers_locked(true);
        }
        // Same contract as ResizeBuffers above: the presenter lets go before DXGI resizes.
        if (na::on12::NativeProxy(sc)) make_room_for_resize(true, asked_w, asked_h);
        if (!let_go_for_resize("the presenter", [&] { return na::present::BeforeResize(sc); })) { na::native11::AfterResize(sc, DXGI_ERROR_INVALID_CALL); return DXGI_ERROR_INVALID_CALL; }
        // A proxy chain's real buffers live on our queue: the game's D3D11 "queues" do not apply.
        const bool proxy = na::on12::NativeProxy(sc);
        if (proxy) small_translate_resize(sc, &w, &h); // render-small: as ResizeBuffers above
        if (!let_go_for_resize("the DX11 bridge", [&] { return na::on12::BeforeResize(sc, &count, &fmt, &flags); })) {
            na::present::AfterResize(sc, DXGI_ERROR_INVALID_CALL);
            na::native11::AfterResize(sc, DXGI_ERROR_INVALID_CALL);
            return DXGI_ERROR_INVALID_CALL;
        }
        const auto result = g_orig_resize1(sc, count, w, h, fmt, flags, proxy ? nullptr : node_masks, proxy ? nullptr : queues);
        na::on12::AfterResize(sc, result);
        na::present::AfterResize(sc, result);
        na::native11::AfterResize(sc, result);
        if (SUCCEEDED(result)) { gate_note_buffers(sc, "resized"); dlss_follow_resize(asked_w, asked_h); }
        return result;
    }
    na::recordings::Maintain();
    {
        std::lock_guard<std::mutex> lock(g_state.mutex);
        if (g_state.swapchain == sc) release_buffers_locked(true);
    }
    make_room_for_resize(false, asked_w, asked_h);
    if(!let_go_for_resize("the presenter", [&] { return na::present::BeforeResize(sc); }))return DXGI_ERROR_INVALID_CALL; // outstanding buffer use; size unchanged
    small_translate_resize(sc, &w, &h); // render-small: the real chain follows the window for a size of ours
    if(!let_go_for_resize("the DX11 bridge", [&] { return na::on12::BeforeResize(sc, &count, &fmt, &flags); })){na::present::AfterResize(sc,DXGI_ERROR_INVALID_CALL);return DXGI_ERROR_INVALID_CALL;} // DX11 bridge; same contract as ResizeBuffers
    const auto result=g_orig_resize1(sc, count, w, h, fmt, flags, node_masks, queues);
    na::on12::AfterResize(sc,result);
    na::present::AfterResize(sc,result);
    if(SUCCEEDED(result)){gate_note_buffers(sc,"resized");dlss_follow_resize(asked_w,asked_h);}
    na::observe::SwapchainResized(sc,result);
    if(SUCCEEDED(result) && queues){
        UINT actual=count;
        if(!actual){DXGI_SWAP_CHAIN_DESC1 desc{};if(SUCCEEDED(sc->GetDesc1(&desc)))actual=desc.BufferCount;}
        std::lock_guard<std::mutex> lock(g_swap_queue_m);
        SwapQueue* slot=nullptr;
        for(auto& binding:g_swap_queues)if(binding.sc==sc){slot=&binding;break;}
        // A late attachment may first learn the queue from ResizeBuffers1.
        if(!slot){slot=&new_swap_queue_locked();*slot={};slot->sc=sc;}
        if(slot->queues.Resized(result,actual,queues))g_swap_queues_recorded.fetch_add(1);
        else slot->queues={}; // never retain stale per-buffer ownership
    }
    return result;
}
void STDMETHODCALLTYPE ForwardWithFgInputs(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    const na::stall::Step taking("Windows and the driver taking the game's and our work");
    na::fg::Execute(q, n, lists, g_orig_execute);
}
HRESULT STDMETHODCALLTYPE TraceSignal(ID3D12CommandQueue* q,ID3D12Fence* fence,UINT64 value) {
    void* callers[4]{};
    if(na::settings::Get().nr_enabled.load(std::memory_order_relaxed))CaptureStackBackTrace(1,4,callers,nullptr);
    na::nr::trace::Record("signal_begin",q,fence,value,0,0,callers);
    const auto hr=g_trace_signal(q,fence,value);
    na::nr::trace::Record("signal_end",q,fence,value,0,hr);return hr;
}
HRESULT STDMETHODCALLTYPE TraceWait(ID3D12CommandQueue* q,ID3D12Fence* fence,UINT64 value) {
    const auto completed=fence?fence->GetCompletedValue():0;
    void* callers[4]{};
    if(na::settings::Get().nr_enabled.load(std::memory_order_relaxed))CaptureStackBackTrace(1,4,callers,nullptr);
    na::nr::trace::Record("wait_begin",q,fence,value,completed,0,callers);
    const auto hr=g_trace_wait(q,fence,value);
    na::nr::trace::Record("wait_end",q,fence,value,completed,hr);return hr;
}
// J2: live DLAA may insert its list after the game's scene list, then the
// batch continues through Neural Rendering / Frame Generation as before.
void STDMETHODCALLTYPE ForwardThroughNr(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    na::nr::Execute(q, n, lists, ForwardWithFgInputs);
}
// How much of the game's recording our command-list hooks cover. A game whose lists reach the card through
// functions we hold no hook on shows almost nothing to the scene search, which then reads "Observing" for the
// whole run without a reason (beta report 2026-12-23: 9 traced operations a frame where another game had 960).
// Counted per submitted list; said once in the event log when the share stays high, and on every status dump.
std::atomic<bool> g_list_hook_gap_said{false};
void note_list_hook_coverage()
{
    const uint64_t all = g_lists_submitted.load(std::memory_order_relaxed);
    if (all < 4000 || g_list_hook_gap_said.load(std::memory_order_relaxed)) return;
    const uint64_t gap = g_lists_not_fully_hooked.load(std::memory_order_relaxed);
    if (gap * 4 < all || g_list_hook_gap_said.exchange(true)) return;
    const auto v = na::hooking::variants::GetStats(na::hooking::variants::Kind::CommandList);
    na::eventlog::Emit("list_hooks", "not_fully_hooked=%llu of=%llu lists; tables{known=%u complete=%u incomplete=%u} targets_hooked=%u "
        "thunks_exhausted=%u installs_failed=%u cross_slot_rejected=%u queue_overflow=%u why=\"%s\"",
        static_cast<unsigned long long>(gap), static_cast<unsigned long long>(all), v.tables_known, v.tables_complete, v.tables_incomplete,
        v.targets_hooked, v.thunks_exhausted, v.installs_failed, v.cross_slot_rejected, v.queue_overflow,
        v.thunks_exhausted ? "the game records through more versions of a drawing function than a hook slot can hold: part of its drawing is not seen"
        : v.installs_failed ? "a hook on one of the game's drawing functions could not be put in: the lists made through it are not seen"
        : v.cross_slot_rejected ? "one function serves two drawing calls in this game's lists: those lists are not seen in full"
        : "part of the game's lists are recorded through functions no hook was put on yet: the scene search sees only the rest");
}
void STDMETHODCALLTYPE DetourExecute(ID3D12CommandQueue* q, UINT n,
                                     ID3D12CommandList* const* lists)
{
    struct TraceExecute { ID3D12CommandQueue* q; ~TraceExecute(){na::nr::trace::Record("execute_end",q);} } trace_execute{q};
    na::nr::trace::Record("execute_begin",q,n && lists?lists[0]:nullptr,n);
    // Also around our own queue: the runtime may call back into the queue hooks from inside it (core/submission_order.hpp).
    const na::hooking::InsideSubmission inside;
    if(na::present::OwnsQueue(q)) { g_orig_execute(q,n,lists); return; }
    if (inside.before) { // not the game's: only the record of what ran on the queue hears of it
        if (g_exec_nested.fetch_add(1, std::memory_order_relaxed) == 0)
            na::eventlog::Emit("nested_submission", "api=dx12 queue=%p lists=%u own_work=%u what=\"a library, a layer or an overlay submitted from inside a submission; passed on\"",
                               static_cast<void*>(q), n, na::observe::InHostWork() ? 1u : 0u);
        const na::observe::ExecuteToken token = na::observe::ProducersActive() && !na::observe::InHostWork()
            ? na::observe::ExecuteBegin(q, n, lists, true) : na::observe::ExecuteToken{};
        g_orig_execute(q, n, lists);
        if (token.queue_state) na::observe::ExecuteEnd(token, q, n, lists);
        return;
    }
    StallFrame stall_frame("submit");
    if (q == g_texture_queue.load(std::memory_order_acquire)) {
        na::nr::Execute(q, n, lists, ForwardWithFgInputs);
        return;
    }
    // Classify each queue pointer once; the hot path is a tiny linear scan.
    uint32_t nd = g_known_direct_n.load(std::memory_order_acquire);
    bool direct = false, known = false;
    for (uint32_t i = 0; i < nd; ++i)
        if (g_known_direct[i] == q) { direct = known = true; break; }
    if (!known) {
        uint32_t no = g_known_other_n.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < no; ++i)
            if (g_known_other[i] == q) { known = true; break; }
    }
    if (!known) {
        direct = q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (direct) {
            uint32_t i = g_known_direct_n.load();
            if (i < 8) { g_known_direct[i] = q; g_known_direct_n.store(i + 1); }
        } else {
            uint32_t i = g_known_other_n.load();
            if (i < 8) { g_known_other[i] = q; g_known_other_n.store(i + 1); }
        }
    }
    if (direct && n && lists) na::latency::GameGraphics(q);
    if (direct) g_direct_queue.store(q, std::memory_order_release);
    announce_pending(); // A49: device / first-seen direct queues, retried until delivered
    // A48 seam: variant coverage per list (lock-free), then the paired scope
    // around the ACTUAL forward; a receipt may only be published from `end`.
    using na::hooking::variants::Kind;
    uint32_t uncovered = 0;
    if (na::hooking::variants::Active(Kind::CommandList)) { // inert until an adapter registers slots
        for (UINT i = 0; i < n; ++i) {
            if (!lists[i]) continue;
            const auto coverage = na::observe::ProducersActive()
                ? na::hooking::variants::NoteObject(Kind::CommandList, lists[i])
                : na::hooking::variants::CoverageOf(Kind::CommandList, lists[i]);
            if (coverage != na::hooking::variants::Coverage::Complete) {
                ++uncovered;
                if (na::observe::ProducersActive()) seen_push(SeenKind::List, lists[i]);
            }
            g_lists_submitted.fetch_add(1, std::memory_order_relaxed);
        }
        if (uncovered) g_lists_not_fully_hooked.fetch_add(uncovered, std::memory_order_relaxed);
        note_list_hook_coverage();
    }
    g_exec_active.fetch_add(1, std::memory_order_acq_rel);
    // C8: H1/H2 observation of the game's submissions ([observe] producers=1).
    const na::observe::ExecuteToken obs_token =
        na::observe::ProducersActive() ? na::observe::ExecuteBegin(q, n, lists) : na::observe::ExecuteToken{};
    ExecuteSubscriber* sub = g_exec_sub.load(std::memory_order_acquire);
    if (sub) {
        ExecuteContext ctx{q, n, lists, g_exec_ticket.fetch_add(1, std::memory_order_relaxed) + 1, uncovered, sub->user};
        if (sub->begin) sub->begin(&ctx);
        na::overlay::BeforeGameSubmission(q,n,lists);
        na::j2::Execute(q, n, lists, ForwardThroughNr);
        na::overlay::AfterGameSubmission(q,n,lists);
        if (sub->end) sub->end(&ctx);
        g_exec_scoped.fetch_add(1, std::memory_order_relaxed);
    } else {
        na::overlay::BeforeGameSubmission(q,n,lists);
        na::j2::Execute(q, n, lists, ForwardThroughNr);
        na::overlay::AfterGameSubmission(q,n,lists);
    }
    na::nr::states::Submitted(q,n,lists);
    // Same queue-serialization scope, after actual game work and before the
    // application can signal completion/recycle its HUD buffers or tables.
    na::j2::native_hud::AfterSubmission(q,n,lists);
    if (obs_token.queue_state) na::observe::ExecuteEnd(obs_token, q, n, lists);
    g_exec_active.fetch_sub(1, std::memory_order_acq_rel);
}

} // namespace

namespace {
void append_status_text(const char* text, int n)
{
    if (!g_status_log[0] || n <= 0) return;
    HANDLE f = CreateFileW(g_status_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, text, static_cast<DWORD>(n), &written, nullptr);
    CloseHandle(f);
}
const char* module_of(const void* address, char* out, size_t cap)
{
    if (!out || !cap) return "";
    out[0] = 0;
    HMODULE m = nullptr;
    if (!address || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                        static_cast<LPCSTR>(address), &m) || !m) {
        snprintf(out, cap, "?");
        return out;
    }
    char path[MAX_PATH] = {};
    if (!GetModuleFileNameA(m, path, MAX_PATH)) { snprintf(out, cap, "?"); return out; }
    const char* base = strrchr(path, '\\');
    snprintf(out, cap, "%s+0x%llX", base ? base + 1 : path,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(m)));
    return out;
}
} // namespace

bool StartCore(const char* route_tag, PanelFn controls)
{
    // Drivers/other graphics layers may create a D3D11 helper while our
    // throwaway D3D12 device is being built. Translating that helper on a
    // worker can wait on the very D3D12 creation this caller already owns.
    na::host::InternalFactoryScope internal_graphics;
    std::lock_guard<std::mutex> start_lock(g_start_m);
    if(g_core_started.load(std::memory_order_acquire))return true;
    QueryPerformanceFrequency(&g_state.qpc_freq);
    // Start is called with a bootstrap-local buffer; own the overlay label.
    snprintf(g_route_tag, sizeof(g_route_tag), "%s", route_tag ? route_tag : "");
    g_controls = controls;
    g_stopping.store(false);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"NeuralAliasOverlayDummy";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 64, 64,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return false;
    bool ok = false;
    {
        ComPtr<ID3D12Device> dev;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<IDXGISwapChain1> sc;
        D3D12_COMMAND_QUEUE_DESC qd{};
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.BufferCount = 2;
        sd.Width = 64;
        sd.Height = 64;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        // A76: tests set NEURALALIAS_TEST_WARP=1 so this vtable-reading device
        // is created on WARP (software renderer), never on the graphics card.
        // In a game the variable is absent and the default adapter is used.
        ComPtr<IDXGIAdapter> dummy_adapter;
        const bool want_warp = GetEnvironmentVariableW(L"NEURALALIAS_TEST_WARP", nullptr, 0) != 0;
        if (want_warp) {
            ComPtr<IDXGIFactory4> f4;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f4)))) f4->EnumWarpAdapter(IID_PPV_ARGS(&dummy_adapter));
        }
        // The first graphics card may be an old one without DirectX 12 (the game picks another): then any other, then
        // Windows' own software card. Which card makes this device does not matter, the hooked functions are the same.
        const auto make_device = [&] {
            if (SUCCEEDED(D3D12CreateDevice(dummy_adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return true;
            if (want_warp) return false;
            ComPtr<IDXGIFactory4> f4;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f4)))) return false;
            ComPtr<IDXGIAdapter1> other;
            for (UINT i = 0; f4->EnumAdapters1(i, other.ReleaseAndGetAddressOf()) == S_OK; ++i)
                if (SUCCEEDED(D3D12CreateDevice(other.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return true;
            return SUCCEEDED(f4->EnumWarpAdapter(IID_PPV_ARGS(&other))) &&
                   SUCCEEDED(D3D12CreateDevice(other.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
        };
        if ((!want_warp || dummy_adapter) && make_device() &&
            SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
            SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &sc))) {
            g_state.dummy_swapchain_identity = sc.Get();
            // Other startup workers (Streamline/NGX/engine adapters) also
            // install hooks. Immediate HookVTableSlot fails while ANY install
            // transaction is open. Previously that left just the first hooks
            // enabled and skipped the queue tracker. Own one coherent batch.
            bool transaction=na::hooking::BeginInstallWait("overlay core");
            auto prepare_start_hook=[](void* object,uint32_t slot,void* detour,void** original){
                const bool prepared=na::hooking::PrepareVTableSlot(object,slot,detour,original);
                if(!prepared){
                    char reason[160]{},target[160]{},line[480]{};
                    na::hooking::LastError(reason,sizeof(reason));
                    const void* address=object?(*static_cast<void***>(object))[slot]:nullptr;
                    const int n=snprintf(line,sizeof(line),"overlay_start pid=%lu slot=%u target=%s failed: %s\r\n",
                        GetCurrentProcessId(),slot,module_of(address,target,sizeof(target)),reason);
                    append_status_text(line,(std::min)(n,int(sizeof(line)-1)));
                }
                return prepared;
            };
            ok = transaction && prepare_start_hook(sc.Get(), kSwapReleaseSlot,
                                             reinterpret_cast<void*>(&DetourRelease),
                                             reinterpret_cast<void**>(&g_orig_release)) &&
                 prepare_start_hook(sc.Get(), kSwapPresentSlot,
                                             reinterpret_cast<void*>(&DetourPresent),
                                             reinterpret_cast<void**>(&g_orig_present)) &&
                 prepare_start_hook(sc.Get(), kSwap1Present1Slot,
                                             reinterpret_cast<void*>(&DetourPresent1),
                                             reinterpret_cast<void**>(&g_orig_present1)) &&
                 prepare_start_hook(sc.Get(), kSwapResizeBuffersSlot,
                                             reinterpret_cast<void*>(&DetourResizeBuffers),
                                             reinterpret_cast<void**>(&g_orig_resize)) &&
                 prepare_start_hook(queue.Get(), kQueueExecuteSlot,
                                             reinterpret_cast<void*>(&DetourExecute),
                                             reinterpret_cast<void**>(&g_orig_execute));
            if (ok && (small_screen() || use_borderless()))
                ok = prepare_start_hook(sc.Get(), kSwapResizeTargetSlot,
                                        reinterpret_cast<void*>(&DetourResizeTarget),
                                        reinterpret_cast<void**>(&g_orig_resize_target));
            if (ok && (small_screen() || use_borderless())) {
                const bool installed = prepare_start_hook(sc.Get(), kSwapSetFullscreenStateSlot,
                                        reinterpret_cast<void*>(&DetourSetFullscreenState),
                                        reinterpret_cast<void**>(&g_orig_set_fullscreen));
                if (use_borderless()) ok = installed;
            }
            if (ok && use_borderless())
                ok = prepare_start_hook(sc.Get(), kSwapGetFullscreenStateSlot,
                                        reinterpret_cast<void*>(&DetourGetFullscreenState),
                                        reinterpret_cast<void**>(&g_orig_get_fullscreen));
            if (ok && use_borderless())
                ok = prepare_start_hook(sc.Get(), kSwap1GetFullscreenDescSlot,
                                        reinterpret_cast<void*>(&DetourGetFullscreenDesc),
                                        reinterpret_cast<void**>(&g_orig_get_fullscreen_desc));
            // A59 presenter: GetBuffer / GetCurrentBackBufferIndex / ResizeBuffers1.
            // The full observer owns these slots when requested. This narrow
            // trace is for Route A freezes with that observer disabled.
            if(ok && !na::observe::InstallRequested()) {
                const bool signal=prepare_start_hook(queue.Get(),14,reinterpret_cast<void*>(&TraceSignal),reinterpret_cast<void**>(&g_trace_signal));
                const bool wait=prepare_start_hook(queue.Get(),15,reinterpret_cast<void*>(&TraceWait),reinterpret_cast<void**>(&g_trace_wait));
                na::nr::trace::sync_hooks.store((signal?1u:0u)|(wait?2u:0u));
            }
            ComPtr<IDXGISwapChain3> sc3;
            if (ok && SUCCEEDED(sc.As(&sc3))) {
                ok = prepare_start_hook(sc.Get(), kSwapGetBufferSlot,
                                                 reinterpret_cast<void*>(&DetourGetBuffer),
                                                 reinterpret_cast<void**>(&g_orig_get_buffer)) &&
                     prepare_start_hook(sc3.Get(), kSwap3GetIndexSlot,
                                                 reinterpret_cast<void*>(&DetourGetCurrentBackBufferIndex),
                                                 reinterpret_cast<void**>(&g_orig_get_index)) &&
                     prepare_start_hook(sc3.Get(), kSwap3ResizeBuffers1Slot,
                                                 reinterpret_cast<void*>(&DetourResizeBuffers1),
                                                 reinterpret_cast<void**>(&g_orig_resize1)) &&
                     prepare_start_hook(sc3.Get(), kSwap2SetMaxLatencySlot,
                                                 reinterpret_cast<void*>(&DetourSetMaximumFrameLatency),
                                                 reinterpret_cast<void**>(&g_orig_set_max_latency)) &&
                     prepare_start_hook(sc3.Get(), kSwap2GetMaxLatencySlot,
                                                 reinterpret_cast<void*>(&DetourGetMaximumFrameLatency),
                                                 reinterpret_cast<void**>(&g_orig_get_max_latency)) &&
                     prepare_start_hook(sc3.Get(), kSwap2GetLatencyObjectSlot,
                                                 reinterpret_cast<void*>(&DetourGetFrameLatencyWaitableObject),
                                                 reinterpret_cast<void**>(&g_orig_get_latency_object));
                // Colour space (HDR10 detection for Neural Rendering); optional.
                prepare_start_hook(sc3.Get(), kSwap3SetColorSpace1Slot,
                                            reinterpret_cast<void*>(&DetourSetColorSpace1),
                                            reinterpret_cast<void**>(&g_orig_set_color_space));
            }
            if (ok) {
                // Swap-chain creation on the shared factory vtable (after our own dummy
                // chain exists, so it is never recorded). Late attachments recover
                // per-buffer queues from submitted writes instead.
                if (use_borderless() || na::j2::RenderSmall() || na::on12::Enabled() || na::on12::NativeProxyOn()) { // render-small size spoof / DX11 bridge or proxy description
                    prepare_start_hook(sc.Get(), kSwapGetDescSlot, reinterpret_cast<void*>(&DetourGetDesc),
                                       reinterpret_cast<void**>(&g_orig_get_desc));
                    prepare_start_hook(sc.Get(), kSwap1GetDesc1Slot, reinterpret_cast<void*>(&DetourGetDesc1),
                                       reinterpret_cast<void**>(&g_orig_get_desc1));
                }
                if (na::on12::Enabled() || na::on12::NativeProxyOn()) // the game's ID3D11Device from its (D3D12) swap chain
                    prepare_start_hook(sc.Get(), kSwapGetDeviceSlot, reinterpret_cast<void*>(&DetourGetDevice),
                                       reinterpret_cast<void**>(&g_orig_get_device));
                prepare_start_hook(factory.Get(), kFactoryCreateSwapChainSlot,
                                            reinterpret_cast<void*>(&DetourCreateSwapChain),
                                            reinterpret_cast<void**>(&g_orig_create_swapchain));
                prepare_start_hook(factory.Get(), kFactory2CreateForHwndSlot,
                                            reinterpret_cast<void*>(&DetourCreateForHwnd),
                                            reinterpret_cast<void**>(&g_orig_create_for_hwnd));
                prepare_start_hook(factory.Get(), kFactory2CreateForCoreWindowSlot,
                                            reinterpret_cast<void*>(&DetourCreateForCoreWindow),
                                            reinterpret_cast<void**>(&g_orig_create_for_core_window));
                prepare_start_hook(factory.Get(), kFactory2CreateForCompositionSlot,
                                            reinterpret_cast<void*>(&DetourCreateForComposition),
                                            reinterpret_cast<void**>(&g_orig_create_for_composition));
            }
            if(transaction){
                if(ok)ok=na::hooking::CommitInstall();else na::hooking::AbandonInstall();
            }
            if(!ok){
                char reason[160]{},line[240]{};na::hooking::LastError(reason,sizeof(reason));
                const int n=snprintf(line,sizeof(line),"overlay_start pid=%lu core_failed: %s\r\n",GetCurrentProcessId(),reason);
                append_status_text(line,(std::min)(n,int(sizeof(line)-1)));
            }
            if (ok) na::observe::SetExecuteForwarder(g_orig_execute); // C9b: our own submissions bypass this detour
            if (ok && na::observe::InstallRequested()) // C8: observation producers on the same throwaway objects
            {
                na::observe::InstallProducers(dev.Get(), queue.Get(), /*hook_queue_execute=*/false);
            }
            if (ok) {
                const bool enhanced=na::nr::states::InstallEnhancedInvalidation();
                // Resource/recording retirement is mandatory even if optional
                // enhanced-barrier registration failed. Do not keep an old
                // submission receipt when the game reuses a command list.
                na::observe::InstallListResetTracking(dev.Get(), [](ID3D12GraphicsCommandList* list) {
                    na::nr::OnCommandListReset(list);
                    na::fg::OnCommandListReset(list);
                },
                    enhanced?na::nr::states::Observe:nullptr);
            }
            if (ok) {
                na::present::Originals o;
                o.present = g_orig_present;
                o.present1 = g_orig_present1;
                o.get_buffer = g_orig_get_buffer;
                o.get_index = g_orig_get_index;
                o.set_max_latency = g_orig_set_max_latency;
                o.get_max_latency = g_orig_get_max_latency;
                o.get_latency_object = g_orig_get_latency_object;
                o.resize_queues = g_orig_resize1;
                o.execute = g_orig_execute;
                na::present::SetOriginals(o);
            }
        }
    }
    DestroyWindow(hwnd);
    g_state.dummy_swapchain_identity = nullptr;

    if (ok) {
        ok=na::hooking::variants::StartDiscoveryThread(&seen_drain, nullptr);
    }
    g_core_started.store(ok,std::memory_order_release);
    return ok;
}

bool StartMenu()
{
    std::lock_guard<std::mutex> start_lock(g_start_m);
    if(!g_core_started.load(std::memory_order_acquire))return false;
    if(g_menu_enabled.load(std::memory_order_acquire) && g_input_hooks.load()==8)return true;
    if(g_fail_menu_start.exchange(false))return false;
    g_menu_cursor=LoadCursorW(nullptr,IDC_ARROW);
    // Controller: hook whichever XInput modules the game already loaded, and the usual one even if
    // it has not (yet): a game that loads it later gets the guarded copy, and the menu reads every
    // pad through its unhooked entry (core/gamepad also reads PlayStation, Nintendo and HID pads).
    LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // pinned for the game's life, like dinput8
    const wchar_t* mods[3] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    void* detours[3] = {reinterpret_cast<void*>(&XInputDetour0),
                        reinterpret_cast<void*>(&XInputDetour1),
                        reinterpret_cast<void*>(&XInputDetour2)};
    uint32_t hooked = 0;
    for (int i = 0; i < 3; ++i) {
        HMODULE m = GetModuleHandleW(mods[i]);
        if (!m) continue;
        void* target = reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState"));
        if (target && install_input_function(target, detours[i],
                                                reinterpret_cast<void**>(&g_orig_xinput[i]))) {
            ++hooked;
            if (!g_menu_xinput.load(std::memory_order_relaxed)) g_menu_xinput.store(g_orig_xinput[i],std::memory_order_release);
        }
    }
    void* by_number[2] = {reinterpret_cast<void*>(&DetourXInputEx<0>), reinterpret_cast<void*>(&DetourXInputEx<1>)};
    for (int i = 0; i < 2; ++i) { // xinput1_4 and xinput1_3 have it
        HMODULE m = GetModuleHandleW(mods[i]);
        void* target = m && !g_orig_xinput_ex[i] ? reinterpret_cast<void*>(GetProcAddress(m, MAKEINTRESOURCEA(100))) : nullptr;
        if (target) (void)install_input_function(target, by_number[i], reinterpret_cast<void**>(&g_orig_xinput_ex[i]));
    }
    g_gamepad_hooked.store(hooked);
    na::pad::Config pads{};
    pads.xinput_get_state = reinterpret_cast<void*>(g_menu_xinput.load(std::memory_order_acquire));
    pads.on_open = &pad_open_hold;
    pads.log = &pad_log;
    na::pad::Start(pads);
    install_input_hooks(); // A44: the game sees no mouse/keyboard while the menu is open
    const bool ready=g_input_hook_targets[0] && g_input_hook_targets[2]; // essentials; cursor/controller hooks may degrade
    g_menu_enabled.store(ready,std::memory_order_release);
    return ready;
}
bool Start(const char* route_tag, PanelFn controls)
{
    return StartCore(route_tag,controls) && StartMenu();
}
void FailNextMenuStartForTests(){g_fail_menu_start.store(true);}
void FailNextMenuCreateForTests(){g_fail_menu_create.store(true);}
void FailOptionalInputForTests(unsigned attempts){g_fail_optional_input.store(attempts);}
void FailCursorCleanupForTests(){g_fail_cursor_cleanup.store(true);}
void* CursorOriginalForTests(){return reinterpret_cast<void*>(g_orig_set_cursor);}

bool SubscribeExecute(ExecuteBeginFn begin, ExecuteEndFn end, void* user)
{
    if (g_exec_sub.load(std::memory_order_acquire)) return false;
    if (g_exec_active.load(std::memory_order_acquire)) return false; // A50: storage still owned by an in-flight callback
    g_exec_sub_storage = {begin, end, user};
    g_exec_sub.store(&g_exec_sub_storage, std::memory_order_release);
    return true;
}
// A49/A50: closes admission, then waits (bounded, on the calling control
// thread) for callbacks already in flight. Returns false and RETAINS the
// subscriber storage when a callback outlasts the timeout: the caller must
// not destroy adapter state or re-subscribe until a later call returns true.
bool UnsubscribeExecute(uint32_t timeout_ms)
{
    g_exec_sub.store(nullptr, std::memory_order_release);
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (g_exec_active.load(std::memory_order_acquire)) {
        if (GetTickCount64() >= deadline) { g_unsubscribe_timeouts.fetch_add(1, std::memory_order_relaxed); return false; }
        Sleep(1);
    }
    return true;
}

bool SubscribeDiscovery(DeviceSeenFn device, QueueSeenFn queue, ListSeenFn list, void* user)
{
    if (g_disc_sub.load(std::memory_order_acquire)) return false;
    g_disc_sub_storage = {device, queue, list, user};
    g_disc_sub.store(&g_disc_sub_storage, std::memory_order_release);
    announce_pending(); // a device/queue seen before the subscription is announced now
    return true;
}
void UnsubscribeDiscovery()
{
    g_disc_sub.store(nullptr, std::memory_order_release);
    seen_drain(nullptr); // release anything still retained (quiescent: tests only)
    g_device_announced.store(false, std::memory_order_release);
    g_queue_announced_mask.store(0, std::memory_order_release);
}
SeamStats GetSeamStats()
{
    SeamStats s{};
    s.executes_scoped = g_exec_scoped.load(std::memory_order_relaxed);
    s.discovery_queued = g_seen_queued.load(std::memory_order_relaxed);
    s.discovery_delivered = g_seen_delivered.load(std::memory_order_relaxed);
    s.discovery_overflow = g_seen_overflow.load(std::memory_order_relaxed);
    s.execute_active = g_exec_active.load(std::memory_order_acquire);
    s.unsubscribe_timeouts = g_unsubscribe_timeouts.load(std::memory_order_relaxed);
    s.stop_incomplete = g_stop_incomplete.load(std::memory_order_acquire);
    return s;
}

bool Stop()
{
    g_stopping.store(true, std::memory_order_release);
    g_open.store(false, std::memory_order_release);
    // A50/A51: quiescence first. A failed callback drain or discovery stop
    // is recorded (SeamStats.stop_incomplete) and Stop RETURNS false before
    // any teardown (hooks, ImGui, resources stay); a later Stop retries and
    // clears the flag on success.
    if (!UnsubscribeExecute(5000)) {
        g_stop_incomplete.store(1, std::memory_order_release);
        return false;
    }
    if (!na::hooking::variants::StopDiscoveryThread(5000)) {
        g_disc_sub.store(nullptr, std::memory_order_release); // stop deliveries, keep retained objects
        g_stop_incomplete.store(1, std::memory_order_release);
        return false;
    }
    UnsubscribeDiscovery(); // only once the worker has provably exited
    if (!na::present::Shutdown(5000)) { // A59: the present thread must be gone before resources go
        g_stop_incomplete.store(1, std::memory_order_release);
        return false;
    }
    if(!na::latency::StopPacer() || !na::background::Stop(5000)){
        g_stop_incomplete.store(1,std::memory_order_release);return false;
    }
    g_stop_incomplete.store(0, std::memory_order_release);
    // Restore before removing the subclass; queued messages cannot perform
    // cleanup once the original WndProc has been reinstated.
    if(g_cursor_owned.load()){
        if(GetCurrentThreadId()==g_cursor_thread.load())sync_cursor();
        else {DWORD_PTR result=0;SendMessageTimeoutW(g_state.hwnd,kMsgCursorRestore,0,0,SMTO_ABORTIFHUNG,200,&result);}
        if(g_cursor_owned.load()){g_stop_incomplete.store(1);return false;}
    }
    remove_input_hooks();
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (g_state.imgui_ready) {
        for (const auto& f : g_state.frames) if (!f.Complete()) {
            if (f.signal_failed || !f.completion || !g_state.fence_event ||
                FAILED(f.completion->SetEventOnCompletion(f.fence_value, g_state.fence_event)) ||
                WaitForSingleObject(g_state.fence_event, 2000) != WAIT_OBJECT_0 || !f.Complete()) {
                g_stop_incomplete.store(1, std::memory_order_release);
                return false; // keep GPU-owned resources alive; shutdown may retry
            }
        }
        g_menu_textures.Collect(true);
        glass_stop_locked();
        ImGui_ImplDX12_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        if (g_state.hwnd && g_state.orig_wndproc)
            SetWindowLongPtrW(g_state.hwnd, GWLP_WNDPROC,
                              reinterpret_cast<LONG_PTR>(g_state.orig_wndproc));
        g_state.imgui_ready = false;g_state.imgui_context_created=false;
        g_small_wndproc_ready.store(nullptr, std::memory_order_release);
        g_state.orig_wndproc=nullptr;
    }
    g_state.frames.clear();
    g_state.list.Reset();
    g_state.rtv_heap.Reset();
    g_state.srv_heap.Reset();
    if (g_state.fence_event) CloseHandle(g_state.fence_event);
    g_state.fence_event = nullptr;
    g_texture_queue.store(nullptr, std::memory_order_release);
    g_state.texture_queue.Reset();
    g_seen_device.store(nullptr,std::memory_order_release);
    g_state.device.Reset();
    g_state.swapchain = nullptr;
    adopt_chain(nullptr);
    g_state.buffers_ready = false;
    g_state.was_open = false;
    g_menu_xinput.store(nullptr,std::memory_order_release);
    g_initialized.store(0, std::memory_order_release);
    g_menu_enabled.store(false,std::memory_order_release);
    g_core_started.store(false,std::memory_order_release);
    g_stopping.store(false, std::memory_order_release); // a later Start may run again
    return true;
}

Stats GetStats()
{
    Stats s{};
    s.frames_rendered = g_frames.load();
    s.menu_busy_skips = g_menu_skips.busy.load(std::memory_order_relaxed);
    s.presents_seen = g_presents.load();
    s.initialized = g_initialized.load();
    s.core_ready=g_core_started.load();s.menu_enabled=g_menu_enabled.load();
    s.open = g_open.load() ? 1u : 0u;
    s.picture_tools = lens_offered() ? 1u : 0u;
    s.have_queue = g_direct_queue.load() ? 1u : 0u;
    s.gamepad_hooked = g_gamepad_hooked.load();
    s.fps = g_fps.load();
    s.frame_ms = g_frame_ms.load();
    s.mouse_x = g_mouse_x.load();
    s.mouse_y = g_mouse_y.load();
    s.input_hooks = g_input_hooks.load(std::memory_order_acquire);
    s.retargets = g_retargets.load(std::memory_order_relaxed);
    s.chain_gone = g_chain_gone.load(std::memory_order_relaxed);
    s.present_queue = g_last_present_queue.load(std::memory_order_relaxed);
    return s;
}

void SetOpen(bool open) { g_open.store(open, std::memory_order_release); }

void SetFullscreenExperiments(bool monitor_switch, bool windowed_demotion, bool honest_desc, bool own_ask_counts, bool staged_answers, bool true_size_at_close, bool size_ladder, uint32_t display_asks)
{
    g_ladder_on.store(size_ladder);
    { std::lock_guard<std::mutex> lock(g_ladder_m); g_ladder.SetDisplayAsks(display_asks); }
    g_switch_on.store(monitor_switch);
    g_demote_on.store(windowed_demotion);
    g_honest_desc.store(honest_desc);
    g_count_refusals.store(own_ask_counts);
    g_staged_on.store(staged_answers);
    g_true_at_close.store(true_size_at_close);
}
void SetSmallWindowRoute(bool on, bool dx12, const char* unavailable)
{
    namespace sw = na::native_present::small_window;
    g_sw_dx12 = dx12;
    sw::Reset();
    // Asked for but unable to start: the menu sets the Fold directly, as without this route.
    if (unavailable) { sw::Unavailable(na::native_present::front::Now()); on = false; }
    na::settings::Get().small_window.store(on ? 1u : 0u);
    g_sw_route.store(on);
    if (!on) return;
    na::on12::SetGameBufferSize(&small_game_buffer); // DX11 proxy chains: the game's back buffer is the told size
    static bool started = false;
    if (!started) {
        started = true;
        const HANDLE t = CreateThread(nullptr, 0, &sw_watch, nullptr, 0, nullptr);
        if (t) { SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(t); }
    }
    char row[240];
    snprintf(row, sizeof row, "small_window route=on api=%s (Quality 0.667 and Performance 0.5 of the screen, DLSS at Present; Fold on failure)\r\n",
             dx12 ? "dx12" : "dx11");
    status_note(row);
}

bool UpscaleAtPresent(ID3D12CommandQueue* queue, ID3D12Resource* frame, uint32_t rw, uint32_t rh,
                      ID3D12Resource* out, uint32_t ow, uint32_t oh, bool hdr, void* user)
{
    const bool shown = na::on12::NativeRoute() ? na::native_d3d11::PresentUpscale(queue, frame, rw, rh, out, ow, oh, hdr, user)
                                               : na::j2::PresentUpscale(queue, frame, rw, rh, out, ow, oh, hdr, user);
    const bool made = shown && !na::present::UpscaleWasMissed();
    na::native_present::small_window::Upscaled(made, na::first_setup::Working::Any());
    g_present_upscaled.store(made, std::memory_order_relaxed);
    return shown;
}

int CurrentPageIndex() { return static_cast<int>(na::menu::CurrentPage()) - 1; }

void SetStatusLogPath(const wchar_t* path, const wchar_t* build)
{
    na::host::ProcessLogPath(g_status_log, MAX_PATH, path);
    g_status_last_tick = 0;
    if (build && *build) {
        char line[96]{};
        const int bytes = snprintf(line, sizeof line, "NeuralAlias build %ls\r\n", build);
        if (bytes > 0 && static_cast<size_t>(bytes) < sizeof line) append_status_text(line, bytes);
    }
    na::dlss_debug::SetStatusLogPath(g_status_log);
}

void SetMenuDiagnostics(bool enabled) { g_menu_diagnostics = enabled; }
void SetGlassMenu(bool wanted)
{
    g_glass_wanted.store(wanted, std::memory_order_relaxed);
    update_menu_backdrop();
}
void SetLookingGlassAvailable(bool allowed)
{
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_lens_allowed.store(allowed);
    if (!allowed) {
        g_lens_enabled.store(false);
        clear_lens_pair();
        update_menu_backdrop();
    }
}
void SetGlassFrost(bool wanted)
{
    g_glass_frost.store(wanted, std::memory_order_relaxed);
    update_menu_backdrop();
}
uint64_t GlassMenuFrames() { return g_glass_frames.load(std::memory_order_relaxed); }
void DrawMenuForTests(ID3D12CommandQueue* queue,ID3D12Resource* frame) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    if (!queue || !frame || !g_state.imgui_ready || !g_open.load()) return;
    render_locked(g_state.swapchain,queue,false,false,frame);
}

int SwapChainColorSpace() { return g_color_space.load(std::memory_order_acquire); }
long ReadNativeBufferForTests(IDXGISwapChain* chain, unsigned index, REFIID iid, void** out){return real_get_buffer(chain,index,iid,out);}
ID3D12CommandQueue* AcquirePresentQueue(IDXGISwapChain* chain){return swapchain_queue(chain).Detach();}
int SwapChainColorSpace(IDXGISwapChain* chain){
    std::lock_guard<std::mutex> lock(g_swap_queue_m);
    for(const auto& binding:g_swap_queues)if(binding.sc==chain)return binding.color_space;
    return DXGI_COLOR_SPACE_CUSTOM;
}

} // namespace na::overlay
