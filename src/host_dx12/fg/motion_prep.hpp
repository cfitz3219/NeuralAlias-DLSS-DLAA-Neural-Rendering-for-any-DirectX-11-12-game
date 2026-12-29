// Prepare camera-independent motion for Frame Generation. Preserve measured
// stationary surfaces and map invalid measurements to zero. The guide used
// by still-area steadying keeps the full vector. The interpolation guide
// attenuates subpixel noise continuously in display-pixel units.
#pragma once

#include "core/door.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

namespace na::fg {

class MotionPrep {
public:
    // `in` NON_PIXEL_SHADER_RESOURCE (stays). Outputs are made at the input's size and format and left in
    // NON_PIXEL_SHADER_RESOURCE. mv_scale: value * mv_scale = display pixels for the dead-zone test. false = not done (format without
    // typed UAV stores, or no resources): the caller hands Frame Generation `in` unchanged.
    bool Record(ID3D12GraphicsCommandList* list, ID3D12Device* device, ID3D12Resource* in, float mv_scale_x, float mv_scale_y,
                float deadzone_px, uint32_t page);
    ID3D12Resource* Filled() const { return filled_.Get(); }
    ID3D12Resource* ForFg() const { return for_fg_.Get(); }
    static constexpr uint32_t kPages = 16;
    // The outputs are replaced only when the input's size or format changes; the caller retires the old ones.
    void Release() { filled_.Reset(); for_fg_.Reset(); }

private:
    bool init(ID3D12Device* device);
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> filled_, for_fg_;
    uint32_t inc_ = 0;
    na::door::Door door_; // a set-up that failed is tried again (core/door.hpp)
};

} // namespace na::fg
