#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstddef>
#include <vector>
#include "host_dx12/host_observe.h"

namespace na::observe {
struct ShaderDimension {
    uint32_t shader_register = 0, space = 0, offset = 0, bytes = 0, dimension = 0;
    bool integer = false;
    uint32_t visibility = D3D12_SHADER_VISIBILITY_ALL;
    bool optional = false; // a named size vector's trailing pair may carry inverse size or unrelated padding
};
struct ShaderResource {
    uint32_t type=0, first=0, count=0, space=0, visibility=D3D12_SHADER_VISIBILITY_ALL;
};
// Exact creation arguments, carried through the existing descriptor-copy shadow.
// Resource identities remain live-process identities. No game/build profiles.
struct DescriptorDetails {
    uint32_t kind = 0;
    uint64_t resource = 0, counter = 0;
    bool explicit_view = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    D3D12_RENDER_TARGET_VIEW_DESC rtv{};
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
};
struct OperationDescriptor {
    DescriptorDetails view;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource, counter;
    uint64_t version = 0;
    bool used = true; // false only with complete standard shader reflection
};
struct NativeOperation {
    uint64_t list = 0, recording = 0, pipeline_id = 0;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    bool compute = false;
    bool reflection_complete = false;
    uint32_t root_uavs = 0; // buffers its shaders write through root views (no table shows them)
    // A stage indexes ResourceDescriptorHeap/SamplerDescriptorHeap directly (SM 6.6):
    // it can read images that no root table shows.
    bool heap_indexing = false;
    // heap/slot: where the table's descriptors live (observer heap id, first slot), so the
    // snapshot can be re-read at submission (RefreshNativeOperation). 0 = unknown.
    struct Table { uint32_t param, first, count; uint64_t heap = 0; uint32_t slot = 0; };
    std::vector<Table> tables;
    std::vector<OperationDescriptor> descriptors;
    std::vector<OperationDescriptor> colors;
    OperationDescriptor depth;
    std::vector<D3D12_VIEWPORT> viewports;
    std::vector<D3D12_RECT> scissors;
    struct Constant {
        uint32_t param = 0, descriptor = UINT_MAX, bytes = 0;
        uint64_t resource_id = 0, offset = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::vector<ShaderDimension> dimensions;
    };
    std::vector<Constant> constants;
};
struct OperationKey { // one number out of many values, for finding a prepared operation again
    static void bytes(uint64_t& h,const void* data,size_t count){const auto* p=static_cast<const unsigned char*>(data);while(count--){h^=*p++;h*=1099511628211ull;}}
    template<class T>static void add(uint64_t& h,const T& value){bytes(h,&value,sizeof value);}
};
// Setup only, before the game's descriptors are created. Does not enable scaling.
void SetOperationSnapshots(bool enabled);
// Recording thread, before a native operation. Bounded by the real finite root
// ranges (4096 descriptors), never table-head guessing or event-delivery order.
// False leaves out empty and the game's operation untouched.
bool ListNativeOperation(ID3D12GraphicsCommandList*, bool compute, NativeOperation& out,const char** reason=nullptr,
                         bool read_only=false);
bool NativeDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE, OperationDescriptor& out);
// Submission time (ExecuteCommandLists), the last CPU point before the GPU reads the
// game's descriptors: re-reads every table descriptor of a snapshot from the heap mirror
// and replaces the ones whose slot was written after the snapshot (SE5 p11148: the
// upscale dispatch's table holds stale ring content when the Dispatch is recorded and is
// filled before submission). Returns how many descriptors changed; `used` flags are kept.
// Takes the registry lock shared; never called from inside another observer lock.
uint32_t RefreshNativeOperation(NativeOperation& op);
} // namespace na::observe
