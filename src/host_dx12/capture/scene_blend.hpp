#pragma once

#include <cstdint>
#include <dxgiformat.h>

namespace na::capture::scene_blend {
constexpr uint32_t kBands = 4, kMaxPairs = 32, kMaxFrames = 8;
constexpr uint32_t BandRows(uint32_t height)
{
    return height / (2 * kBands) < 8 ? height / (2 * kBands) : 8;
}
constexpr uint32_t BandStart(uint32_t height, uint32_t rows, uint32_t band)
{
    return static_cast<uint32_t>(uint64_t(2 * band + 1) * (height - rows) / (2 * kBands));
}
constexpr uint32_t BytesPerPixel(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 4;
    default: return 0;
    }
}

// Manual F8 uses the same four bands above and below the blended draw on both APIs.
void ArmDx12(const wchar_t* directory, uint32_t frames);
void PollDx12(bool game_present);
} // namespace na::capture::scene_blend
