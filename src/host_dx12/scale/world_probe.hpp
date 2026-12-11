#pragma once

#include "core/referee_world_check.hpp"
#include <d3d12.h>
#include <wrl/client.h>

namespace na::scale {

// Samples the game-facing picture before the overlay. Own lists and descriptors
// leave game recordings alone. Map is used only for a completed fence.
class WorldProbe {
public:
    bool Prepare(ID3D12Device* device);
    bool Submit(ID3D12CommandQueue*, ID3D12Resource*, uint64_t tag, bool owned = false);
    bool Poll(uint64_t& tag, referee::WorldGrid& cells);

private:
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct Slot {
        Ptr<ID3D12CommandAllocator> allocator;
        Ptr<ID3D12GraphicsCommandList> list;
        Ptr<ID3D12DescriptorHeap> heap;
        Ptr<ID3D12Resource> values, readback, owned_picture;
        uint64_t tag = 0, fence = 0;
    };
    std::array<Slot, 3> slots_;
    Ptr<ID3D12Device> device_;
    Ptr<ID3D12RootSignature> root_;
    Ptr<ID3D12PipelineState> pipeline_;
    Ptr<ID3D12Fence> fence_;
    uint64_t next_ = 1;
    bool failed_ = false;
};

} // namespace na::scale
