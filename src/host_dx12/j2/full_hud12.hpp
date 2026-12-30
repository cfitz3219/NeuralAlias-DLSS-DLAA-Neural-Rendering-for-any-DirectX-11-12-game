#pragma once
// VARIANT: hud/drawn-again-at-full-size (DX12), the twin of native11/full_hud. The smaller window: every interface draw
// runs twice more at the screen's own size, in the game's own recording and right after its copy point, over two
// backgrounds a known step apart. That gives the interface at full size and how much of the picture under it stays
// visible, whatever the game does with the picture afterwards (its final draw is run again reading our layer).
//
// live_dlaa_hud.cpp knows where the interface starts and calls, under HostWorkScope on the recording thread:
//   Begin (right after the copy) -> Draw (each interface draw of that recording) -> Finish (at the final draw), or nothing
//   more where the interface goes straight onto the shown picture: the layer is the result.
// Submitted makes it usable; Resolve, in our own list at Present, makes the pair the paste reads (fg/hud_paste). What
// cannot be run again is left out; the paste keeps the enlarged interface wherever the two disagree.
#include <d3d12.h>
#include <cstddef>
#include <cstdint>

#include "host_dx12/observe/shader_operation.hpp"

namespace na::j2::full_hud12 {

// The screen's size while the smaller window lays the interface over its picture; asked for at every present.
void Want(uint32_t out_w, uint32_t out_h);
bool Wanted();

// `scene`: the picture before its interface, in `state` (left in it). `direct`: the interface goes onto the shown picture.
void Begin(ID3D12GraphicsCommandList* l, ID3D12Resource* scene, D3D12_RESOURCE_STATES state, bool direct);
void Draw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call);
bool Replaying(ID3D12GraphicsCommandList* l); // this list's interface draws are drawn again at the screen's size
void Dropped(ID3D12GraphicsCommandList* l); // the copy point was not the last one of this recording
// Before the game's final draw is recorded. False: the game's state could not be put back.
bool Finish(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t sheet, DXGI_FORMAT shown);
void Submitted(uint64_t list, uint64_t recording);

// Our own list at Present: the interface at full size and what it leaves visible (both NON_PIXEL_SHADER_RESOURCE until
// Resolved). `readable`: a picture that is already in that state. False: this frame has none, and nothing was recorded.
bool Resolve(ID3D12GraphicsCommandList* l, ID3D12Resource* readable, uint32_t out_w, uint32_t out_h, ID3D12Resource** drawn, ID3D12Resource** keep);
void Resolved(ID3D12GraphicsCommandList* l);
void Present(); // once at every present, at any level: gives everything back when nobody asks any more
int FormatStatus(char* out, size_t capacity);

} // namespace na::j2::full_hud12
