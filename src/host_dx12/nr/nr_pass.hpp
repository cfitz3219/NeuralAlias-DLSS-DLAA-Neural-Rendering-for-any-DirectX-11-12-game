// This module provides the non-FG Present fallback and submitted input snapshots.
#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>

namespace na::nr {

// NGX runtime entry points (the ORIGINAL functions of the loaded NGX core,
// not our detours), supplied by the proxy after the core is hooked.
struct Runtime {
    void* create_feature = nullptr;      // NVSDK_NGX_D3D12_CreateFeature
    void* evaluate_feature = nullptr;    // NVSDK_NGX_D3D12_EvaluateFeature
    void* release_feature = nullptr;     // NVSDK_NGX_D3D12_ReleaseFeature
    void* allocate_parameters = nullptr; // NVSDK_NGX_D3D12_AllocateParameters
    void* destroy_parameters = nullptr;  // NVSDK_NGX_D3D12_DestroyParameters
    void* get_capability_parameters = nullptr; // NVSDK_NGX_D3D12_GetCapabilityParameters
};
// Called before the owning NGX core shuts down; never call its freed objects again.
void OnRuntimeShutdown(const Runtime& runtime);
void SetRuntime(const Runtime& rt);
bool HasRuntime();

enum class FrameSource { External, Dx11, Dx12 };
struct GameFrame {
    FrameSource source = FrameSource::External;
    uint64_t ordinal = 0;
    bool submitted_scene = false; // current, non-stale scene on the presenting chain

    bool Matches(const GameFrame& guide) const
    {
        return source == guide.source && (source == FrameSource::External || (ordinal && ordinal == guide.ordinal));
    }
};

// Inputs seen at the DLSS evaluate (same meaning as capture::EvalInputs).
struct EvalInputs {
    ID3D12Resource* depth = nullptr;   // NPSR at call time
    ID3D12Resource* motion = nullptr;  // NPSR at call time
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    float mv_scale_x = 0, mv_scale_y = 0;
    uint32_t reset = 0;
    uint32_t depth_inverted = 0;
    // Subrect origins (0xFFFFFFFF = not supplied: treated as 0) and whether
    // motion vectors are at the render size (DLSS MVLowRes). Only the
    // rendered region is copied, so padded / dynamic-resolution inputs work.
    uint32_t depth_base_x = 0xFFFFFFFFu, depth_base_y = 0xFFFFFFFFu;
    uint32_t mv_base_x = 0xFFFFFFFFu, mv_base_y = 0xFFFFFFFFu;
    uint32_t mv_low_res = 1;
    GameFrame frame{};
    bool whole_grid = false;
};

// Both temporal effects consume the same scene. A game can finish
// reconstruction below the swap-chain size and enlarge it before the HUD.
// Allow at most one pixel of rounding on the shorter axis.
inline bool UniformEnlargement(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t w, uint32_t h)
{
    if (!rw || !rh || rw > ow || rh > oh || ow >= w || oh >= h) return false;
    const uint64_t x = uint64_t(ow) * h, y = uint64_t(oh) * w;
    return (x > y ? x - y : y - x) <= (w > h ? w : h);
}

enum class SceneMatch { Exact, Enlarged, WrongPicture, WrongSize };
inline SceneMatch MatchScene(GameFrame picture, const EvalInputs& in, uint32_t w, uint32_t h)
{
    if (!picture.Matches(in.frame)) return SceneMatch::WrongPicture;
    if (picture.source == FrameSource::External || (in.out_w == w && in.out_h == h)) return SceneMatch::Exact;
    if (!picture.submitted_scene || !in.whole_grid || !in.mv_low_res ||
        !UniformEnlargement(in.render_w, in.render_h, in.out_w, in.out_h, w, h)) return SceneMatch::WrongSize;
    return SceneMatch::Enlarged;
}

// True when the evaluate detour should read parameters and call OnEvaluate.
bool WantsInputs();
// Inside the DLSS evaluate detour, after the original evaluate, on the
// game's open list: copies depth + motion into our textures.
void OnEvaluate(ID3D12GraphicsCommandList* list, const EvalInputs& in);
// Called after a successful Reset, including when observation is disabled.
// No host lock or GPU wait: invalidates only this list's private-data token.
void OnCommandListReset(ID3D12GraphicsCommandList* list);

// Wrap the actual queue forward. Recording a future list is NOT a ready frame.
// Publish its inputs only after submission, serialized with OnPresent. Different
// producer/presentation queues use only already-completed snapshots; a busy
// producer is deferred without inserting any wait into the presentation queue.
// Snapshots are not reused until both copies and NR have completed; game queues
// never wait for NR. The host
// calls this for every ExecuteCommandLists; test hosts
// must do likewise. This does not consume the adapter's Execute subscription.
using ExecuteFn = void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn forward);

