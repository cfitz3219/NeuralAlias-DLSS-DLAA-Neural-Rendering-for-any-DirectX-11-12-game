#pragma once
// VARIANT: overlays/places-glide (DX12), the twin of native11/gliding. core/gliding_places.hpp says what and why. Each of
// the game's flat draws onto a picture of the screen's size is asked for its place while it is recorded, and recorded with
// its viewport moved by less than one unit of the interface. Draws into the scene before DLSS are left alone.
#include <d3d12.h>
#include <cstdint>

#include "host_dx12/observe/shader_operation.hpp"

namespace na::j2::gliding12 {

void Configure(bool on);
bool Idle(uint64_t pipeline);                        // this pipeline's draws need no look now
// Around the game's draw, on the recording thread, under HostWorkScope. Ask first, before the interface's copies are made:
// they ask Shift. Move sets the viewport, After puts the game's back.
void Ask(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call);
void Shift(ID3D12GraphicsCommandList* l, float& x, float& y);
void Move(ID3D12GraphicsCommandList* l);
void After(ID3D12GraphicsCommandList* l);
void Replayed();                                     // an interface draw was drawn again at the screen's size
void HandedOver();                                   // DLSS's result is in the scene (or on its way to it)
void EndFrame();                                     // once at every present

} // namespace na::j2::gliding12
