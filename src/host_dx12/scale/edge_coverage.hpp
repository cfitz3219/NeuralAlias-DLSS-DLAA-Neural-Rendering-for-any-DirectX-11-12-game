#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::scale {

// Repairs a confirmed one-pixel coverage gap in an owned reconstruction input.
// Each scratch set belongs to a separately fenced recording slot.
class EdgeCoverage {
public:
    struct Scratch {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
        Microsoft::WRL::ComPtr<ID3D12Resource> column, row;
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };

    bool Init(ID3D12Device* device);
    // Color and R32 depth enter and leave in NON_PIXEL_SHADER_RESOURCE.
    // The caller owns the color copy and must retire the slot before using it again.
    bool Record(ID3D12GraphicsCommandList* list, Scratch& scratch,
                ID3D12Resource* color, ID3D12Resource* depth, uint32_t width, uint32_t height,
                float jitter_x, float jitter_y, bool reversed_depth);

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    bool Prepare(Scratch& scratch, uint32_t width, uint32_t height, DXGI_FORMAT format);
};

} // namespace na::scale