// At Present, before the original Present, with the back buffer in PRESENT
// state. Runs the pass on `queue` if enabled and healthy; otherwise returns
// immediately. `color_space` is the swap chain's last SetColorSpace1 value
// (DXGI_COLOR_SPACE_CUSTOM when never set).
void OnPresent(ID3D12CommandQueue* queue, ID3D12Resource* backbuffer, DXGI_COLOR_SPACE_TYPE color_space,
               GameFrame frame = {}, bool hud_free = false);

// Values passed to the last successful Present-path NR evaluation. No borrowed resources.
struct EvaluatedInputs {
    uint32_t guides_w, guides_h, output_w, output_h;
    float motion_x, motion_y;
    uint32_t inverted, reset, hdr_mode, paper_white, model, style, strength;
};

struct Stats {
    EvaluatedInputs evaluated;
    uint32_t runtime_present;   // entry points supplied
    uint32_t active;            // feature created and passes running
    uint32_t latched_off;       // a failure turned the pass off (reason below)
    uint32_t hdr;               // 1 = HDR10 transform path in use
    uint32_t width, height;     // pass extent
    uint64_t evaluates;         // NR evaluates submitted
    uint64_t skipped;           // frames skipped (no inputs / extent mismatch)
    uint64_t inputs_seen, input_overwrites, missing_inputs, busy_slots;
    uint64_t untracked_lists;  // initialization-only Reset tracking did not cover this implementation
    uint64_t gpu_submitted, gpu_completed;
    uint64_t input_submitted, input_completed, cross_queue_waits;
    float last_ms, avg_ms;      // GPU time of the whole pass (transform + NR)
    uint32_t gpu_samples;
    uint64_t restarts;          // times the model's own memory was started over
    uint64_t bridged;           // pictures without new DLSS inputs worked on with the last ones, instead of flashing
    char restart_reasons[96];   // "gap=3 scene=1"
    char reason[96];            // plain-language reason when not active
};
Stats GetStats();
// Evaluates submitted so far (cheap, no lock): a caller compares it around OnPresent to learn whether this
// frame's picture was actually changed.
uint64_t Evaluates();
// The host holds the pass back this frame for a reason of its own (plain words, shown in the menu): the
// picture passes untouched. The history restarts when it resumes, if DLSS was given pictures meanwhile. Not a failure.
void NoteWaiting(const char* reason);
// Clears a latch so the pass may try again (e.g. after the user re-enables).
void ResetLatch();
// Test-only failure after partial device allocation, before any GPU recording.
void FailNextDeviceInitializationForTests();
// Test seam (C12): builds the pass's device objects (compiling every shader) and
// records the 24/16-bit depth -> R32F conversion of a region on `list`.
bool RecordDepthToR32ForTests(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, DXGI_FORMAT view, ID3D12Resource* out,
                              uint32_t bx, uint32_t by, uint32_t w, uint32_t h);
// NVIDIA's feature for Neural Rendering exists (it is let go a moment after the pass is off).
bool Holding();
void Shutdown(); // releases the feature and all resources (game exit / tests)

} // namespace na::nr
