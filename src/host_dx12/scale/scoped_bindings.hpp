#pragma once
#include "gpu_constants.hpp"
#include <map>
#include <memory>
#include <mutex>

namespace na::scale {
// Setup-worker allocation only. Immutable slices share a group-owned heap;
// no descriptor is recycled while an executable recording may reference it.
// One arena per descriptor type: shader-visible CBV/SRV/UAV tables, and
// CPU-only RTV/DSV views (a heap object per plan exhausted the driver in Anno).
class ShaderDescriptorArena {
public:
    explicit ShaderDescriptorArena(D3D12_DESCRIPTOR_HEAP_TYPE type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,UINT capacity=4096)
        :type_(type),capacity_(capacity){}
    bool Allocate(ID3D12Device*,UINT count,Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>&,UINT& first,std::string* error=nullptr);
    // An immutable, already written table slice shared by every plan whose
    // descriptor contents are byte-identical. The slice retains its heap.
    struct Slice{Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;UINT first=0,count=0;};
    std::shared_ptr<const Slice> Find(const std::vector<uint8_t>& content);
    void Remember(const std::vector<uint8_t>& content,const std::shared_ptr<const Slice>&);
    struct Stats{uint64_t heaps=0,descriptors=0,shared_hits=0,failures=0;uint32_t last_hr=0;};
    Stats GetStats();
private:
    struct Block {Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;UINT used=0,capacity=0;};
    D3D12_DESCRIPTOR_HEAP_TYPE type_;UINT capacity_;
    std::mutex mutex_;
    Block current_; // older heaps are owned only by their immutable plans/recording leases
    std::map<std::vector<uint8_t>,std::weak_ptr<const Slice>> shared_;
    Stats stats_;
};
// Prepared from the recognized operation's real view/layout metadata, on the
// setup worker under HostWorkScope. No shader-visible heap is used as a CPU
// descriptor-copy source. Every descriptor in this private heap is created
// from its typed description and retained resource.
struct ShaderView {
    enum class Kind { Srv, Uav, PatchedCbv, NativeCbv } kind = Kind::Srv;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource, counter;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
    bool default_view = false;
    uint32_t constant = 0; // PatchedCbv: index in BindingSpec::constants
};
struct ConstantUse {
    std::shared_ptr<const GpuConstants> buffer;
    D3D12_RESOURCE_STATES source_state = D3D12_RESOURCE_STATE_GENERIC_READ;
};
struct BindingSpec {
    std::shared_ptr<ShaderDescriptorArena> descriptors;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    // If any private resource heap is needed, all native resource tables must
    // be rebased. Empty views/tables leave native material tables in place.
    // Native sampler tables are retained/rebound from the host shadow.
    struct Table { uint32_t param, first; };
    struct RootCbv { uint32_t param, constant; };
    std::vector<ShaderView> views;
    std::vector<Table> tables;
    std::vector<RootCbv> root_cbvs;
    std::vector<ConstantUse> constants;
    Extent native_extent, render_extent;
    std::vector<D3D12_VIEWPORT> viewports;
    std::vector<D3D12_RECT> scissors;
};
class PreparedBindings {
public:
    static std::shared_ptr<const PreparedBindings> Create(ID3D12Device*, BindingSpec, std::string& error);
    const BindingSpec& Spec()const{return spec_;}
    const std::vector<D3D12_VIEWPORT>& Viewports()const{return viewports_;}
    const std::vector<D3D12_RECT>& Scissors()const{return scissors_;}
    ID3D12DescriptorHeap* ShaderHeap()const{return views_.Get();}
    UINT ShaderOffset()const{return views_first_;}
private:
    BindingSpec spec_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views_;
    std::shared_ptr<const ShaderDescriptorArena::Slice> shared_views_;
    std::vector<D3D12_VIEWPORT> viewports_;
    std::vector<D3D12_RECT> scissors_;
    uint64_t tables_mask_ = 0, cbv_mask_ = 0;
    UINT increment_ = 0;
    UINT views_first_ = 0;
};
} // namespace na::scale
