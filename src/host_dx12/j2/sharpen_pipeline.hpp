#pragma once

#include <array>
#include <cstdint>
#include <d3d12.h>
#include <vector>
#include <wrl/client.h>

namespace na::j2::sharpen {
struct Pass {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, 6> shaders;
    std::array<bool, 6> attempted{};
    uint32_t stride = 0;
    uint32_t slots = 0;
};

// What the input's values are. AsStored: sharpened as they are. Srgb, Pq: a finished picture's display values, sharpened in light.
enum class Values : uint32_t { AsStored, Srgb, Pq };

// The caller owns the pass and does not rewrite a slot until its commands retire.
bool Init(ID3D12Device* device, Pass& pass, uint32_t slots);
bool Record(ID3D12Device* device, Pass& pass, ID3D12GraphicsCommandList* list,
            ID3D12Resource* input, ID3D12Resource* output, uint32_t w, uint32_t h,
            uint32_t strength, DXGI_FORMAT format, uint32_t slot, uint32_t slots, Values values = Values::AsStored);

// ---- The finished picture (Quality and Performance: the upscaled, or stretched, full-size picture at Present) ----
// Every in-frame route says which scene it works on: whether its colour is linear light, and that there is one now (a menu
// or a film without a scene is not sharpened at DLAA either).
void NoteScene(DXGI_FORMAT scene_color);
bool SceneNow();
Values ValuesOf(DXGI_FORMAT picture, bool hdr);

struct Picture {
    Pass pass;
    Microsoft::WRL::ComPtr<ID3D12Resource> scratch;                 // COPY_DEST at rest
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> kept;       // the scratch each slot's work uses, until the slot is used again
};
// Sharpens `picture` (UNORDERED_ACCESS before and after) where it is, at the slider's strength, on any graphics card.
// False: nothing was recorded (0 %, no scene, or the pass could not be made).
bool RecordPicture(ID3D12Device* device, Picture& state, ID3D12GraphicsCommandList* list, ID3D12Resource* picture,
                   bool hdr, uint32_t slot, uint32_t slots);
}

