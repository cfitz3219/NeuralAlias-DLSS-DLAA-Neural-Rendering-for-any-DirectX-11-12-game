#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <d3d12.h>
#include <wrl/client.h>

namespace na::j2::sharpen {
struct Lookup;

struct Pass {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, 5> shaders;
    std::array<bool, 5> attempted{};
    std::shared_ptr<Lookup> lookup;
    uint32_t stride = 0;
    uint32_t slots = 0;
};

// The caller owns the pass and does not rewrite a slot until its commands retire.
bool Init(ID3D12Device* device, Pass& pass, uint32_t slots);
bool Record(ID3D12Device* device, Pass& pass, ID3D12GraphicsCommandList* list,
            ID3D12Resource* input, ID3D12Resource* output, uint32_t w, uint32_t h,
            uint32_t strength, DXGI_FORMAT format, uint32_t slot, uint32_t slots);
}

