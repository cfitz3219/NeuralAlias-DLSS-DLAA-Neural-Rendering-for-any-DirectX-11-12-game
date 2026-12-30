#pragma once
// VARIANT: overlays/places-glide (DX12), the observer's part: what the draw about to be recorded was handed that can say
// where on the screen it goes (core/placed_draw.hpp): its constants, and vertices the processor writes.
#include <d3d12.h>
#include <cstdint>

#include "core/placed_draw.hpp"

namespace na::observe {

struct FlatDraw {
    uint64_t pipeline = 0, target = 0, picture = 0;  // picture: the first texture it can read, 0 none
    uint32_t targets = 0, width = 0, height = 0;     // of its one target
    uint32_t scene_width = 0, scene_height = 0;
    bool writes_depth = false, graphics = false;
    uint32_t viewport_count = 0;
    D3D12_VIEWPORT viewport{};
    struct Block { uint64_t resource = 0, offset = 0; uint32_t size = 0; } blocks[6];
    uint32_t block_count = 0, own_size = 0;
    uint8_t own[neural_alias::kFlatBytes]{};         // numbers written into the list itself
    uint64_t vertices = 0, vertices_offset = 0;
    uint32_t vertices_size = 0, stride = 0;
};
bool ListFlatDraw(ID3D12GraphicsCommandList* l, uint64_t scene, FlatDraw& out);

} // namespace na::observe
