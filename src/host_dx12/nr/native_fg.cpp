#include "host_dx12/nr/sl_consumer.hpp"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/nr/nr_controls.hpp"
#include "host_dx12/nr/queue_trace.hpp"
#include "host_dx12/diag/event_log.hpp"
#include <atomic>
namespace na::nr::native {
struct SubmissionPosition {
    std::atomic<uintptr_t> queue{0};
    std::atomic<uint64_t> order{0};
    std::atomic<uint64_t> frame{0};
    std::atomic<bool> tag_game_frame{false};
};
namespace {std::atomic<SubmissionPrepareCallback> submission_prepare{nullptr};}
void SetSubmissionPrepareCallback(SubmissionPrepareCallback callback){submission_prepare.store(callback,std::memory_order_release);}
}
#ifdef NA_HAVE_NGX_SDK
#include "host_dx12/nr/fg_contract.hpp"
#include "host_dx12/nr/fg_frame_cache.hpp"
#include "host_dx12/nr/fg_color.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/nr/fg_identity.hpp"
#include "host_dx12/hooking/variant_registry.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/dlss/call_origin.hpp"
#include <nvsdk_ngx.h>
#include <wrl/client.h>
#include <memory>
#include <vector>
#include <atomic>
#include <algorithm>
#include <cmath>

