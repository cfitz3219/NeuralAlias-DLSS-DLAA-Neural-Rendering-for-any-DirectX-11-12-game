#include "host_dx12/ffx_flow/ffx_flow.hpp"
#include "host_dx12/ffx_flow/ffx_flow_shaders.hpp"
#include <array>
#include <vector>
#include <algorithm>
#include <cstring>
#include <atomic>

namespace na::ffx_flow {
using Microsoft::WRL::ComPtr;
namespace {
constexpr auto U=D3D12_RESOURCE_STATE_UNORDERED_ACCESS,S=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr unsigned tables=32,desc=64,per_slot=tables*desc,permanent=64;
// Data lives on OUR descriptor heap, so destruction/address reuse cannot
// accidentally validate a new heap. A new PairFlow has a new scratch identity.
const GUID binding_stamp_guid={0xc05725f3,0x399b,0x4f15,{0x8a,0x29,0xd3,0x6e,0xc1,0xd1,0x30,0x91}};
std::atomic<uint64_t> next_binding_owner{1};
struct BindingStamp {uint64_t owner=0;uint32_t slots=0, full_slots=0, current_slots=0, search_slots=0;}; // search_slots: a search without the previous image's own passes
struct Tex {ComPtr<ID3D12Resource> r;DXGI_FORMAT f=DXGI_FORMAT_UNKNOWN;};
D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b){
    D3D12_RESOURCE_BARRIER t{};t.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition={r,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,a,b};return t;
}
}
struct PairFlow::Impl {
    ComPtr<ID3D12Device> device;ComPtr<ID3D12DescriptorHeap> heap,clear_heap;
    ID3D12DescriptorHeap* active_heap=nullptr; // selected only within serialized Record/Init
    ComPtr<ID3D12RootSignature> root[7];ComPtr<ID3D12PipelineState> pso[7];
    // The images' own pyramid levels stand in for this object's during one Record; null: this object's.
    std::array<ID3D12Resource*,permanent> stand_in{};
    std::array<bool,permanent> is_luma{};
    ID3D12Resource* at(unsigned i){return stand_in[i]?stand_in[i]:tex[i].r.Get();}
    std::vector<Tex> tex;unsigned w=0,h=0,slots=0,stride=0,table=0;
    // The explicit-pair graph below has fixed scratch bindings at each pass.
    // Cache those descriptors in CPU-only storage; each executable recording
    // still gets its own immutable shader-visible copies and input views.
    std::array<bool,tables> template_ready{};
    const uint64_t binding_owner=next_binding_owner.fetch_add(1,std::memory_order_relaxed);
    bool bind_tables=true;
    unsigned luma[2][7]{},flow[2][7]{},hist=0,previous_hist=0,temp=0,scd=0;
    bool any_lanes=false,initialized=false;const char* error="Not initialized";
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(unsigned i){auto a=active_heap->GetCPUDescriptorHandleForHeapStart();a.ptr+=SIZE_T(i)*stride;return a;}
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(unsigned i){auto a=active_heap->GetGPUDescriptorHandleForHeapStart();a.ptr+=UINT64(i)*stride;return a;}
    D3D12_CPU_DESCRIPTOR_HANDLE template_cpu(unsigned i){auto a=clear_heap->GetCPUDescriptorHandleForHeapStart();a.ptr+=SIZE_T(i)*stride;return a;}
    void view(unsigned i,ID3D12Resource* r,DXGI_FORMAT f,bool uav,bool in_template=false){
        const auto at=in_template?template_cpu(i):cpu(i);
        if(uav){D3D12_UNORDERED_ACCESS_VIEW_DESC d{};d.Format=f;d.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;device->CreateUnorderedAccessView(r,nullptr,&d,at);}
        else{D3D12_SHADER_RESOURCE_VIEW_DESC d{};d.Format=f;d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;d.Texture2D.MipLevels=1;device->CreateShaderResourceView(r,&d,at);}
    }
    bool add(unsigned width,unsigned height,DXGI_FORMAT format,unsigned& index){
        Tex t;t.f=format;D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;d.Width=width;d.Height=height;
        d.DepthOrArraySize=d.MipLevels=1;d.SampleDesc.Count=1;d.Format=format;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if(FAILED(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,U,nullptr,IID_PPV_ARGS(&t.r))))return false;
        index=static_cast<unsigned>(tex.size());tex.push_back(std::move(t));view(index,tex.back().r.Get(),format,true);
        // ClearUAV reads its CPU descriptor immediately. A shader-visible heap
        // is CPU write-only; keep the same typed UAV in a non-visible heap.
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};uv.Format=format;uv.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        auto cpu_clear=clear_heap->GetCPUDescriptorHandleForHeapStart();cpu_clear.ptr+=SIZE_T(index)*stride;
        device->CreateUnorderedAccessView(tex.back().r.Get(),nullptr,&uv,cpu_clear);return true;
    }
    void barrier(ID3D12GraphicsCommandList* l){D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;l->ResourceBarrier(1,&b);}
    void clear(ID3D12GraphicsCommandList* l,unsigned i){
        const UINT z[4]{};const float f[4]{};auto& t=tex[i];
        auto cpu_clear=clear_heap->GetCPUDescriptorHandleForHeapStart();cpu_clear.ptr+=SIZE_T(i)*stride;
        if(t.f==DXGI_FORMAT_R32_FLOAT)l->ClearUnorderedAccessViewFloat(gpu(i),cpu_clear,t.r.Get(),f,0,nullptr);
        else l->ClearUnorderedAccessViewUint(gpu(i),cpu_clear,t.r.Get(),z,0,nullptr);
    }
    struct Binding {unsigned reg,index;};
    void run(ID3D12GraphicsCommandList* l,Pass pass,std::initializer_list<Binding> srvs,std::initializer_list<Binding> uavs,
             unsigned level,unsigned x,unsigned y,unsigned z=1,ID3D12Resource* color=nullptr){
        const unsigned base=table;table+=desc;
        const unsigned ordinal=(base-permanent)%per_slot/desc;
        const unsigned source=permanent+ordinal*desc;
        if(!template_ready[ordinal]){
            for(unsigned j=0;j<32;++j){view(source+j,nullptr,DXGI_FORMAT_R32_UINT,true,true);view(source+32+j,nullptr,DXGI_FORMAT_R32_UINT,false,true);}
            for(auto b:srvs){auto& t=tex[b.index];view(source+32+b.reg,t.r.Get(),t.f,false,true);}
            for(auto b:uavs){auto& t=tex[b.index];view(source+b.reg,t.r.Get(),t.f,true,true);}
            template_ready[ordinal]=true;
        }
        // CopyDescriptors sources MUST be non-shader-visible. Do not copy
        // from the old frame slot or modify it while the GPU may reference it.
        if(bind_tables)device->CopyDescriptorsSimple(desc,cpu(base),template_cpu(source),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // A pyramid level may be another image's in every recording, also where the other views are kept.
        for(auto b:srvs)if(is_luma[b.index])view(base+32+b.reg,at(b.index),tex[b.index].f,false);
        for(auto b:uavs)if(is_luma[b.index])view(base+b.reg,at(b.index),tex[b.index].f,true);
        for(auto b:srvs){auto tr=transition(at(b.index),U,S);l->ResourceBarrier(1,&tr);}
        if(color)view(base+32,color,color->GetDesc().Format,false);
        // Pair inputs/pyramids are fully initialized. AMD's six-frame startup
        // warmup for its implicit stream history does not apply to explicit pairs.
        const unsigned cb[8]={w,h,level,7,6,0,0,0x3f800000};
        const auto pidx=static_cast<unsigned>(pass);l->SetComputeRootSignature(root[pidx].Get());l->SetPipelineState(pso[pidx].Get());
        l->SetComputeRootDescriptorTable(0,gpu(base));l->SetComputeRootDescriptorTable(1,gpu(base+32));l->SetComputeRoot32BitConstants(2,8,cb,0);
        l->Dispatch(x,y,z);barrier(l);
        for(auto b:srvs){auto tr=transition(at(b.index),S,U);l->ResourceBarrier(1,&tr);}
    }
};
PairFlow::PairFlow():p(new Impl){} PairFlow::~PairFlow()=default;
bool DeviceSupported(ID3D12Device* dev){
    if(!dev)return false;
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_2};
    return SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,&sm,sizeof sm)) && sm.HighestShaderModel>=D3D_SHADER_MODEL_6_2;
}
bool NeedsAnyLanes(ID3D12Device* dev){
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 opt{};
    return !dev || !(SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,&opt,sizeof opt)) && opt.WaveOps &&
        opt.WaveLaneCountMin>=32 && opt.WaveLaneCountMax<=64);
}
bool PairFlow::Init(ID3D12Device* dev,unsigned w,unsigned h,unsigned slots,bool any_lanes){
    if(!dev || !Built() || w<256 || h<64 || w>16384 || h>16384 || !slots || slots>8){p->error="AMD compute flow needs DXC shaders and an image at least 256x64";return false;}
    if(p->device){p->error="Reinitialize only after retirement";return false;}
    if(!DeviceSupported(dev)){p->error="AMD flow requires Shader Model 6.2";return false;}
    p->any_lanes=any_lanes || NeedsAnyLanes(dev);
    p->device=dev;p->w=w;p->h=h;p->slots=slots;p->stride=dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;hd.NumDescriptors=permanent+slots*per_slot;
    if(FAILED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&p->heap))))return false;
    p->active_heap=p->heap.Get();
    hd.NumDescriptors=permanent+per_slot;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if(FAILED(dev->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&p->clear_heap))))return false;
    for(unsigned i=0;i<7;++i){const auto b=p->any_lanes?ShaderAnyLanes(static_cast<Pass>(i),false):Shader(static_cast<Pass>(i),false);
        if(FAILED(dev->CreateRootSignature(0,b.data,b.size,IID_PPV_ARGS(&p->root[i]))))return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};d.pRootSignature=p->root[i].Get();d.CS={b.data,b.size};
        if(FAILED(dev->CreateComputePipelineState(&d,IID_PPV_ARGS(&p->pso[i]))))return false;
    }
    for(unsigned image=0;image<2;++image)for(unsigned level=0;level<7;++level){
        if(!p->add((std::max)(1u,w>>level),(std::max)(1u,h>>level),DXGI_FORMAT_R8_UINT,p->luma[image][level]))return false;
        p->is_luma[p->luma[image][level]]=true;
        const unsigned scale=8u<<level;
        if(!p->add((w+scale-1)/scale,(h+scale-1)/scale,DXGI_FORMAT_R16G16_SINT,p->flow[image][level]))return false;
    }
    if(!p->add(kHistogramBins,1,DXGI_FORMAT_R32_UINT,p->hist) || !p->add(kHistogramBins,1,DXGI_FORMAT_R32_FLOAT,p->previous_hist) ||
       !p->add(3,1,DXGI_FORMAT_R32_UINT,p->temp) || !p->add(3,1,DXGI_FORMAT_R32_UINT,p->scd))return false;
    p->initialized=true;p->error="";return true;
}
bool PairFlow::Record(ID3D12GraphicsCommandList* l,ID3D12Resource* cur,ID3D12Resource* prev,unsigned slot,
                     ComPtr<ID3D12DescriptorHeap>* recording_heap,bool search,ID3D12Resource* previous_scene,ID3D12Resource* current_scene,
                     ID3D12Resource* const* previous_luma,ID3D12Resource* const* current_luma){
    if(!l || !cur || !prev || !p->initialized || slot>=p->slots)return false;
    for(auto r:{cur,prev}){auto d=r->GetDesc();if(d.Width!=p->w || d.Height!=p->h || d.SampleDesc.Count!=1 || d.DepthOrArraySize!=1 || d.MipLevels!=1)return false;}
    if(recording_heap && !*recording_heap){auto hd=p->heap->GetDesc();
        if(FAILED(p->device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(recording_heap->ReleaseAndGetAddressOf()))))return false;}
    p->active_heap=recording_heap?recording_heap->Get():p->heap.Get();
    BindingStamp stamp{};UINT stamp_bytes=sizeof stamp;
    if(FAILED(p->active_heap->GetPrivateData(binding_stamp_guid,&stamp_bytes,&stamp))||stamp_bytes!=sizeof stamp||stamp.owner!=p->binding_owner)
        stamp={p->binding_owner,0};
    // An exact cached image needs only the current image's tables. Never
    // mark the previous or search tables ready when those passes did not run.
    // The search also needs the previous image's pyramid: it was made for the pair before, with its histogram,
    // and making both again gave the same bytes.
    const bool reuse=previous_scene && (!search || previous_luma);
    const uint32_t ready=search?(reuse?stamp.full_slots|stamp.search_slots:stamp.full_slots):reuse?stamp.current_slots:stamp.slots;
    p->stand_in.fill(nullptr);
    if(search)for(unsigned level=0;level<kLumaLevels;++level){
        if(reuse)p->stand_in[p->luma[0][level]]=previous_luma[level];
        if(current_luma)p->stand_in[p->luma[1][level]]=current_luma[level];
    }
    p->bind_tables=(ready&(1u<<slot))==0;
    if(recording_heap&&p->bind_tables)p->device->CopyDescriptorsSimple(static_cast<UINT>(p->tex.size()),p->cpu(0),p->template_cpu(0),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12DescriptorHeap* heap=p->active_heap;l->SetDescriptorHeaps(1,&heap);
    p->table=permanent+slot*per_slot;
    // PrepareLuma writes every pixel at level zero (32x32 output pixels per
    // group, dispatch rounded up). The scene-change scratch is cleared below,
    // immediately before each divergence pass. Neither needs an initial clear.
    for(unsigned i=0;i<p->tex.size();++i){
        if(reuse && i==p->previous_hist)continue;
        // The scene test reads only full-resolution luma and the histograms.
        if(!search && i!=p->hist && i!=p->previous_hist)continue;
        // The pyramid pass writes every texel of every level (whole 64 x 64 blocks), and a kept pyramid must stay.
        if(p->stand_in[i])continue;
        if(i!=p->luma[0][0]&&i!=p->luma[1][0]&&i!=p->scd&&i!=p->temp)p->clear(l,i);
    }
    p->barrier(l);
    auto* filtered=p->tex[p->previous_hist].r.Get();
    if(reuse){
        auto before=transition(filtered,U,D3D12_RESOURCE_STATE_COPY_DEST);
        l->ResourceBarrier(1,&before);
        l->CopyResource(filtered,previous_scene);
        auto after=transition(filtered,D3D12_RESOURCE_STATE_COPY_DEST,U);
        l->ResourceBarrier(1,&after);
        // Skip the prior image's four fixed descriptor slots. The saved
        // value is the filter output for that image, independent of the
        // earlier scene decision. Reset the cut history as usual below.
        p->table+=4*desc;
    }
    for(unsigned image=reuse?1u:0u;image<2;++image){
        const auto q=p->luma[image];
        p->run(l,Pass::PrepareLuma,{},{{0,q[0]}},0,(p->w+31)/32,(p->h+31)/32,1,image?cur:prev);
        if(search)p->run(l,Pass::LuminancePyramid,{},{{0,q[0]},{1,q[1]},{2,q[2]},{3,q[3]},{4,q[4]},{5,q[5]},{6,q[6]}},0,(p->w+63)/64,(p->h+63)/64);
        else p->table+=desc; // Keep the same ordinal for every later descriptor template.
        p->run(l,Pass::ScdHistogram,{{0,q[0]}},{{0,p->hist}},0,((p->w/4)/3+31)/32,16,9);
        // Seed previous histogram from the supplied previous image, then compare
        // current against it. Do not retain a cut bit from seeding against zero.
        p->clear(l,p->scd);p->clear(l,p->temp);p->barrier(l);
        p->run(l,Pass::ScdDivergence,{},{{0,p->hist},{1,p->previous_hist},{2,p->temp},{3,p->scd}},0,9,3);
    }
    // Save the current filtered histogram only after divergence finishes.
    // Every recording leaves both image resources in COPY_SOURCE.
    if(current_scene){
        D3D12_RESOURCE_BARRIER before[]={transition(filtered,U,D3D12_RESOURCE_STATE_COPY_SOURCE),
            transition(current_scene,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST)};
        l->ResourceBarrier(2,before);
        l->CopyResource(current_scene,filtered);
        D3D12_RESOURCE_BARRIER after[]={transition(filtered,D3D12_RESOURCE_STATE_COPY_SOURCE,U),
            transition(current_scene,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE)};
        l->ResourceBarrier(2,after);
    }
    for(int level=search?6:-1;level>=0;--level){
        const unsigned a=static_cast<unsigned>(level)&1u,b=1u-a,n=static_cast<unsigned>(level),scale=8u<<n;
        p->run(l,Pass::Search,{{0,p->luma[1][n]},{1,p->luma[0][n]}},{{0,p->flow[a][n]},{1,p->scd}},n,
            (((p->w>>n)+3)/4*16+63)/64,((p->h>>n)+15)/16);
        p->run(l,Pass::Filter,{{0,p->flow[a][n]}},{{0,p->flow[b][n]}},n,((p->w+scale-1)/scale+15)/16,((p->h+scale-1)/scale+3)/4);
        if(n){const unsigned next=scale/2;
            p->run(l,Pass::Scale,{{0,p->luma[1][n]},{1,p->luma[0][n]},{2,p->flow[b][n]}},{{0,p->flow[b][n-1]},{1,p->scd}},n,
                ((p->w+next-1)/next+3)/4,((p->h+next-1)/next+3)/4);
        }
    }
    if(p->bind_tables){
        stamp.current_slots|=1u<<slot;
        if(!reuse)stamp.slots|=1u<<slot;
        if(search)(reuse?stamp.search_slots:stamp.full_slots)|=1u<<slot;
        p->active_heap->SetPrivateData(binding_stamp_guid,sizeof stamp,&stamp);
    }
    p->stand_in.fill(nullptr);
    auto a=transition(Grid(),U,S),b=transition(SceneChange(),U,S);l->ResourceBarrier(1,&a);l->ResourceBarrier(1,&b);return true;
}
ID3D12Resource* PairFlow::Grid()const{return p->tex.empty()?nullptr:p->tex[p->flow[1][0]].r.Get();}
ID3D12Resource* PairFlow::SceneChange()const{return p->tex.empty()?nullptr:p->tex[p->scd].r.Get();}
void PairFlow::Finish(ID3D12GraphicsCommandList* l){auto a=transition(Grid(),S,U),b=transition(SceneChange(),S,U);l->ResourceBarrier(1,&a);l->ResourceBarrier(1,&b);}
const char* PairFlow::Error()const{return p->error;}
}
