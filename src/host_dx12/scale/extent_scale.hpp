// Moving a draw's viewport, clipping and size constants from one picture size to another.
#pragma once
#include <d3d12.h>
#include <cstdint>
#include <string>
#include <vector>

namespace na::scale {
struct Extent {
    uint32_t width = 0, height = 0;
    bool operator==(const Extent& b) const { return width == b.width && height == b.height; }
};
bool ScaleViewport(const D3D12_VIEWPORT& native, Extent from, Extent to, D3D12_VIEWPORT& reduced);
bool ScaleScissor(const D3D12_RECT& native, Extent from, Extent to, D3D12_RECT& reduced);
enum class Scalar { Float, UInt };
enum class Dimension { Width, Height, InverseWidth, InverseHeight };
struct ConstantPatch {
    uint32_t offset = 0;
    Scalar scalar = Scalar::Float;
    Dimension dimension = Dimension::Width;
    Extent native, reduced; // input and output constants can have different extents
};
// Explicit, per-operation patch plan. No search/replace of coincidentally equal
// bytes. Validates ALL entries first; source and destination stay unchanged on
// failure. Returned bytes belong to the caller and must be bound in an owned
// upload allocation, never written back into a shared game constant buffer.
bool PatchConstants(const void* source, size_t bytes, const std::vector<ConstantPatch>& patches,
    std::vector<uint8_t>& destination, std::string& error);
} // namespace na::scale
