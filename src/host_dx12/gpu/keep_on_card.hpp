#pragma once
// Memory of ours that is read or written for every picture shown: Windows is asked to move it out of the card's own
// memory last. Sniper Elite Resistance, 2027-01-02: steps whose pictures lay outside the card took 10 to 60 times as long.
// Only an order of preference: nothing is pinned, and a refusal changes nothing.
#include <d3d12.h>
#include <wrl/client.h>

namespace na::gpu {
inline bool KeepOnCard(ID3D12Device* device, ID3D12Pageable* memory)
{
    Microsoft::WRL::ComPtr<ID3D12Device1> d1;
    const D3D12_RESIDENCY_PRIORITY last = D3D12_RESIDENCY_PRIORITY_MAXIMUM;
    return device && memory && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d1))) && SUCCEEDED(d1->SetResidencyPriority(1, &memory, &last));
}
} // namespace na::gpu