namespace na::nr::native {
namespace {
using Microsoft::WRL::ComPtr;
using CreateFn=int32_t(__cdecl*)(void*,uint32_t,void*,void**);
using EvaluateFn=int32_t(__cdecl*)(void*,const void*,const void*,void*);
using ObjectFn=int32_t(__cdecl*)(void*);
using AllocateFn=int32_t(__cdecl*)(void**);
bool Good(int32_t r) { return NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(r)); }
std::mutex mutex;
thread_local uint32_t internal=0;
struct Internal { Internal(){++internal;} ~Internal(){--internal;} };
std::atomic<uint32_t> contexts_count{0},records_count{0};
Status status;
std::mutex published_status_mutex;
Status published_status;
std::atomic<uint64_t> submissions{0};
std::atomic<uint64_t> submission_sequence{0};
const GUID swapchain_key={0xc3f25562,0xe301,0x46c8,{0xb8,0x2d,0xa7,0x9e,0x0d,0x83,0xfe,0xf1}};
bool IsSwapchain(ID3D12Resource* r){UINT value=0,size=sizeof(value);return r && SUCCEEDED(r->GetPrivateData(swapchain_key,&size,&value)) && value==1;}
void Reason(const char* text) { strncpy_s(status.reason,text,_TRUNCATE); }
bool Texture(ID3D12Device* d,uint32_t w,uint32_t h,DXGI_FORMAT f,D3D12_RESOURCE_STATES state,ComPtr<ID3D12Resource>& out,D3D12_RESOURCE_FLAGS flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
    D3D12_RESOURCE_DESC desc{}; desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; desc.Width=w; desc.Height=h;
    desc.DepthOrArraySize=desc.MipLevels=1; desc.Format=f; desc.SampleDesc.Count=1; desc.Flags=flags;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    return SUCCEEDED(d->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,state,nullptr,IID_PPV_ARGS(&out)));
}
bool Region(FgSurface& s) {
    if (!s.resource) return false;
    const auto d=s.resource->GetDesc();
    if (d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize!=1 || d.SampleDesc.Count!=1 ||
        d.Width>UINT32_MAX || d.MipLevels!=1 || s.region.x>=d.Width || s.region.y>=d.Height) return false;
    if (!s.region.width) s.region.width=static_cast<uint32_t>(d.Width)-s.region.x;
    if (!s.region.height) s.region.height=d.Height-s.region.y;
    return s.region.width<=d.Width-s.region.x && s.region.height<=d.Height-s.region.y;
}
void Barrier(ID3D12GraphicsCommandList* l,ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER v{}; v.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    v.Transition={r,0,a,b}; l->ResourceBarrier(1,&v);
}
struct InputStates {
    ID3D12GraphicsCommandList* list;
    ID3D12Resource* resources[5]{};
    D3D12_RESOURCE_STATES original[5]{};
    uint32_t count=0;
    bool ready=false;
    bool replace_hudless=false;
    InputStates(ID3D12GraphicsCommandList* l,const FgContract& f,bool can_replace,const FrameStates* declared=nullptr):list(l) {
        ID3D12Resource* inputs[]={f.color.resource,f.hudless.resource,f.depth.resource,f.motion.resource,declared?(f.alpha.resource?f.alpha.resource:f.ui.resource):nullptr};
        bool all_known=true;status.illegal_state_mask=0;status.state_contract_mask=0;
        // NVIDIA DLSS-FG guide section 6 requires compute-readable INPUTS at
        // EvaluateFeature. This is permission to read, NOT exact state evidence.
        // Missing color state still refuses: real-picture copy-back needs it.
        for(uint32_t i=0;i<(inputs[4]?5u:4u);++i){
            D3D12_RESOURCE_STATES state{};auto evidence=states::Evidence::Known;
            if(declared)state=static_cast<D3D12_RESOURCE_STATES>(declared->values[i]);
            else evidence=states::Inspect(l,inputs[i],state);
            if(i>0 && evidence==states::Evidence::NoTransition && !IsSwapchain(inputs[i]) &&
               (i!=1 || can_replace)) {
                evidence=states::Evidence::NgxReadContract;
                status.state_contract_mask|=1u<<i;
                if(i==1)replace_hudless=true;
            }
            if(i<4){status.input_states[i]=static_cast<uint32_t>(state);
            status.input_evidence[i]=static_cast<uint32_t>(evidence);}
            if(evidence==states::Evidence::NgxReadContract)continue; // no barrier or restore for unknown state
            if(evidence!=states::Evidence::Known){all_known=false;continue;}
            if(!states::CanTransitionOn(l->GetType(),state)){status.illegal_state_mask|=1u<<i;all_known=false;}
            bool duplicate=false;for(uint32_t k=0;k<count;++k)duplicate|=resources[k]==inputs[i];
            if(!duplicate){resources[count]=inputs[i];original[count++]=state;}
        }
        status.color_state=status.input_states[0];status.hudless_state=status.input_states[1];
        if(!all_known)return;
        for(uint32_t i=0;i<count;++i)if(original[i]!=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            Barrier(list,resources[i],original[i],D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ready=true;
    }
    ~InputStates(){if(ready)for(uint32_t i=0;i<count;++i)if(original[i]!=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
        Barrier(list,resources[i],D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,original[i]);}
};
struct Feature {
    Runtime rt{}; void* handle=nullptr; NVSDK_NGX_Parameter* params=nullptr;
    ComPtr<ID3D12Resource> color,nr,enhanced;
    uint32_t w=0,h=0,mode=0,model=0; bool reset=true;
    ComPtr<ID3D12Device> device;
    DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    const void* core=nullptr;
    uint64_t signature=0,last_frame=0;
    ~Feature() {
        na::dlss::InjectorCallScope origin;
        if(handle && rt.release_feature) reinterpret_cast<ObjectFn>(rt.release_feature)(handle);
        if(params && rt.destroy_parameters) reinterpret_cast<ObjectFn>(rt.destroy_parameters)(params);
    }
};
struct Packet {
    std::shared_ptr<Feature> feature;
    FgComposition composition;
    ComPtr<ID3D12Resource> hudless_override;
    FgColorPass input,output;
    ComPtr<ID3D12Resource> refs[6];
    bool receipt_set=false;
    bool successful=false;
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12Resource> timestamps;
    ComPtr<ID3D12Fence> timing_fence;
    uint64_t timing_value=0,frequency=0;
    bool timed=false;
    std::weak_ptr<std::atomic<bool>> producer;
    uint64_t id=0;
};
struct Context {
    const void* core=nullptr; const void* handle=nullptr;
    FgFrameCache cache;
    FgIdentity identity;
    uint32_t identity_mode=0;
    std::optional<uint64_t> setting_frame;
    bool frame_enabled=false;
    Look frame_look{};
    uint32_t frame_model=0;
    std::shared_ptr<Feature> feature;
    std::shared_ptr<Packet> packets[FgFrameCache::Capacity];
    bool live[FgFrameCache::Capacity]{};
    FgFrameCache::Ticket tickets[FgFrameCache::Capacity];
};
std::vector<std::unique_ptr<Context>> contexts;
struct Recording {
    std::shared_ptr<SubmissionPosition> position=std::make_shared<SubmissionPosition>();
    std::shared_ptr<std::atomic<bool>> retired=std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> completed=std::make_shared<std::atomic<bool>>(false);
    ID3D12CommandList* list=nullptr;
    std::shared_ptr<std::atomic<bool>> valid;
    ComPtr<ID3D12Fence> fence;
    std::atomic<uint64_t> value{0},frequency{0};
    std::atomic<uint32_t> forwarding{0};
    std::atomic<bool> failed{false};
    std::atomic<uintptr_t> last_queue{0};
    std::mutex submission_mutex;
    std::vector<std::shared_ptr<void>> retained;
    std::vector<std::shared_ptr<Packet>> packets;
    std::vector<ComPtr<ID3D12Resource>> destinations;
};
std::shared_ptr<Recording> recordings[64];
const GUID token_id={0x354fc040,0xe9a9,0x48cd,{0x8d,0xb1,0xe1,0x6a,0x4d,0x21,0x6c,0xb3}};
class Token final:public IUnknown {
public:
    explicit Token(const std::shared_ptr<Recording>& r):recording(r),valid(r->valid){}
    std::weak_ptr<Recording> recording;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out) override {
        if(!out)return E_POINTER; *out=nullptr; if(id!=__uuidof(IUnknown))return E_NOINTERFACE;
        *out=this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override{return ++refs;}
    ULONG STDMETHODCALLTYPE Release() override{auto n=--refs;if(!n){Invalidate();delete this;}return n;}
    void Invalidate(){valid->store(false);}
private: std::atomic<ULONG> refs{1}; std::shared_ptr<std::atomic<bool>> valid;
};
void Collect() {
    // Submission threads only publish atomic receipts. They never take this
    // context mutex, including while NGX is creating a model on another thread.
    for(auto& r:recordings)if(r && !r->forwarding.load() && !r->failed.load() && r->value.load()) {
        for(auto& p:r->packets)if(p->successful && p->producer.lock()==r->valid) {
            if(!p->receipt_set)p->receipt_set=p->composition.SetCompletion(r->fence.Get(),r->value.load());
            p->timing_fence=r->fence;p->timing_value=r->value.load();p->frequency=r->frequency.load();
            for(auto& c:contexts)for(uint32_t i=0;i<FgFrameCache::Capacity;++i)
                if(c->live[i] && c->packets[i]==p)c->cache.Submitted(c->tickets[i]);
        }
    }
    // Timestamp readback is nonblocking: only map an already-completed pair.
    for(auto& c:contexts)for(auto& p:c->packets)if(p && !p->timed && p->successful && p->timestamps && p->timing_fence && p->frequency) {
        // A still-executable recording can be resubmitted and overwrite its
        // timestamp pair. Read only after Reset/destruction ends that lifetime.
        if(auto producer=p->producer.lock();producer && producer->load())continue;
        const auto done=p->timing_fence->GetCompletedValue();
        if(done!=UINT64_MAX && done>=p->timing_value) {
            void* data=nullptr;D3D12_RANGE read{0,16};
            if(SUCCEEDED(p->timestamps->Map(0,&read,&data))) {
                uint64_t ticks[2];memcpy(ticks,data,sizeof(ticks));D3D12_RANGE written{0,0};p->timestamps->Unmap(0,&written);
                if(ticks[1]>=ticks[0]) {
                    status.last_ms=static_cast<float>(1000.0*(ticks[1]-ticks[0])/p->frequency);
                    status.avg_ms=status.gpu_samples?status.avg_ms*.9f+status.last_ms*.1f:status.last_ms;++status.gpu_samples;
                }
                p->timed=true;
            }
        }
    }
    for(auto& r:recordings) if(r && !r->valid->load() && !r->forwarding.load() && !r->failed &&
        (!r->value || (r->fence->GetCompletedValue()!=UINT64_MAX && r->fence->GetCompletedValue()>=r->value))) {
        if(r->value && !r->packets.empty()) ++status.completed;
        for(auto& p:r->packets) if(!r->value || !p->successful) {
            // Reset before submission discards commands; failed evaluations
            // may have recorded work, so wait for its receipt before retry.
            for(auto& c:contexts) for(uint32_t i=0;i<FgFrameCache::Capacity;++i)
                if(c->live[i] && c->packets[i]==p && !c->cache.WasSubmitted(c->tickets[i])) {
                    c->cache.AbandonUnsubmitted(c->tickets[i]); c->live[i]=false;
                    if(c->feature==p->feature)c->feature.reset();
                    c->packets[i].reset();
                }
        }
        r->completed->store(r->value.load()!=0,std::memory_order_release);
        r->retired->store(true,std::memory_order_release);
        r.reset(); records_count.fetch_sub(1);
    }
    for(auto& c:contexts)for(auto& p:c->packets)if(p && p.use_count()==1) {
        p->composition.ReleaseInputs();p->input.ReleaseInputs();p->output.ReleaseInputs();
        for(auto& ref:p->refs)ref.Reset();
    }
}
Recording* Track(ID3D12GraphicsCommandList* list,ID3D12Device* device) {
    for(auto& r:recordings) if(r && r->list==list && r->valid->load()) return r.get();
    for(auto& r:recordings) if(!r) {
        auto fresh=std::make_shared<Recording>();
        fresh->list=list; fresh->valid=std::make_shared<std::atomic<bool>>(true);
        if(FAILED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fresh->fence))))return nullptr;
        auto* token=new Token(fresh); const auto hr=list->SetPrivateDataInterface(token_id,token); token->Release();
        if(FAILED(hr))return nullptr;
        r=std::move(fresh); records_count.fetch_add(1); return r.get();
    }
    return nullptr;
}
void Keep(Recording& r,const std::shared_ptr<Packet>& p) {
    if(std::find(r.packets.begin(),r.packets.end(),p)==r.packets.end()) r.packets.push_back(p);
}
void SetRegion(NVSDK_NGX_Parameter* p,const char* name,const FgRegion& r) {
    char key[80]; const char* ends[]={"BaseX","BaseY","Width","Height"};
    const uint32_t values[]={r.x,r.y,r.width,r.height};
    for(int i=0;i<4;++i){snprintf(key,sizeof(key),"DLSSNR.%sSubrect%s",name,ends[i]);p->Set(key,values[i]);}
}
bool MakeFeature(ID3D12GraphicsCommandList* list,ID3D12Device* device,const Runtime& rt,
    FgContract& f,uint32_t mode,const Look& look,uint32_t model,std::shared_ptr<Feature>& feature) {
    auto& n=*feature; n.rt=rt; n.w=f.color.region.width; n.h=f.color.region.height; n.mode=mode;
    n.device=device;n.format=f.hudless.resource->GetDesc().Format;
    n.model=model;
    if(!rt.allocate_parameters || !rt.destroy_parameters || !rt.create_feature || !rt.evaluate_feature || !rt.release_feature)return false;
    if(!Texture(device,n.w,n.h,DXGI_FORMAT_R32G32B32A32_FLOAT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,n.nr))return false;
    if(mode && (!Texture(device,n.w,n.h,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,n.color) ||
        !Texture(device,n.w,n.h,f.hudless.resource->GetDesc().Format,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,n.enhanced)))return false;
    void* raw=nullptr; if(!Good(reinterpret_cast<AllocateFn>(rt.allocate_parameters)(&raw)) || !raw)return false;
    n.params=static_cast<NVSDK_NGX_Parameter*>(raw);
    auto* p=n.params;
    p->Set("CreationNodeMask",1u);p->Set("VisibilityNodeMask",1u);
    p->Set("Width",n.w);p->Set("Height",n.h);p->Set("OutWidth",n.w);p->Set("OutHeight",n.h);
    p->Set("DLSSNR.Width",n.w);p->Set("DLSSNR.Height",n.h);p->Set("DLSSNR.Enabled",1u);
    p->Set("DLSSNR.Hint.Render.Preset",n.model==1?1u:2u);p->Set("DLSSNR.UseAutoMask",1u);
    p->Set("DLSSNR.UICorrection",0u);
    look.Apply(p);
    return Good(reinterpret_cast<CreateFn>(rt.create_feature)(list,18,p,&n.handle)) && n.handle;
}
void CopyRegion(ID3D12GraphicsCommandList* list,ID3D12Resource* source,FgSurface dest) {
    Barrier(list,source,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(list,dest.resource,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION s{},d{};s.pResource=source;s.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.pResource=dest.resource;d.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&d,dest.region.x,dest.region.y,0,&s,nullptr);
    Barrier(list,dest.resource,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Barrier(list,source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
bool ReplaceHudless(ID3D12GraphicsCommandList* list,ID3D12Device* device,Packet& packet,const FgContract& f,const void* parameters,InputOverride& replacement) {
    const auto target=f.hudless.resource->GetDesc();
    if(!packet.hudless_override){
        if(!Texture(device,static_cast<uint32_t>(target.Width),target.Height,target.Format,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,packet.hudless_override,D3D12_RESOURCE_FLAG_NONE))return false;
    }
    const auto owned=packet.hudless_override->GetDesc();
    if(owned.Width!=target.Width || owned.Height!=target.Height || owned.Format!=target.Format)return false;
    // The packet cannot be recycled while any submitted FG call consumes it.
    auto destination=f.hudless;destination.resource=packet.hudless_override.Get();
    CopyRegion(list,packet.composition.Hudless(),destination);
    replacement.Bind(parameters,packet.hudless_override.Get());
    status.hudless_replaced=1;
    return true;
}

}
InputOverride::~InputOverride(){
    if(parameters_)static_cast<NVSDK_NGX_Parameter*>(parameters_)->Set("DLSSG.HUDLess",original_);
}
void InputOverride::Bind(const void* parameters,ID3D12Resource* replacement){
    auto* p=const_cast<NVSDK_NGX_Parameter*>(static_cast<const NVSDK_NGX_Parameter*>(parameters));
    if(!parameters_){p->Get("DLSSG.HUDLess",&original_);parameters_=p;}
    p->Set("DLSSG.HUDLess",replacement);
}
bool OwnsRoute(){return contexts_count.load()!=0 || slconsumer::OwnsAny();}
void Register(const void* core,const void* handle){
    std::lock_guard<std::mutex> lock(mutex);
    for(auto& c:contexts)if(c->core==core && c->handle==handle)return;
    if(contexts.size()>=8)return;
    auto c=std::make_unique<Context>();c->core=core;c->handle=handle;contexts.push_back(std::move(c));
    contexts_count.store(static_cast<uint32_t>(contexts.size()));
}
void PrepareDevice(ID3D12Device* device) {
    if(device){PrepareFgComposition(device);PrepareFgColor(device);}
}
void Prepare(ID3D12GraphicsCommandList* list) {
    ComPtr<ID3D12Device> device;
    if(list && SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device)))) {
        PrepareDevice(device.Get());
    }
}
void Maintain() {
    if(internal)return;Internal guard;
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(lock.owns_lock())Collect();
}
std::shared_ptr<const std::atomic<bool>> TrackUse(ID3D12GraphicsCommandList* list) {
    if(!list || internal)return {};
    Internal guard;
    ComPtr<ID3D12Device> device;
    if(FAILED(list->GetDevice(IID_PPV_ARGS(&device))))return {};
    std::lock_guard<std::mutex> lock(mutex);
    Collect();
    auto* r=Track(list,device.Get());
    return r?r->retired:nullptr;
}
void Reset(ID3D12GraphicsCommandList* list) {
    IUnknown* raw=nullptr;UINT bytes=sizeof(raw);
    if(list && SUCCEEDED(list->GetPrivateData(token_id,&bytes,&raw)) && raw){static_cast<Token*>(raw)->Invalidate();raw->Release();}
}
void RetireBackbuffer(ID3D12Resource* resource) {
    if(!resource || internal)return;Internal guard;
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(!lock.owns_lock())return;
    Collect();
    std::unique_lock<std::mutex> leases[64];
    uint32_t count=0;
    auto references=[&](const Recording& r){
        for(const auto& dest:r.destinations)if(dest.Get()==resource)return true;
        for(const auto& p:r.packets)for(const auto& ref:p->refs)if(ref.Get()==resource)return true;
        return false;
    };
    for(const auto& r:recordings)if(r && references(*r)) {
        leases[count]=std::unique_lock<std::mutex>(r->submission_mutex,std::try_to_lock);
        if(!leases[count++].owns_lock() || r->forwarding.load() || r->failed.load())return;
        const auto value=r->value.load(),done=r->fence->GetCompletedValue();
        // Unsubmitted commands have no completion proof. Keep them intact.
        if(!value || done==UINT64_MAX || done<value)return;
    }
    auto drop=[&](Packet& p){
        p.composition.ReleaseReference(resource);p.input.ReleaseReference(resource);p.output.ReleaseReference(resource);
        for(auto& ref:p.refs)if(ref.Get()==resource)ref.Reset();
    };
    for(auto& r:recordings)if(r) {
        for(auto& p:r->packets)drop(*p);
        for(auto& dest:r->destinations)if(dest.Get()==resource)dest.Reset();
    }
    for(auto& c:contexts)for(auto& p:c->packets)if(p)drop(*p);
    // DXGI still owns the old buffer if resize fails. Keep NR-owned textures,
    // descriptors, features and recording tokens for a legal list resubmit.
    // After successful resize the game must not resubmit lists using old buffers.
}
void Release(const void* core,const void* handle) {
    if(internal)return;Internal guard;
    std::lock_guard<std::mutex> lock(mutex);
    contexts.erase(std::remove_if(contexts.begin(),contexts.end(),[&](const auto& c){return c->core==core && (!handle || c->handle==handle);}),contexts.end());
    contexts_count.store(static_cast<uint32_t>(contexts.size()));Collect();
}
void CoreShutdown(const void* core) {
    if(internal)return;Internal guard;std::lock_guard<std::mutex> lock(mutex);Collect();
    // NGX owns teardown of objects at Shutdown. No callback into that core is
    // legal later. GPU resource packets still follow their submission fences.
    auto orphan=[&](const std::shared_ptr<Feature>& f){if(f && f->core==core){f->handle=nullptr;f->params=nullptr;}};
    for(auto& c:contexts){orphan(c->feature);for(auto& p:c->packets)if(p)orphan(p->feature);}
    for(auto& r:recordings)if(r)for(auto& p:r->packets)orphan(p->feature);
    contexts.erase(std::remove_if(contexts.begin(),contexts.end(),[&](const auto& c){return c->core==core;}),contexts.end());
    contexts_count.store(static_cast<uint32_t>(contexts.size()));
}
void ReportUnavailable(const char* reason){std::lock_guard<std::mutex> lock(mutex);status.active=0;status.source=2;++status.skipped;Reason(reason);}
void After(const void* core,const void* handle,int32_t result) {
    if(result==1 || internal)return;
    Internal guard;
    std::lock_guard<std::mutex> lock(mutex);
    for(auto& c:contexts)if(c->core==core && c->handle==handle) {
        // Keep this image's cached enhancement for a retry/remaining MFG
        // consumers. Only the next fresh NR evaluation resets history.
        if(c->feature)c->feature->reset=true;
        status.active=0;
        Reason("Native Frame Generation failed; Neural Rendering will reset its history.");
    }
}
Status GetStatus(){
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    // Contention is not a disabled effect. Return the last complete snapshot
    // while an evaluation owns the context, rather than fabricated zeros.
    std::lock_guard<std::mutex> published_lock(published_status_mutex);
    if(lock.owns_lock()){published_status=status;published_status.submitted=submissions.load();}
    return published_status;
}
RecordingLease RetainRecording(ID3D12GraphicsCommandList* list,std::shared_ptr<void> payload, bool tag_game_frame) {
    RecordingLease lease;
    if(!list || !payload)return lease;
    ComPtr<ID3D12Device> device;
    if(FAILED(list->GetDevice(IID_PPV_ARGS(&device))))return lease;
    std::lock_guard<std::mutex> lock(mutex);Collect();
    auto* r=Track(list,device.Get());if(!r)return lease;
    if (tag_game_frame) r->position->tag_game_frame.store(true, std::memory_order_release);
    if(std::find(r->retained.begin(),r->retained.end(),payload)==r->retained.end())r->retained.push_back(std::move(payload));
    for(const auto& entry:recordings)if(entry.get()==r){lease.record_=entry;lease.retired_=r->retired;lease.completed_=r->completed;lease.position_=r->position;break;}
    return lease;
}
bool RecordingLease::Ready(ID3D12CommandQueue* consumer) const {
    if(!consumer)return false;
    auto record=record_.lock();
    if(!record)return completed_ && completed_->load(std::memory_order_acquire);
    const auto& r=*static_cast<const Recording*>(record.get());
    // Do not race a second submission or treat recording as submission.
    if(r.forwarding.load() || r.failed.load())return false;
    const auto value=r.value.load();if(!value)return false;
    if(r.last_queue.load()==reinterpret_cast<uintptr_t>(consumer))return true;
    const auto done=r.fence->GetCompletedValue();
    return done!=UINT64_MAX && done>=value && !r.forwarding.load();
}
bool RecordingLease::Retired() const {
    return retired_ && retired_->load(std::memory_order_acquire);
}
bool RecordingLease::Completed() const {
    if(Retired())return true; // discarded recordings have no remaining GPU use
    auto record=record_.lock();
    if(!record)return completed_&&completed_->load(std::memory_order_acquire);
    const auto& r=*static_cast<const Recording*>(record.get());
    if(r.forwarding.load(std::memory_order_acquire)||r.failed.load(std::memory_order_acquire))return false;
    const auto value=r.value.load(std::memory_order_acquire);if(!value)return false;
    const auto done=r.fence->GetCompletedValue();
    return done!=UINT64_MAX&&done>=value&&!r.forwarding.load(std::memory_order_acquire)&&r.value.load(std::memory_order_acquire)==value;
}
bool RecordingLease::SameRecording(const RecordingLease& other) const {
    return retired_ && retired_==other.retired_;
}
uint32_t RecordingLease::Submissions() const {
    auto record=record_.lock();
    if(!record)return 0;
    const auto value=static_cast<const Recording*>(record.get())->value.load(std::memory_order_acquire);
    return value>0xffffffffull?0xffffffffu:static_cast<uint32_t>(value);
}
uint64_t RecordingLease::SubmissionOrder(ID3D12CommandQueue* consumer) const {
    if(!position_ || !Ready(consumer))return 0;
    const auto order=position_->order.load(std::memory_order_acquire);
    if(position_->queue.load(std::memory_order_acquire)!=reinterpret_cast<uintptr_t>(consumer) || !Ready(consumer))return 0;
    return order;
}
uint64_t RecordingLease::SingleSubmissionFrame() const {
    return Retired() && position_ && completed_->load(std::memory_order_acquire)
        ? position_->frame.load(std::memory_order_acquire) : 0;
}
void TraceGpuProgress(){
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(!lock.owns_lock()){trace::Record("nr_progress_busy",nullptr);return;}
    for(const auto& r:recordings)if(r){
        trace::Record("nr_gpu_progress",reinterpret_cast<void*>(r->last_queue.load()),r->fence.Get(),r->value.load(),r->fence->GetCompletedValue());
        trace::Record("nr_recording",reinterpret_cast<void*>(r->last_queue.load()),r->list,r->valid->load(),r->forwarding.load());
    }
}
void MarkSwapchainBuffer(ID3D12Resource* r){if(r){const UINT value=1;r->SetPrivateData(swapchain_key,sizeof(value),&value);}}
static bool Record(ID3D12GraphicsCommandList* list,const void* core,const void* handle,FgContract f,const Runtime& runtime,InputOverride* replacement,const void* parameters,const FrameStates* declared) {
    if(!settings::EffectsReady())return false;
    if(!list || (list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType()!=D3D12_COMMAND_LIST_TYPE_COMPUTE))return false;
    if(internal)return false;Internal guard;na::dlss::InjectorCallScope origin;
    trace::Record("nr_begin",nullptr,list);
    struct End {ID3D12GraphicsCommandList* list;~End(){trace::Record("nr_end",nullptr,list);}} end{list};
    std::lock_guard<std::mutex> lock(mutex);Collect();
    Context* ctx=nullptr; for(auto& c:contexts)if(c->core==core && c->handle==handle)ctx=c.get();
    if(!ctx){if(contexts.size()>=8)return false;auto c=std::make_unique<Context>();c->core=core;c->handle=handle;ctx=c.get();contexts.push_back(std::move(c));contexts_count.store(static_cast<uint32_t>(contexts.size()));}
    status.active=0;status.source=declared?2u:1u;
    status.input_states_known=0;status.input_states_ready=0;status.hudless_replaced=0;status.state_contract_mask=0;status.frame_id=f.frame_id;
    status.backbuffer_is_swapchain=IsSwapchain(f.color.resource);
    status.output_real_present=f.real_output.resource!=nullptr;
    status.output_real_is_swapchain=IsSwapchain(f.real_output.resource);
    const auto identity=ctx->identity.Resolve(f);
    status.identity_mode=ctx->identity.mode;status.multi_count=f.has_multi_count?f.multi_count:1;
    status.multi_index=f.has_multi_index?f.multi_index:1;status.list_type=list->GetType();
    if(!identity){++status.skipped;Reason("Neural Rendering needs a valid native FG inner-frame sequence.");return false;}
    if(ctx->identity_mode!=ctx->identity.mode){
        // IDs from different protocols must not collide. Recordings retain
        // old payloads independently until their submitted GPU work retires.
        ctx->cache={};for(auto& p:ctx->packets)p.reset();for(auto& live:ctx->live)live=false;
        ctx->feature.reset();ctx->identity_mode=ctx->identity.mode;
        ctx->setting_frame.reset();
    }
    f.frame_id=*identity;status.frame_id=f.frame_id;
    // A preference change takes effect on the next real image, not between
    // the generated images of one pair. Resolve identity even while off.
    if(!ctx->setting_frame || f.frame_id>*ctx->setting_frame){
        ctx->setting_frame=f.frame_id;
        const auto& options=settings::Get();
        ctx->frame_look=ReadLook(options);
        ctx->frame_model=options.nr_model.load();
        ctx->frame_enabled=options.nr_enabled.load()!=0 && ctx->frame_look.intensity!=0;
        if(!ctx->frame_enabled)ctx->feature.reset();
    }
    bool frame_enabled=f.frame_id==*ctx->setting_frame && ctx->frame_enabled;
    // A delayed inner call for an older enhanced frame retains its decision
    // while that frame's payload is live. Older disabled/retired images never
    // acquire a new enhancement merely because the preference changed.
    for(uint32_t i=0;i<FgFrameCache::Capacity;++i)
        if(ctx->live[i] && ctx->packets[i] && ctx->packets[i]->id==f.frame_id)frame_enabled=true;
    if(!frame_enabled){Reason("Neural Rendering is off for this real frame.");return false;}
    if(!f.camera_motion || f.motion_jittered){++status.skipped;Reason("Neural Rendering needs unjittered camera-inclusive motion vectors.");return false;}
    if(!Region(f.color) || !Region(f.hudless) || !Region(f.depth) || !Region(f.motion) ||
        f.color.region.width!=f.hudless.region.width || f.color.region.height!=f.hudless.region.height ||
        f.color.resource->GetDesc().Format!=f.hudless.resource->GetDesc().Format || f.distortion.resource ||
        !f.has_hdr || !f.has_motion_x || !f.has_motion_y || !std::isfinite(f.motion_x) || !std::isfinite(f.motion_y)) {
        ++status.skipped;Reason("Neural Rendering is waiting for matching FG picture and guide regions.");return false;
    }
    if(f.color.resource==f.hudless.resource && (f.color.region.x!=f.hudless.region.x || f.color.region.y!=f.hudless.region.y)) {
        ++status.skipped;Reason("Neural Rendering needs separate nonoverlapping FG image regions.");return false;
    }
    InputStates input_states(list,f,replacement!=nullptr,declared);
    status.input_states_ready=input_states.ready;
    status.input_states_known=input_states.ready && !status.state_contract_mask;
    if(!input_states.ready){++status.skipped;Reason("Neural Rendering is waiting for observed native FG input states.");return false;}
    using namespace na::hooking::variants;
    if(Active(Kind::CommandList) && CoverageOf(Kind::CommandList,list)!=Coverage::Complete){++status.skipped;Reason("Neural Rendering needs tracked native FG command lists.");return false;}
    ComPtr<ID3D12Device> device; if(FAILED(list->GetDevice(IID_PPV_ARGS(&device))))return false;
    auto* recording=Track(list,device.Get());if(!recording){++status.skipped;Reason("Neural Rendering is waiting for its recorded frames to finish.");return false;}
    // Retain a small history for delayed MFG calls, recycle only payloads with
    // no recorded/submitted consumers left. Slots retain their allocations.
    for(uint32_t i=0;i<FgFrameCache::Capacity;++i) if(ctx->live[i] && ctx->packets[i].use_count()==1 &&
        ctx->packets[i]->id<f.frame_id && f.frame_id-ctx->packets[i]->id>2 && ctx->cache.WasSubmitted(ctx->tickets[i])) {
        if(ctx->cache.RetireCompleted(ctx->tickets[i]))ctx->live[i]=false;
    }
    auto decision=ctx->cache.Acquire(f.frame_id);
    if(decision.action==FgFrameCache::Action::Record && !f.has_frame_id && status.multi_index>1){
        ctx->cache.AbandonUnsubmitted(decision.ticket);++status.skipped;
        Reason("Neural Rendering did not enhance the first FG inner frame.");return false;
    }
    if(decision.action==FgFrameCache::Action::Full || decision.action==FgFrameCache::Action::Expired || decision.action==FgFrameCache::Action::Pending){++status.skipped;Reason("Neural Rendering is waiting for its real-frame cache.");return false;}
    const auto index=decision.ticket.slot;
    auto& packet=ctx->packets[index];
    if(decision.action!=FgFrameCache::Action::Record) {
        if(!packet || !packet->successful || !packet->composition.Full())return false;
        const auto cached=packet->composition.Full()->GetDesc();
        if(cached.Width!=f.color.region.width || cached.Height!=f.color.region.height || cached.Format!=f.color.resource->GetDesc().Format) {
            ++status.skipped;Reason("Native FG reused a frame identity with a different picture shape.");return false;
        }
        // Native FG evaluations of one feature already require GPU ordering:
        // its own temporal history and these cached images follow that same
        // caller-established order, without an injected cross-queue wait.
        Keep(*recording,packet);
        recording->destinations.emplace_back(f.color.resource);recording->destinations.emplace_back(f.hudless.resource);
        if(input_states.replace_hudless && !ReplaceHudless(list,device.Get(),*packet,f,parameters,*replacement)){
            Reason("Neural Rendering could not prepare its FG HUD-free input.");return false;}
        CopyRegion(list,packet->composition.Full(),f.color);
        if(!input_states.replace_hudless && f.hudless.resource!=f.color.resource)CopyRegion(list,packet->composition.Hudless(),f.hudless);
        ++status.reused;status.active=1;Reason("Neural Rendering is active before native Frame Generation.");return true;
    }
    if(!packet)packet=std::make_shared<Packet>();
    else if(packet->receipt_set && !packet->composition.TryRecycle()){ctx->cache.AbandonUnsubmitted(decision.ticket);++status.skipped;return false;}
    if(packet->feature && packet->feature->device.Get()!=device.Get())packet=std::make_shared<Packet>();
    if(packet->hudless_override){
        const auto owned=packet->hudless_override->GetDesc(),target=f.hudless.resource->GetDesc();
        if(owned.Width!=target.Width || owned.Height!=target.Height || owned.Format!=target.Format)packet->hudless_override.Reset();
    }
    packet->id=f.frame_id;packet->receipt_set=false;packet->successful=false;packet->timed=false;
    packet->timing_fence.Reset();packet->timing_value=packet->frequency=0;ctx->live[index]=true;ctx->tickets[index]=decision.ticket;
    packet->producer=recording->valid;
    Keep(*recording,packet); // lifetime starts BEFORE any NR GPU commands
    const auto fmt=f.hudless.resource->GetDesc().Format;
    const uint32_t mode=f.hdr ? (fmt==DXGI_FORMAT_R16G16B16A16_FLOAT?2u:1u):0u;
    if(mode==1 && fmt!=DXGI_FORMAT_R10G10B10A2_UNORM){Reason("Neural Rendering needs a supported HDR encoding.");return false;}
    const Look look = ctx->frame_look;
    if(!ctx->feature || ctx->feature->w!=f.color.region.width || ctx->feature->h!=f.color.region.height ||
        ctx->feature->mode!=mode || ctx->feature->format!=fmt || ctx->feature->device.Get()!=device.Get() ||
        ctx->feature->model!=ctx->frame_model) {
        packet->feature=std::make_shared<Feature>();
        packet->feature->core=core;
        if(!MakeFeature(list,device.Get(),runtime,f,mode,look,ctx->frame_model,packet->feature)){ctx->feature.reset();Reason("Neural Rendering could not create its pre-FG feature.");return false;}
        ctx->feature=packet->feature;
    } else packet->feature=ctx->feature;
    auto& n=*packet->feature; auto* p=n.params;
    const uint64_t signature = look.Signature();
    // A skipped real image or changed reconstruction settings invalidates NR's
    // temporal history even when the game's own FG history did not reset.
    n.reset=n.reset || signature!=n.signature || f.frame_id-n.last_frame!=1;
    n.signature=signature;
    packet->refs[0]=f.color.resource;packet->refs[1]=f.hudless.resource;packet->refs[2]=f.depth.resource;packet->refs[3]=f.motion.resource;
    if(!packet->queries) {
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,2,0};
        device->CreateQueryHeap(&qd,IID_PPV_ARGS(&packet->queries));
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=16;rd.Height=rd.DepthOrArraySize=rd.MipLevels=1;
        rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&packet->timestamps));
    }
    if(packet->queries && packet->timestamps)list->EndQuery(packet->queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
    CompositionSurface original{f.hudless.resource,f.hudless.region.x,f.hudless.region.y};
    if(mode && !packet->input.Record(list,false,original,nullptr,nullptr,n.color.Get(),mode,static_cast<float>(look.paper_white)))return false;
    p->Set("DLSSNR.Color",mode?n.color.Get():f.hudless.resource);p->Set("DLSSNR.Depth",f.depth.resource);
    p->Set("DLSSNR.MVec",f.motion.resource);p->Set("DLSSNR.Output",n.nr.Get());p->Set("DLSSNR.Reset",n.reset||f.reset?1u:0u);
    p->Set("DLSSNR.DepthInverted",f.depth_inverted);p->Set("DLSSNR.MVecScaleX",f.motion_x*n.w);p->Set("DLSSNR.MVecScaleY",f.motion_y*n.h);
    look.Apply(p);
    const FgRegion compact{0,0,n.w,n.h,15};SetRegion(p,"Color",mode?compact:f.hudless.region);
    SetRegion(p,"Depth",f.depth.region);SetRegion(p,"MVec",f.motion.region);SetRegion(p,"Output",compact);
    if(!Good(reinterpret_cast<EvaluateFn>(n.rt.evaluate_feature)(list,n.handle,p,nullptr))){n.reset=true;ctx->feature.reset();Reason("Neural Rendering pre-FG evaluation failed.");return false;}
    n.reset=false;n.last_frame=f.frame_id;++status.evaluates;
    Barrier(list,n.nr.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const bool converted=!mode || packet->output.Record(list,true,original,n.nr.Get(),n.color.Get(),n.enhanced.Get(),mode,static_cast<float>(look.paper_white));
    const auto alpha=declared?(f.alpha.resource?f.alpha:f.ui):FgSurface{};
    const auto composition_mode=alpha.resource?(f.alpha.resource?UiComposition::AlphaRed:UiComposition::UiAlpha):
        (declared && declared->preserve_additive_ui?UiComposition::AdditiveResidual:UiComposition::EqualPixels);
    packet->refs[4]=alpha.resource;
    const bool composed=converted && packet->composition.Record(list,n.w,n.h,{f.color.resource,f.color.region.x,f.color.region.y},
        original,{mode?n.enhanced.Get():n.nr.Get(),0,0},{alpha.resource,alpha.region.x,alpha.region.y},composition_mode);
    Barrier(list,n.nr.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if(!composed){Reason("Neural Rendering could not compose the pre-FG picture.");return false;}
    if(input_states.replace_hudless && !ReplaceHudless(list,device.Get(),*packet,f,parameters,*replacement)){
        Reason("Neural Rendering could not prepare its FG HUD-free input.");return false;}
    CopyRegion(list,packet->composition.Full(),f.color);
    if(!input_states.replace_hudless && f.hudless.resource!=f.color.resource)CopyRegion(list,packet->composition.Hudless(),f.hudless);
    if(packet->queries && packet->timestamps) {
        list->EndQuery(packet->queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
        list->ResolveQueryData(packet->queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,packet->timestamps.Get(),0);
    }
    packet->successful=true;ctx->cache.Recorded(decision.ticket);status.width=n.w;status.height=n.h;status.active=1;
    Reason("Neural Rendering is active before native Frame Generation.");
    return true;
}
void Before(ID3D12GraphicsCommandList* list,const void* core,const void* handle,const void* parameters,const Runtime& runtime,InputOverride* replacement) {
    ComPtr<ID3D12Device> device;
    if(list && SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && slconsumer::OwnsDevice(device.Get()))return;
    if(parameters)Record(list,core,handle,ReadFgContract(static_cast<const NVSDK_NGX_Parameter*>(parameters)),runtime,replacement,parameters,nullptr);
}
bool RecordFrame(ID3D12GraphicsCommandList* list,const void* core,const void* stream,const FgContract& frame,const Runtime& runtime,const FrameStates& states) {
    return Record(list,core,stream,frame,runtime,nullptr,nullptr,&states);
}
Submission::Submission(ID3D12CommandQueue* q,UINT n,ID3D12CommandList* const* lists) {
    if(internal || !records_count.load())return;
    for(UINT i=0;i<n;++i) {
        IUnknown* raw=nullptr;UINT bytes=sizeof(raw);
        if(lists[i] && SUCCEEDED(lists[i]->GetPrivateData(token_id,&bytes,&raw)) && raw) {
            auto r=static_cast<Token*>(raw)->recording.lock();raw->Release();
            if(r && r->valid->load()) {
                auto at=std::find(records_,records_+count_,r);
                if(at!=records_+count_)std::rotate(at,at+1,records_+count_); // last execution wins
                else if(count_<64)records_[count_++]=r;
            }
        }
    }
    if(!count_)return; // ordinary game/helper submissions never enter an NR lock
    // Lock in pointer order to avoid deadlock, but preserve the game's actual
    // batch order for consumers selecting the last scene writer.
    std::shared_ptr<void> original[64];
    std::copy(records_,records_+count_,original);
    std::sort(records_,records_+count_,[](const auto& a,const auto& b){return std::less<const void*>{}(a.get(),b.get());});
    for(uint32_t i=0;i<count_;++i)ordinals_[i]=uint32_t(std::find(original,original+count_,records_[i])-original);
    ++internal;entered_=true;queue_=q;
    for(uint32_t i=0;i<count_;++i){auto& r=*static_cast<Recording*>(records_[i].get());
        r.forwarding.fetch_add(1);locks_[i]=std::unique_lock<std::mutex>(r.submission_mutex);}
    if(auto prepare=submission_prepare.load(std::memory_order_acquire))prepare(q,n,lists);
}
Submission::~Submission() {
    if(!queue_)return;
    // J2's observed Execute scope serializes forwards on this queue. These
    // numbers compare same-queue submissions only, never different queues.
    const auto base=submission_sequence.fetch_add(count_,std::memory_order_relaxed)+1;
    for(uint32_t i=0;i<count_;++i){auto& r=*static_cast<Recording*>(records_[i].get());
        r.last_queue.store(reinterpret_cast<uintptr_t>(queue_));
        uint64_t frequency=0;queue_->GetTimestampFrequency(&frequency);r.frequency.store(frequency);
        if(FAILED(queue_->Signal(r.fence.Get(),++r.value)))r.failed.store(true);
        else {
            r.position->queue.store(reinterpret_cast<uintptr_t>(queue_),std::memory_order_relaxed);
            if (r.position->tag_game_frame.load(std::memory_order_acquire))
                r.position->frame.store(r.value.load() == 1 ? na::eventlog::Frame() + 1 : 0,
                                        std::memory_order_relaxed);
            r.position->order.store(base+ordinals_[i],std::memory_order_release);
            if(!r.packets.empty())submissions.fetch_add(1);
        }
        trace::Record("nr_receipt",queue_,r.fence.Get(),r.value.load(),r.fence->GetCompletedValue());
        r.forwarding.fetch_sub(1);
        locks_[i].unlock(); // before the shared Recording owner can be destroyed
    }
    if(entered_)--internal;
}
} // namespace na::nr::native
#else
namespace na::nr::native {
InputOverride::~InputOverride(){}
void InputOverride::Bind(const void*,ID3D12Resource*){}
void Before(ID3D12GraphicsCommandList*,const void*,const void*,const void*,const Runtime&,InputOverride*){}
bool RecordFrame(ID3D12GraphicsCommandList*,const void*,const void*,const FgContract&,const Runtime&,const FrameStates&){return false;}
void Release(const void*,const void*){} void Prepare(ID3D12GraphicsCommandList*){} void Maintain(){}
void RetireBackbuffer(ID3D12Resource*){}
std::shared_ptr<const std::atomic<bool>> TrackUse(ID3D12GraphicsCommandList*){return {};}
RecordingLease RetainRecording(ID3D12GraphicsCommandList*,std::shared_ptr<void>,bool){return {};}
bool RecordingLease::Ready(ID3D12CommandQueue*)const{return false;}
bool RecordingLease::Retired()const{return false;}
bool RecordingLease::Completed()const{return false;}
bool RecordingLease::SameRecording(const RecordingLease&)const{return false;}
uint32_t RecordingLease::Submissions()const{return 0;}
uint64_t RecordingLease::SubmissionOrder(ID3D12CommandQueue*)const{return 0;}
uint64_t RecordingLease::SingleSubmissionFrame()const{return 0;}
void TraceGpuProgress(){}
void PrepareDevice(ID3D12Device*){}
void MarkSwapchainBuffer(ID3D12Resource*){}
void Register(const void*,const void*){}
void CoreShutdown(const void*){}
void After(const void*,const void*,int32_t){}
void ReportUnavailable(const char*){}
void Reset(ID3D12GraphicsCommandList*){} bool OwnsRoute(){return false;} Status GetStatus(){return {};}
Submission::Submission(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*){} Submission::~Submission(){}
}
#endif
