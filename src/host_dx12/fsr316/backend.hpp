#pragma once

#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/fg/frame_gen.hpp"

#include <memory>

namespace na::fsr316 {
// AMD's signed x64 effect libraries live in fsr316/ beside the host module.
// The DX11 bridge passes its same-adapter DX12 device to these same functions.
// AMD's upscaler file is in fsr316/ (the installer's FSR 3.1 choice put it there). Loads nothing.
bool Installed();
// The card `device` draws on. False when it cannot be asked.
bool Card(ID3D12Device* device, bool* nvidia, bool* software);
// The card-only choice (no player's choice): FSR on a hardware card that is not NVIDIA's.
bool SelectFor(ID3D12Device* device);
bool ProbeUpscale(ID3D12Device* device);
bool ProbeGeneration(ID3D12Device* device);
uint64_t EstimateGenerationMemory(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format);
fg::RuntimeFile GenerationFile();
const char* ValidatePlanes(ID3D12Device* device, const dlss::EvalDesc& frame);
uint32_t UpscaleFlags(const dlss::EvalDesc& frame);
void* CreateUpscale(ID3D12Device* device, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t flags);
void DestroyUpscale(void* handle);
bool Upscale(void* handle, ID3D12GraphicsCommandList* list, const dlss::EvalDesc& frame, bool reset);
// VARIANT: upscaler/light-pass-on-slow-chips (dlss/light_pass.hpp): NeuralAlias's own light pass in FSR's place where FSR
// is measured to take too long on this card. The player's choice: 0 by that measurement, 1 always FSR, 2 always the light pass.
void SetLightChoice(uint32_t choice);
bool LightRunning(); // the newest frame was made by the light pass
bool TooSlowHere();  // FSR was measured as too slow on this card
// The queue the frames run on, for the clock of its time stamps. Called with every submission; does its work once.
void NoteQueue(ID3D12CommandQueue* queue, ID3D12Device* device);
bool Optimal(uint32_t w, uint32_t h, dlss::Quality quality, dlss::OptimalSettings* out);

// Frame Generation's provider is made one at a time in the whole process: a changed request waits for the one being made
// (nobody can stop AMD's library half-way) and then starts with what is wanted by that time. True while one is being
// made, also one that nobody wants any more. The wait answers false when it is still being made after `timeout_ms`.
bool GenerationStarting();
bool WaitGenerationStarted(uint32_t timeout_ms);

// The caller serializes generation, submission receipts and destruction and
// supplies the presenter's actual completion fence for each recorded use.
class Generation {
public:
    bool Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const fg::FrameInfo& frame,
                const fg::EvalInputs& inputs, ID3D12Resource* depth, ID3D12Resource* motion,
                ID3D12Resource* output, bool reset, bool* show, const char** why);
    void Submitted(ID3D12GraphicsCommandList* list, ID3D12Fence* fence, uint64_t value);
    void Retry() { retry_ = failure_ != nullptr; }
    bool Shutdown(); // refuses while recorded work lacks a completed submission
private:
    // The provider is made on a thread of its own: the first one takes AMD's library seconds, and the game goes on
    // meanwhile. Either side may be the last to let go of what it made.
    struct Creation;
    enum class Begin { Started, Waiting, Failed }; // Waiting: another one is still being made
    Begin Start(ID3D12Device* device, const fg::FrameInfo& frame, uint32_t max_w, uint32_t max_h, uint32_t format, uint32_t flags);
    std::shared_ptr<Creation> making_;
    void* context_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D12GraphicsCommandList* pending_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    uint64_t fence_value_ = 0, last_frame_ = UINT64_MAX, last_source_ = 0;
    uint32_t rw_ = 0, rh_ = 0, ow_ = 0, oh_ = 0, flags_ = 0, format_ = 0;
    uint32_t max_w_ = 0, max_h_ = 0; // the largest scene the provider was made for; a smaller one only restarts its history
    const char* failure_ = nullptr;
    bool retry_ = false;
};
} // namespace na::fsr316
