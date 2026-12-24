// Native D3D11 inputs -> existing D3D12 effects. No D3D11On12 device is used.
// This module owns shared images and the directional GPU handoff only. The
// provider owns scene selection, camera/jitter and the native insertion point.
#pragma once

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace na::native_d3d11 {

struct ImageDesc {
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool writable12 = false;
};

// Copy validation for prepared, single-sample image planes. It permits array
// slices and mips by selecting ONE exact source/destination subresource. Depth
// must be copied whole with a compatible format, or converted by the provider;
// D24S8 -> R32_FLOAT is not a copy conversion. No guessed resolves/conversions.
bool CompatibleImageCopy(const D3D11_TEXTURE2D_DESC& native, UINT subresource,
                         const ImageDesc& shared) noexcept;

class SharedTexture final {
public:
    SharedTexture() = default;
    SharedTexture(const SharedTexture&) = delete;
    SharedTexture& operator=(const SharedTexture&) = delete;
    SharedTexture(SharedTexture&&) = default;
    SharedTexture& operator=(SharedTexture&&) = delete;
    HRESULT Create(ID3D11Device* native, ID3D12Device* effects, const ImageDesc& desc,
                   const char** failed_operation = nullptr);
    ID3D11Texture2D* Native() const { return native_.Get(); }
    ID3D12Resource* Effects() const { return effects_.Get(); }
    const ImageDesc& Description() const { return desc_; }
    // Both halves released (the caller has seen every frame that used them retire).
    void Reset() { native_.Reset(); effects_.Reset(); desc_ = ImageDesc{}; }
private:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> native_;
    Microsoft::WRL::ComPtr<ID3D12Resource> effects_;
    ImageDesc desc_{};
};

// One owner drives the immediate context and effects queue, in submission order.
// The two fences each have exactly one GPU producer; no CPU Signal or wait.
// Every signal below is issued BEFORE a consumer is allowed to enqueue its wait.
// For each frame: native copies -> SignalNative -> WaitEffects -> effects lists
// -> SignalEffects -> WaitNative -> native output copy -> SignalNative(retire).
// Flush only at native signal boundaries, never per draw or descriptor write.
// References to images, allocators and source/destination resources stay with
// the caller's frame slot until BOTH completion values in Retired() are true.
// UINT64_MAX from GetCompletedValue means removal, never successful retirement.
class SharedFences final {
public:
    SharedFences() = default;
    ~SharedFences();
    SharedFences(const SharedFences&) = delete;
    SharedFences& operator=(const SharedFences&) = delete;
    HRESULT Create(ID3D11Device* native, ID3D12Device* effects, ID3D12CommandQueue* queue, const char** failed_operation = nullptr);
    // Back to the state before Create, so a start that failed part-way can be made again. Only while
    // nothing submitted through these fences can still be running (a start that never delivered a frame).
    void Reset();
    HRESULT SignalNative(uint64_t* value, bool submit = true);
    HRESULT WaitEffects(uint64_t native_value);
    HRESULT SignalEffects(uint64_t* value);
    HRESULT WaitNative(uint64_t effects_value);
    // An effects value handed out before the work that signals it is recorded, so the D3D11 side can wait for it at
    // once (hand-over step 4). Whoever reserves a value must signal it with SignalReserved on every path, failures
    // included: the game's graphics card waits for it. 0 when none can be reserved.
    uint64_t ReserveEffects();
    HRESULT SignalReserved(uint64_t effects_value);
    bool Retired(uint64_t native_value, uint64_t effects_value) const;
    // The game's thread is ahead of the graphics card and every frame slot is still in use: waits, at most
    // `timeout_ms`, for a slot whose signals were ALL submitted already (the caller's oldest slot) to retire.
    // Only the graphics card's own progress is waited for; a timeout or a failure answers false and the
    // caller goes on as before. Never call it for the newest slot: its retire signal may not be submitted yet.
    bool WaitRetired(uint64_t native_value, uint64_t effects_value, uint32_t timeout_ms);
    HRESULT Failure() const { return failure_; }
    ID3D12Fence* EffectsFence() const { return effects12_.Get(); } // signalled by SignalEffects on the effects queue
    ID3D11DeviceContext4* NativeContext() const { return context_.Get(); }
private:
    HRESULT Fail(HRESULT hr);
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D11Fence> native11_, effects11_;
    Microsoft::WRL::ComPtr<ID3D12Fence> native12_, effects12_;
    uint64_t native_value_ = 0, native_submitted_ = 0, effects_value_ = 0;
    HRESULT failure_ = S_OK;
    void* retire_event_ = nullptr; // HANDLE; made at first use
};

// Must also be used before reusing a frame slot, including after failed output
// composition: the earlier producer can still be using the input images.
constexpr bool Completed(uint64_t native_completed, uint64_t effects_completed,
                         uint64_t native_required, uint64_t effects_required) noexcept
{
    return native_completed != UINT64_MAX && effects_completed != UINT64_MAX &&
           native_completed >= native_required && effects_completed >= effects_required;
}

} // namespace na::native_d3d11
