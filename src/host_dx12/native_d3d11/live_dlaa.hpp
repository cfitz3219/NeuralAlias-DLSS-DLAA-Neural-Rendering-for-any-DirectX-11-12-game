#pragma once
#include <cstddef>
#include <cstdint>

struct IDXGISwapChain;
struct ID3D12CommandQueue;
struct ID3D12Resource;
namespace na::native11 { struct SceneFrame; struct PresentReceipt; }

namespace na::native_d3d11 {
bool EvaluateFrame(void* user, void* context, const native11::SceneFrame& frame);
// The longest the game's thread has waited in one EvaluateFrame call, in ms (first-time set-up runs on
// its own thread: this stays small). Logged as `first_setup` when a call takes 100 ms or more.
uint64_t LongestCallMs();
enum class PresentPicture { Game, WithHome };
void CapturePresent(IDXGISwapChain* swap, ID3D12CommandQueue* fallback_queue,
                    const native11::PresentReceipt& receipt, PresentPicture picture, bool presenter_owned = false);
// Tells the scene finder what [j2] camera says (settings.hpp): whether a frame needs a camera to
// be handed over, or whether one is looked for at all. Cheap; called at install and at every
// present, so the menu's choice takes effect on the next frame.
void SyncCameraUse();
// The frame the hand-over worker records (if any) is finished, and its results applied, before this returns. Called at
// the start of the game's present and resize, before any of our present-time GPU work: that work may wait for the game's
// D3D11 work, which waits for the worker's signal.
void FinishHandover();
// The game's screen is about to take another size, on a card without room for two sizes: our pictures of the size before are
// given back now, before the game makes its new ones. What Direct3D 11 makes while the card is over its budget lands in
// ordinary memory and stays there (about 330 MB of "shared" memory more, and 36 pictures a second instead of 85, for good).
void LetGoForResize();
void NoteGamePresent();
int FormatStatus(char* out, size_t capacity);
void ReportEffectsDeviceRemoval(); // status worker
bool FormatMenuStatus(char* out, size_t capacity);
uint32_t StartFailure(); // core/start_failure.hpp Step of the last start that failed; 0 when it worked
// DLSS Quality / Performance on this route (the fold, core/fold_shading.hpp): the Home menu's line, and
// the texture-detail step a level adds to the game's samplers (0 for DLAA, -1 while a level is on screen).
bool FoldRefused(uint32_t level);
void FoldStatus(char* out, size_t capacity);

// Smaller-window upscaling on this route. While the presenter shows the game's whole picture drawn small, DLSS runs
// once at Present on the finished picture instead of inside the frame: `level` 1 Quality, 2 Performance (the jitter
// sequence's length), 0 back to DLAA inside the frame. The frame keeps its own picture; its depth, motion and jitter
// are kept for PresentUpscale.
void SetPresentDeferred(uint32_t level);
// The presenter's upscaler for a DX11 proxy chain (present::UpscaleFn): this frame's picture (rw x rh, PRESENT) into
// `out` (ow x oh, NON_PIXEL_SHADER_RESOURCE in, PRESENT out) with DLSS and the frame's own depth, motion and jitter.
// false leaves `out` untouched (the presenter then stretches the picture), with the reason in PresentStatus.
bool PresentUpscale(ID3D12CommandQueue* queue, ID3D12Resource* frame, uint32_t rw, uint32_t rh,
                    ID3D12Resource* out, uint32_t ow, uint32_t oh, bool hdr, void* user);
// The scene colour's size of the frame being presented (or the one before); false when no scene was handed over.
bool SceneSize(uint32_t* w, uint32_t* h);
// One line: frames upscaled at Present, refused, and the last reason.
void PresentStatus(char* out, size_t capacity);
}
