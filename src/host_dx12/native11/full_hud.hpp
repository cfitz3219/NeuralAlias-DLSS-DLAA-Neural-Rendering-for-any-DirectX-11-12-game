#pragma once
// VARIANT: hud/drawn-again-at-full-size (DX11). The smaller window: the game draws its interface at the size it draws
// the scene (half the screen at Performance), and that small interface was enlarged and laid over the finished picture.
// Here every interface draw runs twice more at the screen's own size, over two backgrounds that differ by a known step,
// so its exact effect is known at full size: what it adds, and how much of the picture under it stays visible. The
// finished picture is put under it instead of the small one: text is drawn, not enlarged, and an effect over the whole
// screen (a tint, a flash) no longer brings the small raw picture back with it. DX12 does the same with j2/native_hud.
//
// hud_free.cpp knows where the interface starts and calls this under its own lock, on the game's immediate context:
//   Begin (at the copy point) -> Draw (each interface draw) -> Finish (at the final draw) or FinishDirect (at Present).
// What cannot be run again (a stream output, unordered views, an indirect draw) is left out; the paste compares the result
// with what the game drew, pixel by pixel, and keeps the enlarged interface where they disagree (fg/hud_paste).
#include <d3d11.h>
#include <d3d12.h>
#include <cstdint>

#include "host_dx12/native11/draw_replay.hpp"

namespace na::native11::full_hud {

using IssueDraw = void (*)(ID3D11DeviceContext* c, const draw_replay::DrawArgs& a, void* user);

// The screen's size while the smaller window lays the interface over its picture (asked for every frame; stops by itself
// when nobody asks any more). Any thread.
void Want(uint32_t out_w, uint32_t out_h);
bool Wanted();

void Begin(ID3D11DeviceContext* c, ID3D11Texture2D* scene); // `scene`: the picture before its interface, readable
void Draw(ID3D11DeviceContext* c, const draw_replay::DrawArgs& a, IssueDraw issue, void* user);
bool Replaying();                                           // the interface's draws are drawn again at the screen's size now
void Dropped();                                             // the copy point was not the last one: start again
// The final draw, which carries `sheet` to the shown picture, is run again at full size reading our layer instead.
void Finish(ID3D11DeviceContext* c, ID3D12Device* effects, ID3D11Resource* sheet, const draw_replay::DrawArgs& a, IssueDraw issue, void* user);
// The interface was drawn straight onto the shown picture: the layer is the result.
void FinishDirect(ID3D11DeviceContext* c, ID3D12Device* effects);
// End of the frame. True when this frame's pair is complete.
bool EndFrame();
// The last complete pair: the interface at full size, and how much of the picture under it stays visible (per channel).
// Both COMMON at rest. False when this frame has none.
bool Pair(ID3D12Resource** drawn, ID3D12Resource** keep);
void Release();
int FormatStatus(char* out, size_t capacity);

} // namespace na::native11::full_hud
