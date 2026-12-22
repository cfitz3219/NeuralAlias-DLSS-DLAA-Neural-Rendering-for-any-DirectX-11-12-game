#pragma once
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include "host_dx12/latency/native_audit.hpp"
#include "host_dx12/latency/engine_frames.hpp"
#include "host_dx12/latency/present_timed.hpp"

namespace na::latency {
struct Stats {
    uint32_t available = 0, status_valid = 0, low_latency = 0;
    uint32_t sleep_interval_us = 0, overlap_mode = 0;
    int32_t overlap_result = -1, async_result = 0;
    float gpu_active_ms = 0, driver_present_ms = 0;
    uint32_t gpu_active_count = 0, driver_present_count = 0;
    uint32_t game_sleep = 0, foreground = 0, fullscreen_vrr = 0, vsync_override = 0, independent_flip = 0;
    int32_t set_result = -1, query_result = -1;
    int32_t latency_result = -1;
    uint64_t latency_polls = 0, latency_polls_ok = 0;
    uint64_t game_mode_calls = 0, native_samples = 0; // new frame reports in the latest poll
    RecentDelay recent, last_gameplay; // live poll for the log, frozen gameplay for the UI
    PacerComparison pacer_comparison;
    float native_render_ms = 0; // native sim-start to GPU-end, NOT scanout or full FG latency
    uint32_t sleep_observer = 0, marker_observer = 0;
    uint64_t audit_dropped = 0;
    NativeAudit audit;
    uint32_t pcl_available = 0;
    uint32_t engine_attached = 0, engine_available = 0, external_owner = 0;
    uint64_t engine_sleep = 0, engine_markers = 0, engine_complete = 0, engine_rejected = 0, engine_errors = 0;
    int32_t engine_last_result = -1;
    // Reflex for every game (present_timed.hpp): who times it, why, and what it measured.
    Timing timing = Timing::None;
    const char* timing_why = "";
    const char* present_device = "none"; // which device the driver is told about
    uint64_t present_frames = 0, present_sleeps = 0, present_errors = 0, chain_switches = 0;
    uint64_t input_other_thread = 0, late_input_frames = 0;
    uint64_t actual_real = 0, actual_generated = 0, accepted_real = 0, accepted_generated = 0;
    uint64_t async_marks = 0, async_errors = 0, last_real_frame = 0, last_generated_frame = 0;
    uint32_t last_generated_index = 0;
    uint64_t input_samples = 0, render_boundaries = 0, render_misses = 0, device_fallbacks = 0;
    const char* fallback_reason = "none";
    int32_t present_result = -1;
    float sleep_ms = 0, sleep_p95 = 0;   // time the game's thread waited in the driver's Sleep (last 256 frames)
    float render_p95 = 0, gpu_frame_ms = 0; // driver report: frame start to GPU end (95th percentile), GPU frame time
    std::array<float, 3> mode_ms{};      // session mean of frame start to GPU end, by switch position (Off, On, On + Boost)
    std::array<uint64_t, 3> mode_frames{};
    std::array<float, 3> cpu_to_present_ms{};
    std::array<uint64_t, 3> cpu_to_present_frames{};
};
// Init thread only. Ready on every graphics card; on NVIDIA also reaches the official NVAPI entry points
// (system driver, process lifetime) for its reports and a game's own Reflex. Safe to call twice.
void Initialize();
// Hidden switch [latency] present_timed (default 1): 0 keeps NeuralAlias from timing Reflex at Present.
void SetPresentTimingAllowed(bool allowed);
void SetPacerAllowed(bool allowed);
bool UsesFramePacer();
float AppliedFrameGenWait();
// Low Latency Frame Pacing's own reading on any card: frame start to the card finishing it (ms, 0: none yet).
float PacerDelayMs();
// The menu's latency line, for every card: Off against On, or the plain reading when nothing had to wait.
void PacerReading(const Stats& s, char* text, size_t size);
void PacerCopy(ID3D12Fence*, uint64_t value);
void PacerGeneration(Submission, ID3D12Fence*, uint64_t value, unsigned count, uint64_t admission,
                     unsigned width, unsigned height, bool cut);
void PacerEnqueued(Submission, unsigned backlog, float blocked);
void PacerPresented(Submission, unsigned accepted, bool real, bool missed, float slot_ms,
                    unsigned replaced = 0, bool newer_real = false, float producer_period_ms = 0);
void LatestFrameQueued(IDXGISwapChain* chain);
// Fixed Frame Generation on a synced, tear-free chain: the presenter reports each shown group
// (pictures per real frame, the display's maximum refresh rate). The game's next frame is then held so
// real rate x multiplier stays at the screen's ceiling (frame_pacer.hpp RefreshHold). 0 clears it.
void FrameGenGroupShown(unsigned pictures_per_real_frame, float display_hz);
void SetRefreshHoldAllowed(bool allowed); // [diagnostics] fg_refresh_hold (default 1)
int RefreshHoldStatusLine(char* line, size_t size);
int PacerStatusLine(char* line, size_t size);
bool StopPacer();
// The driver's mode, Sleep and marker functions were all reached (an NVIDIA graphics card and driver).
bool DriverReady();
// The driver answers for the graphics card this game runs on. False when an NVIDIA driver is installed but
// the game runs on another make of card: its calls all fail, and Low Latency Frame Pacing runs without it.
bool DriverServes();
// Present binds the device, applies the switch and polls the driver's reports. With an engine adapter,
// Sleep belongs to the engine's simulation entry; without one, and without the game's own Reflex,
// Sleep is timed at the game's Present (GamePresentEnd below).
void Update(IUnknown* device, HWND window, bool menu_open);
void EngineBegin(uint64_t frame);
void EngineMark(uint64_t frame, Phase phase);
void GeneratedPresent(uint64_t frame, bool end);
Stats GetStats();

// Reflex timed at the game's Present, for any DX11 or DX12 game without Reflex of its own. Both
// Present hooks (Present and Present1, every API) call Begin before the game's Present and End after
// it returned; End waits in the driver's Sleep when Reflex is on. Nested and test presents, and the
// presenter's own presents are passed over. Nonblocking presents also skip this pacing sleep.
struct PresentToken {
    bool timed = false;  // this Present is the game's frame and NeuralAlias times Reflex for it
    uint64_t frame = 0;  // the frame its Present closes (0: none was started, e.g. the first Present)
    uint64_t binding_generation = 0;
    int frame_mode = -1;
    Microsoft::WRL::ComPtr<IUnknown> device;
};
PresentToken GamePresentBegin(IDXGISwapChain* chain, UINT flags, bool menu_open);
void GamePresentEnd(const PresentToken& token);

// These calls only identify when the game read input or began graphics work.
// No input values are passed. Source is an identity, never dereferenced here.
void NoteGameQueue(IDXGISwapChain* chain, ID3D12CommandQueue* queue);
void GameInputRead();
bool InputWindowOpen();
// Transfer the real frame exactly once, at inline presentation or job publication.
Submission TakeSubmission(IDXGISwapChain* chain);
void MarkPresentation(Submission shot, ID3D12CommandQueue* private_queue, unsigned generated_index,
                      bool end, HRESULT result = S_OK, bool worker = false);
bool DeferProxyWait(IDXGISwapChain* chain);
template<class F> HRESULT DirectPresent(IDXGISwapChain* chain, F&& call)
{
    const auto shot = TakeSubmission(chain);
    MarkPresentation(shot, nullptr, 0, false);
    const HRESULT hr = call();
    MarkPresentation(shot, nullptr, 0, true, hr);
    return hr;
}
extern thread_local const void* pending_graphics_source;
void FirstGameSubmission();
inline void GameGraphics(const void* source)
{
    if (source && source == pending_graphics_source) FirstGameSubmission();
}
}
