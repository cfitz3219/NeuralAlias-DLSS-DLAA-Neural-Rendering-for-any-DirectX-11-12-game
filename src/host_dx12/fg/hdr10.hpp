#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::fg {

// Owns the two HDR10 surfaces for one NVIDIA feature. The real picture and the
// presenter's interpolation slots stay in their original scRGB format.
class Hdr10 {
public:
    static constexpr uint32_t kPages = 8, kOutputs = 5;
    bool Init(ID3D12Device* device, uint32_t width, uint32_t height);
    ID3D12Resource* Input() const { return input_.Get(); }
    ID3D12Resource* Output() const { return output_.Get(); }
    void Encode(ID3D12GraphicsCommandList* list, ID3D12Resource* source, uint32_t page);
    void Decode(ID3D12GraphicsCommandList* list, ID3D12Resource* target, uint32_t page, uint32_t slot);

private:
    void Dispatch(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target,
                  uint32_t pair, ID3D12PipelineState* pipeline);
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> encode_, decode_;
    Microsoft::WRL::ComPtr<ID3D12Resource> input_, output_;
    uint32_t width_ = 0, height_ = 0, stride_ = 0;
};
} // namespace na::fg
