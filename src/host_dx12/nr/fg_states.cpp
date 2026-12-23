#include "host_dx12/nr/fg_states.hpp"
#include <atomic>
#include <vector>
#include "host_dx12/hooking/variant_registry.hpp"
namespace na::nr::states {
namespace {
const GUID key={0x156d114c,0xf816,0x455e,{0xb2,0xf0,0x11,0x48,0xa9,0x19,0x16,0x72}};
void* barrier_original[8]{};
template<unsigned I> void STDMETHODCALLTYPE Enhanced(ID3D12GraphicsCommandList7* list,UINT count,const D3D12_BARRIER_GROUP* groups){
    // Enhanced layouts are a different contract. Never reuse a legacy state
    // across them; a subsequent observed legacy transition can qualify again.
    InvalidateEnhanced(list);
    const auto native=reinterpret_cast<EnhancedNative>(barrier_original[I]);
    if(const auto forward=g_enhanced_forward.load(std::memory_order_acquire))forward(list,count,groups,native);
    else native(list,count,groups);
}
const GUID watch_key={0x681d2521,0x2aaf,0x4457,{0x9a,0xd1,0x72,0x53,0x91,0x55,0x23,0x91}};
const GUID queue_key={0x681d2522,0x2aaf,0x4457,{0x9a,0xd1,0x72,0x53,0x91,0x55,0x23,0x91}};
struct Entry { ID3D12Resource* resource; D3D12_RESOURCE_STATES state; bool known; bool written=false; };
// Command-list recording is externally single-threaded by the D3D12 contract.
// Private data follows Reset/destruction; no resources or global locks retained.
struct State final:IUnknown {
    std::atomic<ULONG> refs{1};std::vector<Entry> entries;
    Evidence absent=Evidence::NoTransition;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** p) override {
        if(!p)return E_POINTER;*p=nullptr;if(id!=__uuidof(IUnknown))return E_NOINTERFACE;*p=this;AddRef();return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {return ++refs;}
    ULONG STDMETHODCALLTYPE Release() override {auto n=--refs;if(!n)delete this;return n;}
};
State* Get(ID3D12GraphicsCommandList* list,bool create) {
    IUnknown* p=nullptr;UINT size=sizeof(p);
    if(SUCCEEDED(list->GetPrivateData(key,&size,&p)) && p)return static_cast<State*>(p);
    if(!create)return nullptr;auto* s=new State;
    if(FAILED(list->SetPrivateDataInterface(key,s))){s->Release();return nullptr;}return s;
}
}
bool InstallEnhancedInvalidation(){
    using namespace na::hooking::variants;
    static void* thunks[]={reinterpret_cast<void*>(&Enhanced<0>),reinterpret_cast<void*>(&Enhanced<1>),reinterpret_cast<void*>(&Enhanced<2>),reinterpret_cast<void*>(&Enhanced<3>),reinterpret_cast<void*>(&Enhanced<4>),reinterpret_cast<void*>(&Enhanced<5>),reinterpret_cast<void*>(&Enhanced<6>),reinterpret_cast<void*>(&Enhanced<7>)};
    static const SlotSpec spec{80,8,thunks,barrier_original};
    return Register(Kind::CommandList7,&spec,1);
}
void Reset(ID3D12GraphicsCommandList* list){if(list)list->SetPrivateDataInterface(key,nullptr);}
void InvalidateEnhanced(ID3D12GraphicsCommandList* list){
    if(!list)return;auto* s=Get(list,true);if(!s)return;
    s->entries.clear();s->absent=Evidence::EnhancedInvalidated;s->Release();
}
void Observe(ID3D12GraphicsCommandList* list,UINT count,const D3D12_RESOURCE_BARRIER* barriers) {
    if(!list || !count || !barriers)return;auto* s=Get(list,true);if(!s)return;
    for(UINT i=0;i<count;++i){const auto& b=barriers[i];
        if(b.Type==D3D12_RESOURCE_BARRIER_TYPE_ALIASING){s->entries.clear();s->absent=Evidence::AliasingInvalidated;continue;}
        if(b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
           (b.Transition.Subresource!=0 && b.Transition.Subresource!=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES))continue;
        Entry* e=nullptr;for(auto& v:s->entries)if(v.resource==b.Transition.pResource){e=&v;break;}
        if(!e){if(s->entries.size()==512)s->entries.erase(s->entries.begin());s->entries.push_back({b.Transition.pResource,{},{}});e=&s->entries.back();}
        constexpr unsigned write=D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_COPY_DEST;
        e->written |= ((b.Transition.StateBefore|b.Transition.StateAfter)&write)!=0;
        e->state=b.Transition.StateAfter;e->known=b.Flags!=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
    }s->Release();
}
Evidence Inspect(ID3D12GraphicsCommandList* list,ID3D12Resource* r,D3D12_RESOURCE_STATES& state) {
    state=static_cast<D3D12_RESOURCE_STATES>(~0u); // unknown is NOT COMMON
    if(!list || !r)return Evidence::NoTransition;
    using namespace na::hooking::variants;
    if(Active(Kind::CommandList7)) {ID3D12GraphicsCommandList7* extended=nullptr;
        if(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&extended)))){
            const auto coverage=CoverageOf(Kind::CommandList7,extended);extended->Release();
            if(coverage!=Coverage::Complete)return Evidence::UncoveredList;
        }
    }
    auto* s=Get(list,false);if(!s)return Evidence::NoTransition;auto result=s->absent;
    for(const auto& v:s->entries)if(v.resource==r){result=v.known?Evidence::Known:Evidence::SplitPending;if(v.known)state=v.state;break;}
    s->Release();return result;
}
ID3D12CommandQueue* WatchPresentBuffer(ID3D12Resource* resource) {
    if(!resource)return nullptr;
    const UINT watched=1;resource->SetPrivateData(watch_key,sizeof(watched),&watched);
    IUnknown* object=nullptr;UINT size=sizeof(object);
    if(FAILED(resource->GetPrivateData(queue_key,&size,&object)) || !object)return nullptr;
    ID3D12CommandQueue* queue=nullptr;object->QueryInterface(IID_PPV_ARGS(&queue));object->Release();return queue;
}
void Submitted(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists) {
    if(!queue || !lists || queue->GetDesc().Type!=D3D12_COMMAND_LIST_TYPE_DIRECT)return;
    for(UINT i=0;i<count;++i){
        ID3D12GraphicsCommandList* list=nullptr;
        if(!lists[i] || FAILED(lists[i]->QueryInterface(IID_PPV_ARGS(&list))))continue;
        auto* s=Get(list,false);list->Release();if(!s)continue;
        for(const auto& entry:s->entries){
            if(!entry.resource || !entry.known || !entry.written || entry.state!=D3D12_RESOURCE_STATE_PRESENT)continue;
            UINT watched=0,size=sizeof(watched);
            if(SUCCEEDED(entry.resource->GetPrivateData(watch_key,&size,&watched)) && watched)
                entry.resource->SetPrivateDataInterface(queue_key,queue);
        }
        s->Release();
    }
}
bool Read(ID3D12GraphicsCommandList* list,ID3D12Resource* r,D3D12_RESOURCE_STATES& state){return Inspect(list,r,state)==Evidence::Known;}
const char* Name(Evidence e){switch(e){
case Evidence::Known:return "observed";case Evidence::NoTransition:return "no_transition";
case Evidence::SplitPending:return "split_pending";case Evidence::EnhancedInvalidated:return "enhanced_invalidated";
case Evidence::AliasingInvalidated:return "aliasing_invalidated";case Evidence::UncoveredList:return "uncovered_list";
case Evidence::NgxReadContract:return "ngx_read_contract";
}return "unknown";}
}
