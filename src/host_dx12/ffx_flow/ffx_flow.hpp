#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <memory>

namespace na::ffx_flow {
// Every device with Shader Model 6.2 can run the search.
bool DeviceSupported(ID3D12Device*);
// AMD's own search shader joins a 64-thread block from one wave of 64 or two of 32. True where waves
// can be another size (Intel, Microsoft's software device): the passes without wave operations are used.
// VARIANT: flow/amd-any-lane-count
bool NeedsAnyLanes(ID3D12Device*);
// AMD FSR3-3.0.3 optical-flow shaders, unmodified. Explicit image pair:
// no CPU-side temporal state advances when a recorded list is discarded.
// Caller serializes recordings/submission on ONE direct queue, keeps this
// object/images alive through submission, and fences descriptor slots before reuse.
// Input: matching display-encoded RGB textures, NON_PIXEL_SHADER_RESOURCE.
// Output: 8x8 blocks, R16G16_SINT INTEGRAL PIXELS, current -> previous (NOT NVOFA S10.5).
class PairFlow {
public:
    PairFlow(); ~PairFlow();
    PairFlow(const PairFlow&)=delete;PairFlow& operator=(const PairFlow&)=delete;
    bool Init(ID3D12Device*,unsigned width,unsigned height,unsigned slots=8,bool any_lanes=false); // any_lanes: also where not needed (tests)    // Optional descriptor storage owned by one executable recording. The caller
    // may reuse a supplied heap only after its recording lease retires; null
    // preserves the original frame-slot API. Scratch remains on the same queue.
    // `search` false: only the scene-change passes run (another engine supplies the vectors for this
    // pair; SceneChange() is written exactly as with the search, Grid() is not).
    // Optional filtered histograms travel with the exact encoded images.
    // These are R32_FLOAT 2D textures in COPY_SOURCE on entry and return.
    // Without an exact match, previous_scene must be null.
    static constexpr unsigned kHistogramBins = 9 * 256;
    // The brightness pyramids of the two images for the search, kLumaLevels R8_UINT 2D textures each (width >> level by
    // height >> level, at least 1; unordered access allowed), in UNORDERED_ACCESS on entry and return. current_luma is
    // written from `current`. previous_luma is only read: it must be what an earlier recording with a search wrote for
    // exactly this `previous`, and counts only together with that image's previous_scene; null: both are made again.
    static constexpr unsigned kLumaLevels = 7;
    bool Record(ID3D12GraphicsCommandList*,ID3D12Resource* current,ID3D12Resource* previous,unsigned slot,
                Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>* recording_heap=nullptr,bool search=true,
                ID3D12Resource* previous_scene=nullptr,ID3D12Resource* current_scene=nullptr,
                ID3D12Resource* const* previous_luma=nullptr,ID3D12Resource* const* current_luma=nullptr);
    void Finish(ID3D12GraphicsCommandList*); // after consumers: return outputs to UAV, so discarded/replayed lists have no CPU state
    ID3D12Resource* Grid() const; // NPSR after Record, valid until next Record on this queue
    ID3D12Resource* SceneChange() const; // R32_UINT 3x1, NPSR; AMD's scene-change/history output
    const char* Error() const;
private:
    struct Impl;std::unique_ptr<Impl> p;
};
}
