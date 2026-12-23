#pragma once
// Pipelines built ahead. A DirectX 12 game compiles its pipelines while it loads, very often one after
// another on one thread. The graphics driver keeps the results, but throws them away with every driver
// update (and Windows or the user may clear them), and then the game sits on a black screen for half a
// minute while one processor core does all the work. NeuralAlias remembers what each pipeline is made of
// (core/pipeline_store.hpp) and, at the next launch, builds them on several threads as soon as the game has
// its device, so the driver already has the result when the game asks. The game's own calls are untouched:
// it always creates its own objects, and a pipeline nobody remembered is simply compiled as before.
#include <cstdint>
#include <vector>
#include <windows.h>
#include <d3d12.h>

namespace na::pipelines {

// The driver's own creation calls, past our hooks.
struct Create {
    HRESULT (*root)(ID3D12Device*, const void*, SIZE_T, ID3D12RootSignature**);
    HRESULT (*graphics)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, ID3D12PipelineState**);
    HRESULT (*compute)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, ID3D12PipelineState**);
    HRESULT (*stream)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, ID3D12PipelineState**);
};

void Enable();                 // once, at start-up, before the game has a device: reads what is remembered
bool Enabled();
void Stop();                   // nothing more is built or remembered in this launch (the last one ended in a crash)
// The game made a root signature on this device: start building there. Once it has made a pipeline on one, that is the
// device it draws with; until then a newer one takes over (a game may first make one only to look at the card).
void DeviceReady(ID3D12Device* device, const Create& create, bool made_a_pipeline);
int64_t Now();                 // clock for `began` below
// The game created this pipeline (`d` as it was sent to the driver, `root` = its serialized root signature,
// empty when embedded). `began`: Now() before the driver was asked.
void Asked(const std::vector<uint8_t>& root, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, int64_t began);
void Asked(const std::vector<uint8_t>& root, const D3D12_COMPUTE_PIPELINE_STATE_DESC& d, int64_t began);
void Asked(const std::vector<uint8_t>& root, const D3D12_PIPELINE_STATE_STREAM_DESC& d, int64_t began);
void FirstFrame();             // the game draws: the rest is built quietly
void ProcessExiting();

} // namespace na::pipelines
