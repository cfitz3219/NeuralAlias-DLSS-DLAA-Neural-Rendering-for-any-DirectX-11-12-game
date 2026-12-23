#pragma once
#include <d3d12.h>
#include <atomic>
namespace na::nr::states {
// How an enhanced barrier call is passed on to the runtime once it has been noted here; null: straight on. The observer
// sets it to issue the call under the sample positions its depth pictures were drawn with (VARIANT referee/centred-samples).
using EnhancedNative = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT, const D3D12_BARRIER_GROUP*);
using EnhancedForward = void (*)(ID3D12GraphicsCommandList7*, UINT, const D3D12_BARRIER_GROUP*, EnhancedNative);
inline std::atomic<EnhancedForward> g_enhanced_forward{nullptr};
inline bool CanTransitionOn(D3D12_COMMAND_LIST_TYPE type,D3D12_RESOURCE_STATES state){
    if(type==D3D12_COMMAND_LIST_TYPE_DIRECT)return true;
    if(type!=D3D12_COMMAND_LIST_TYPE_COMPUTE)return false;
    constexpr unsigned allowed=D3D12_RESOURCE_STATE_UNORDERED_ACCESS|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|
        D3D12_RESOURCE_STATE_COPY_SOURCE|D3D12_RESOURCE_STATE_COPY_DEST|D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    return (static_cast<unsigned>(state)&~allowed)==0; // COMMON/PRESENT (0) is legal
}
bool InstallEnhancedInvalidation();
void Observe(ID3D12GraphicsCommandList*,UINT,const D3D12_RESOURCE_BARRIER*);
void Reset(ID3D12GraphicsCommandList*);
// Late overlay attachment: watch only actual GetBuffer resources; learn their
// owning direct queue from submitted write -> PRESENT transitions. No waits,
// resource retention, process-wide last-queue guess or raw address cache.
ID3D12CommandQueue* WatchPresentBuffer(ID3D12Resource*); // caller owns returned reference
void Submitted(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*);
bool Read(ID3D12GraphicsCommandList*,ID3D12Resource*,D3D12_RESOURCE_STATES&);
enum class Evidence : unsigned { Known, NoTransition, SplitPending, EnhancedInvalidated, AliasingInvalidated, UncoveredList, NgxReadContract };
Evidence Inspect(ID3D12GraphicsCommandList*,ID3D12Resource*,D3D12_RESOURCE_STATES&);
const char* Name(Evidence);
void InvalidateEnhanced(ID3D12GraphicsCommandList*);
}
