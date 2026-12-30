#pragma once
// VARIANT: overlays/places-glide (DX11). core/gliding_places.hpp says what and why, core/placed_draw.hpp where a place is
// read. After DLSS's result is back in the scene, each of the game's flat draws onto a picture of the screen's size is
// asked for its place, and drawn through a viewport moved by less than one unit of the interface. The immediate context and
// its thread only.
#include <d3d11.h>
#include <cstdint>

namespace na::native11::gliding {

struct Draw {
    bool indexed = false;
    uint32_t count = 0, instances = 1, start = 0;
    int32_t base = 0;
    const void* pixel_shader = nullptr;
    D3D11_VIEWPORT viewport{};
    struct Constants { ID3D11Buffer* buffer = nullptr; uint32_t first = 0, count = 0; } constants[14]; // the vertex program's; in steps of 16 bytes
};

void Configure(bool on);
bool Watching();                                                   // this picture's draws are to be asked
// The game's functions, unhooked: the draw's constants and vertices are read through them.
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
bool Ask(ID3D11DeviceContext* c, const Draw& d, MapFn map, UnmapFn unmap, float& dx, float& dy);
bool WantsUploads(bool after_handover);                            // buffers the game updates whole are to be told
void Uploaded(ID3D11Resource* r, const void* bytes);
void Replayed();                                                   // an interface draw was drawn again at the screen's size
void EndFrame(bool handed_over);
void Release();

} // namespace na::native11::gliding
