#pragma once
// VARIANT: overlays/drawn-after-dlss (DX11). core/late_overlay.hpp says which draws and why. Here: the game's own draw is
// issued without its red, green and blue, so that the scene's alpha and every stencil mark it leaves stays the game's; the same draw is issued into a
// layer of ours, without the scene's shift and one pixel at a time; and the layer is laid over the scene colour right after
// DLSS's result is back in it. The game's immediate context and its thread only, under the provider's own-work guard.
#include <d3d11.h>
#include <cstddef>
#include <cstdint>

#include "core/late_overlay.hpp"

namespace na::native11::late_overlays {

// Every frame, from the consumer. `off`: a reason to leave the pieces in the scene (null: none). `samples`: 1, 2 or 4.
void Configure(bool on, const char* off, uint32_t samples);
bool Watching();      // whether draws are to be asked about at all
bool Open();          // a piece was taken and the layer is not laid on yet

struct Draw {
    uint64_t scene_colour = 0;                  // identity, for the log
    D3D11_VIEWPORT viewport{};                  // the game's own, without the scene's shift
    bool mark = false;                          // it paints nothing: the layer gets its stencil mark only
    bool cover = false;                         // opaque: the scene gets it as ever, and the layer loses what is under it
    bool writes_depth = false;                  // see-through, and the scene's depth is changed by it
};
using Issue = void (*)(void* user);

// What the rule needs to know of the bound blend and stencil state. False: it could not be read.
bool ReadStates(ID3D11DeviceContext* c, neural_alias::LateFacts& f);
// Around the game's draw. Before: true when it may go into the layer; its colours are then off until After.
bool Before(ID3D11DeviceContext* c, const Draw& d);
void After(ID3D11DeviceContext* c, const Draw& d, bool follower, Issue issue, void* user);
void Refused(ID3D11DeviceContext* c, neural_alias::LateAnswer why); // if a layer is open it is laid on now, before the draw
void Failed(ID3D11DeviceContext* c);                               // Before said no (the reason is in the log)
bool Handed();                                                      // this frame's scene was handed over
bool SeeThrough(ID3D11DeviceContext* c);                            // the bound blend state lets what is under a draw show through
void DepthDrawn(ID3D11DeviceContext* c, uint32_t depth_func);       // an opaque depth-writing draw into the scene while the layer is open
void Clearing(ID3D11DeviceContext* c, ID3D11DepthStencilView* view, uint32_t flags, bool before); // around the game's clear of a depth picture
void Compose(ID3D11DeviceContext* c, bool early = false);           // early: before DLSS, because the scene is needed now
void HandedOver(bool ordinary);                                     // the hand-over took place (and DLSS's result is in the scene)
void EndFrame(ID3D11DeviceContext* c);
void Release();
uint32_t Taken();

} // namespace na::native11::late_overlays
