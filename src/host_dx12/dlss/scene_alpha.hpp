// VARIANT: upscaler/keeps-scene-alpha
// The game's own fourth channel (alpha) carried across an upscaler that overwrites it.
//
// Why: many engines keep a second picture in the scene's alpha (how much each pixel glows, a mask for their later
// effects). DLSS hands it through untouched; FSR 3.1 writes 1 on every pixel, so such a game then sees "full glow"
// everywhere and the screen turns nearly white.
//
// How: after the upscaler, every output pixel keeps its colour and gets the alpha of the game's picture at the same place:
// the same texel at full size, a smooth sample (with the frame's jitter taken out) when the input is smaller.
#pragma once

#include "host_dx12/dlss/dlss_backend.hpp"

namespace na::dlss::scene_alpha {
// The formats that hold an alpha worth carrying, as the view to read and write it with; UNKNOWN when there is none.
constexpr DXGI_FORMAT View(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_UNORM: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
static_assert(View(DXGI_FORMAT_R16G16B16A16_TYPELESS) == DXGI_FORMAT_R16G16B16A16_FLOAT);
static_assert(View(DXGI_FORMAT_R11G11B10_FLOAT) == DXGI_FORMAT_UNKNOWN);

// Records the pass right after the upscaler, on its list, with the states it was given (inputs NON_PIXEL_SHADER_RESOURCE,
// output UNORDERED_ACCESS; both are left so). Changes the list's compute state and descriptor heaps, as the upscaler does.
// False when nothing was recorded; *why says the reason ("" = the picture has no alpha, nothing to do).
// The caller serializes calls (the backend's lock).
bool Record(ID3D12GraphicsCommandList* list, const EvalDesc& d, const char** why);
// The device goes away or the backend shuts down (nothing of it is on the GPU any more).
void Release();
} // namespace na::dlss::scene_alpha
