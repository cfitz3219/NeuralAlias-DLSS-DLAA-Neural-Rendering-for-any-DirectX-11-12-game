#pragma once
// VARIANT: overlays/drawn-after-dlss (DX12), the twin of native11/late_overlays. core/late_overlay.hpp says which draws and
// why. The game's own draw is recorded without its red, green and blue, so that the scene's alpha and every stencil mark it leaves stays the game's; the
// same draw is recorded into a layer of ours, without the scene's shift and one pixel at a time; and the layer is laid over
// the scene colour right after DLSS's result is back in it: in the game's list, in our own, or, when DLSS missed the frame,
// in a small list of its own before the first list that reads the scene.
//
// The pieces of a frame belong to one recording. Others laid over the same picture in another one are in no known order with
// them: the layer is then not used for a while.
#include <d3d12.h>
#include <cstdint>

#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/observe/shader_operation.hpp"

namespace na::j2::late_overlays12 {

// Every frame. `off`: a reason to leave the pieces in the scene (null: none). `samples`: 1, 2 or 4.
void Configure(bool on, const char* off, uint32_t samples);
bool Idle(uint64_t pipeline);          // this pipeline's draws need no look now

// Around the game's draw (the operation hook, under HostWorkScope). After: false when the scope is not ours.
void Before(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, na::observe::ShaderScope& scope);
bool After(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, na::observe::ShaderScope& scope);
void Unseen(ID3D12GraphicsCommandList* l);                    // an indirect draw or a bundle is about to be recorded
void Clearing(ID3D12GraphicsCommandList* l, uint64_t depth, uint32_t flags, bool before); // around the game's clear of a depth picture
void Closing(ID3D12GraphicsCommandList* l);                   // before the game closes the recording
void PassBegins(ID3D12GraphicsCommandList* l, bool into_scene); // a render pass: nothing of ours can stand inside it

struct Scene {
    ID3D12Resource* colour = nullptr; uint64_t colour_id = 0; uint32_t colour_state = 0;
    ID3D12Resource* depth = nullptr; uint64_t depth_id = 0; uint32_t depth_state = 0; // depth: its first plane
    bool ordinary = false;             // DLSS's result went back into the scene colour, at the scene's own size
};
// DLSS's result has just been recorded into `l`: the game's own list (`lists` null), or ours after lists[0, upto).
void HandedOver(ID3D12GraphicsCommandList* l, ID3D12CommandList* const* lists, UINT upto, const Scene& scene);
// The game's submission, passed on: with the layer laid on first where DLSS did not come.
void Submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn forward);
void LetGoForResize();                 // the game changes the size of its screen: nothing of its pictures is held on to
void EndFrame();                       // once at every present

} // namespace na::j2::late_overlays12