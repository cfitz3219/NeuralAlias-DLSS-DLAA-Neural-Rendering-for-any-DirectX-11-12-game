#pragma once
#include <cstdint>
#include <d3d12.h>

// VARIANT: motion/moves-but-not-measured (core/unseen_motion.hpp says what and why). One D3D12 pass for the DX11 and the DX12
// route, right after DLSS at full size and before the sharpener.
namespace na::j2::unseen {
struct Inputs {
    ID3D12Device* device = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource* color = nullptr;   // the picture DLSS was given, NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* motion = nullptr;  // the motion DLSS was given, NON_PIXEL_SHADER_RESOURCE; times the scale: pixels
    ID3D12Resource* output = nullptr;  // DLSS's picture, UNORDERED_ACCESS before and after; DLSS is done with it
    float motion_scale_x = 1, motion_scale_y = 1, jitter_x = 0, jitter_y = 0;
    uint32_t width = 0, height = 0;    // of all three
    uint64_t frame = 0;
    bool linear = false;               // the picture holds linear light
    bool reset = false;                // DLSS's history began anew
    uint32_t slot = 0, slots = 0;      // the caller does not rewrite a slot until its commands retire
    const char* api = "";
};
// Changes the list's descriptor heaps, compute root signature and pipeline. False: nothing was recorded.
bool Record(const Inputs&);
}
