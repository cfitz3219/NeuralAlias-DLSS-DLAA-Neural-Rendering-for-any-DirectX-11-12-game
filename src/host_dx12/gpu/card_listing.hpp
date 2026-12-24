// One graphics card can be listed twice: a virtual screen (a streaming or remote display driver) gets an entry of
// its own that carries the card's name, although it only shows pictures and borrows the card to draw. NVIDIA's
// runtimes refuse to start on such an entry, and a picture shared with the card's own entry cannot be opened on it.
// A game that picks it (some take the last or the "largest" one) is given the card itself.
#pragma once
#include <dxgi.h>
#include <wrl/client.h>

namespace na::gpu {
// The entry of the card behind `asked` when `asked` only shows pictures; null: `asked` is a card of its own, or the
// card behind it is not listed. Never answers one real card with another.
Microsoft::WRL::ComPtr<IDXGIAdapter> CardBehind(IUnknown* asked);

// DX12: the same answer for D3D12CreateDevice. Once, before the game makes its device. DX11's is in on12/d3d11_on12.cpp.
bool InstallCardListing();

// Tests: what the system says an entry is (the KMTQAITYPE_ADAPTERTYPE bits), so a virtual screen's entry can be played
// on a PC without one. Null: ask the system.
using KindFn = bool (*)(LUID entry, UINT* bits);
void SetKindForTest(KindFn fn);
} // namespace na::gpu
