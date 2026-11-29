#include "scene_frame.hpp"
#include "scoped_bindings.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/depth_format.hpp"
#include <algorithm>
namespace na::scale {
namespace {
void transition(ID3D12GraphicsCommandList* l,ID3D12Resource* r,D3D12_RESOURCE_STATES a,D3D12_RESOURCE_STATES b,UINT sub=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
    if(a==b)return;D3D12_RESOURCE_BARRIER x{};x.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition={r,sub,a,b};l->ResourceBarrier(1,&x);
}
void copy(ID3D12GraphicsCommandList* l,ID3D12Resource* src,UINT ss,ID3D12Resource* dst,UINT ds) {
    D3D12_TEXTURE_COPY_LOCATION a{},b{};a.pResource=src;a.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;a.SubresourceIndex=ss;
    b.pResource=dst;b.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;b.SubresourceIndex=ds;l->CopyTextureRegion(&b,0,0,0,&a,nullptr);
}
}
std::shared_ptr<SceneFrame> SceneFrame::Create(ID3D12Device* dev,FrameSpec spec,std::string& error) {
    error.clear();const auto fail=[&](const char* why)->std::shared_ptr<SceneFrame>{error=why;return {};};
    if(!dev||!spec.group||!spec.color||!spec.depth||spec.color==spec.depth||spec.members.size()!=spec.group->Members().size())
        return fail("frame requires the complete admitted scene group");
    const auto* color=spec.group->Find(spec.color);const auto* depth=spec.group->Find(spec.depth);
    if(!color||!depth||color->role!=Role::Color||depth->role!=Role::Depth)return fail("frame scene roles are not identified");
    const auto render=spec.group->Render(),output=spec.group->Output();
    if(color->reduced_desc.Width!=render.width||color->reduced_desc.Height!=render.height||
       depth->reduced_desc.Width!=render.width||depth->reduced_desc.Height!=render.height||
       color->native_desc.Width!=output.width||color->native_desc.Height!=output.height)
        return fail("frame active inputs and output do not match their group extents");
    auto p=std::shared_ptr<SceneFrame>(new SceneFrame);p->spec_=std::move(spec);
    for(const auto& state:p->spec_.members) {
        const auto* m=p->spec_.group->Find(state.member);
        if(!m||m->initial_state!=D3D12_RESOURCE_STATE_COMMON||std::any_of(p->promotions_.begin(),p->promotions_.end(),[&](const auto& x){return x.member==m;}))
            return fail("frame state membership is missing or duplicated");
        const auto& d=m->reduced_desc;
        if(d.MipLevels!=1||d.DepthOrArraySize!=1||d.SampleDesc.Count!=1||m->native_desc.MipLevels!=1||m->native_desc.DepthOrArraySize!=1)
            return fail("frame promotion needs resolved plain scene members");
        Promotion x;x.state=state;x.member=m;
        if(state.native_transfer_only){
            if((m->native_desc.Flags&(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET|D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL|D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))||state.seed_history||m->id==p->spec_.color||m->id==p->spec_.depth)
                return fail("transfer-only companion has a shader-write or primary-scene role");
            p->promotions_.push_back(std::move(x));continue;
        }
        if(m->role==Role::Depth) {
            if(!na::depth::PlaneZeroCopiesToR32F(d.Format))
                return fail("frame depth promotion currently requires the identified 32-bit plane");
            D3D12_RESOURCE_DESC plane=d;plane.Format=DXGI_FORMAT_R32_FLOAT;plane.Flags=D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
            if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&plane,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&x.plane))))
                return fail("frame depth plane allocation failed");
            x.depth=DepthRestore::Create(dev,x.plane.Get(),m->native.Get(),0,error);if(!x.depth)return {};
            D3D12_FEATURE_DATA_FORMAT_INFO fi{d.Format};
            if(FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,&fi,sizeof fi)))return fail("frame depth plane count unavailable");
            if(fi.PlaneCount==2) {
                if(state.seed_state==static_cast<D3D12_RESOURCE_STATES>(~0u))return fail("stencil initialization needs its actual native entry state");
                plane.Format=DXGI_FORMAT_R8_UINT;plane.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&plane,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&x.stencil_small))))
                    return fail("frame reduced stencil plane allocation failed");
                plane.Width=m->native_desc.Width;plane.Height=m->native_desc.Height;
                if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&plane,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&x.stencil_full))))
                    return fail("frame full stencil plane allocation failed");
                x.stencil=ColorRestore::Create(dev,x.stencil_small.Get(),x.stencil_full.Get(),0,DXGI_FORMAT_R8_UINT,error);if(!x.stencil)return {};
                x.seed_stencil=ColorRestore::Create(dev,x.stencil_full.Get(),x.stencil_small.Get(),0,DXGI_FORMAT_R8_UINT,error);if(!x.seed_stencil)return {};
            }
        } else {
            x.color=ColorRestore::Create(dev,m->reduced.Get(),m->native.Get(),0,d.Format,error);if(!x.color)return {};
        }
        if(state.seed_history) {
            if(m->role!=Role::History||state.seed_state==static_cast<D3D12_RESOURCE_STATES>(~0u))return fail("history seed needs its identified role and actual entry state");
            x.seed=ColorRestore::Create(dev,m->native.Get(),m->reduced.Get(),0,d.Format,error);if(!x.seed)return {};
        }
        p->promotions_.push_back(std::move(x));
    }
    return p;
}
std::shared_ptr<SceneFrame> SceneFrame::NewFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto next=std::shared_ptr<SceneFrame>(new SceneFrame);next->spec_=spec_;next->promotions_=promotions_;
    for(auto& x:next->promotions_){x.written=x.pending=x.stencil_initialized=false;x.pending_recordings.clear();x.native_recordings.clear();}
    return next;
}
void SceneFrame::NativeCurrent(uint64_t member,ID3D12GraphicsCommandList* recording) {
    const auto key=std::make_pair(na::observe::IdOf(recording),na::observe::ListRecording(recording));
    std::lock_guard<std::mutex> lock(mutex_);for(auto& x:promotions_)if(x.state.member==member){
        x.pending_recordings.erase(key);x.pending=!x.pending_recordings.empty();}
}
void SceneFrame::UpdateStates(const std::vector<FrameMemberState>& current,bool seed) {
    std::lock_guard<std::mutex> lock(mutex_);
    for(const auto& state:current)for(auto& x:promotions_)if(x.state.member==state.member){
        if(seed)x.state.seed_state=state.native_state;else x.state.native_state=state.native_state;
    }
}
bool SceneFrame::SeedHistories(ID3D12GraphicsCommandList* l) {
    const na::observe::HostWorkScope host;
    std::lock_guard<std::mutex> lock(mutex_);
    if(seeded_)return true;
    if(!l||!na::observe::ListRasterStateRestorable(l))return false;
    if(!na::nr::native::RetainRecording(l,shared_from_this()))return false;
    const auto recording=std::make_pair(na::observe::IdOf(l),na::observe::ListRecording(l));
    for(auto& x:promotions_) {
      if(x.seed && !x.written) {
        transition(l,x.member->native.Get(),x.state.seed_state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        transition(l,x.member->reduced.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET);
        x.seed->Record(l);
        transition(l,x.member->reduced.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON);
        transition(l,x.member->native.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,x.state.seed_state);
      }
      if(x.seed_stencil && !x.stencil_initialized){const auto native=x.native_recordings.find(recording);
          Stencil(l,x,true,native!=x.native_recordings.end()?native->second[1]:x.state.seed_state);x.stencil_initialized=true;}
    }
    seeded_=na::observe::RestoreListState(l);return seeded_;
}
void SceneFrame::Stencil(ID3D12GraphicsCommandList* l,Promotion& x,bool seed,D3D12_RESOURCE_STATES native) {
    auto* source=seed?x.member->native.Get():x.member->reduced.Get();
    auto* target=seed?x.member->reduced.Get():x.member->native.Get();
    auto* a=seed?x.stencil_full.Get():x.stencil_small.Get();auto* b=seed?x.stencil_small.Get():x.stencil_full.Get();
    const auto ss=seed?native:D3D12_RESOURCE_STATE_COMMON;
    const auto ts=seed?D3D12_RESOURCE_STATE_COMMON:D3D12_RESOURCE_STATE_DEPTH_READ;
    transition(l,source,ss,D3D12_RESOURCE_STATE_COPY_SOURCE,1);transition(l,a,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    copy(l,source,1,a,0);transition(l,source,D3D12_RESOURCE_STATE_COPY_SOURCE,ss,1);
    transition(l,a,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(l,b,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_RENDER_TARGET);
    (seed?x.seed_stencil:x.stencil)->Record(l);
    transition(l,a,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
    transition(l,b,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(l,target,ts,D3D12_RESOURCE_STATE_COPY_DEST,1);copy(l,b,0,target,1);
    transition(l,target,D3D12_RESOURCE_STATE_COPY_DEST,seed?ts:native,1);
    transition(l,b,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
}
void SceneFrame::Written(uint64_t member,ID3D12GraphicsCommandList* recording) {
    const auto key=std::make_pair(na::observe::IdOf(recording),na::observe::ListRecording(recording));
    std::lock_guard<std::mutex> lock(mutex_);if(finished_)return;
    for(auto& x:promotions_)if(x.state.member==member){x.written=x.pending=true;x.pending_recordings.insert(key);dirty_=true;outcome_=na::j2::PhysicalOutcome::Unavailable;return;}
}
void SceneFrame::ObserveUsesLocked(const std::pair<uint64_t,uint64_t>& key,const std::vector<ResourceUse>& uses,bool written){
    constexpr UINT writes=D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    for(const auto& use:uses)for(auto& x:promotions_)if(x.state.member==use.member){
        auto state=x.native_recordings.emplace(key,std::array<D3D12_RESOURCE_STATES,2>{x.state.native_state,x.state.native_state}).first;
        if(use.subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES||use.subresource==0)state->second[0]=use.state;
        if(use.subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES||use.subresource==1)state->second[1]=use.state;
        if(written&&(use.state&writes)){x.written=x.pending=dirty_=true;x.pending_recordings.insert(key);outcome_=na::j2::PhysicalOutcome::Unavailable;}
        break;
    }
}
void SceneFrame::ObserveNativeUses(ID3D12GraphicsCommandList* list,const std::vector<ResourceUse>& uses){
    const auto key=std::make_pair(na::observe::IdOf(list),na::observe::ListRecording(list));std::lock_guard<std::mutex> lock(mutex_);
    if(!finished_)ObserveUsesLocked(key,uses,false);
}
void SceneFrame::Applied(ID3D12GraphicsCommandList* list,const std::vector<ResourceUse>& uses){
    Applied(na::observe::IdOf(list),na::observe::ListRecording(list),uses);
}
void SceneFrame::Applied(uint64_t list,uint64_t recording,const std::vector<ResourceUse>& uses){
    const auto key=std::make_pair(list,recording);std::lock_guard<std::mutex> lock(mutex_);
    if(!finished_){ObserveUsesLocked(key,uses,true);ready_=true;}
}
void SceneFrame::StencilCleared(uint64_t member) {
    std::lock_guard<std::mutex> lock(mutex_);
    for(auto& x:promotions_)if(x.state.member==member)x.stencil_initialized=true;
}
void SceneFrame::Ready(){std::lock_guard<std::mutex> lock(mutex_);ready_=true;}
na::j2::PhysicalLookup SceneFrame::Input(std::shared_ptr<const na::j2::PhysicalInput>* out) {
    if(!out)return na::j2::PhysicalLookup::Unavailable;
    std::lock_guard<std::mutex> lock(mutex_);out->reset();
    if(!dirty_||finished_)return na::j2::PhysicalLookup::None;
    auto input=std::make_shared<na::j2::PhysicalInput>();
    input->generation=Generation();input->world_level=spec_.world_level;input->logical_color=spec_.color;input->logical_depth=spec_.depth;input->owner=shared_from_this();
    *out=input; // includes the generation even when the redirected frame is unavailable
    bool have_color=false,have_depth=false;
    for(const auto& x:promotions_){if(x.state.member==spec_.color)have_color=x.written;if(x.state.member==spec_.depth)have_depth=x.written;}
    if(!ready_||!have_color||!have_depth)return na::j2::PhysicalLookup::Unavailable;
    const auto* c=spec_.group->Find(spec_.color);const auto* d=spec_.group->Find(spec_.depth);
    input->color=c->reduced.Get();input->depth=d->reduced.Get();input->output=c->native.Get();
    input->color_state=input->depth_state=D3D12_RESOURCE_STATE_COMMON;
    input->render_w=spec_.group->Render().width;input->render_h=spec_.group->Render().height;
    for(const auto& x:promotions_)if(x.member==c)input->output_state=x.state.native_state;
    return na::j2::PhysicalLookup::Provided;
}
void SceneFrame::Outcome(na::j2::PhysicalOutcome x){std::lock_guard<std::mutex> lock(mutex_);if(!finished_)outcome_=x;}
bool SceneFrame::Finish(ID3D12GraphicsCommandList* l) {
    return Promote(l,true);
}
bool SceneFrame::Checkpoint(ID3D12GraphicsCommandList* l,const std::vector<FrameMemberState>& current) {
    return Promote(l,false,&current);
}
bool SceneFrame::HasPending(ID3D12GraphicsCommandList* list) {
    const auto recording=std::make_pair(na::observe::IdOf(list),na::observe::ListRecording(list));
    std::lock_guard<std::mutex> lock(mutex_);const std::pair<uint64_t,uint64_t> legacy{};
    return std::any_of(promotions_.begin(),promotions_.end(),[&](const auto& x){return x.pending&&(x.pending_recordings.count(recording)||x.pending_recordings.count(legacy));});
}
bool SceneFrame::Promote(ID3D12GraphicsCommandList* l,bool final,const std::vector<FrameMemberState>* current) {
    const na::observe::HostWorkScope host;
    std::lock_guard<std::mutex> lock(mutex_);
    if(finished_||!dirty_)return true;
    const auto recording=std::make_pair(na::observe::IdOf(l),na::observe::ListRecording(l));
    const std::pair<uint64_t,uint64_t> legacy{};
    if(!std::any_of(promotions_.begin(),promotions_.end(),[&](const auto& x){return x.pending&&(final||x.pending_recordings.count(recording)||x.pending_recordings.count(legacy));})){
        finished_=final;return true;
    }
    if(!l||!na::observe::ListRasterStateRestorable(l)||!na::nr::native::RetainRecording(l,shared_from_this()))return false;
    for(auto& x:promotions_) {
        if(!x.pending||(!final&&!x.pending_recordings.count(legacy)&&!x.pending_recordings.count(recording)))continue;
        if(x.state.native_transfer_only)return false; // owner must mirror/acknowledge its native transfer
        const auto recorded=x.native_recordings.find(recording);
        auto native_states=recorded!=x.native_recordings.end()?recorded->second:std::array<D3D12_RESOURCE_STATES,2>{x.state.native_state,x.state.native_state};
        if(current)for(const auto& state:*current)if(state.member==x.state.member){
            if(state.native_planes&1)native_states[0]=state.native_state;if(state.native_planes&2)native_states[1]=state.native_state;}
        const auto published=[&]{if(final)x.pending_recordings.clear();else{x.pending_recordings.erase(legacy);x.pending_recordings.erase(recording);}x.pending=!x.pending_recordings.empty();};
        if(x.state.member==spec_.color&&outcome_==na::j2::PhysicalOutcome::Evaluated){published();continue;}
        auto* reduced=x.member->reduced.Get();auto* native=x.member->native.Get();
        if(x.depth) {
            transition(l,reduced,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(l,x.plane.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=reduced;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.pResource=x.plane.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;l->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            transition(l,reduced,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
            transition(l,x.plane.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            const UINT depth_sub=x.stencil?0:D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            transition(l,native,native_states[0],D3D12_RESOURCE_STATE_DEPTH_WRITE,depth_sub);
            if(x.stencil)transition(l,native,native_states[1],D3D12_RESOURCE_STATE_DEPTH_READ,1);
            x.depth->Record(l);
            transition(l,native,D3D12_RESOURCE_STATE_DEPTH_WRITE,native_states[0],depth_sub);
            transition(l,x.plane.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            if(x.stencil)Stencil(l,x,false,native_states[1]);
        } else {
            transition(l,reduced,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            transition(l,native,native_states[0],D3D12_RESOURCE_STATE_RENDER_TARGET);x.color->Record(l);
            transition(l,native,D3D12_RESOURCE_STATE_RENDER_TARGET,native_states[0]);
            transition(l,reduced,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        }
        published();
    }
    if(!na::observe::RestoreListState(l))return false;
    finished_=final;return true;
}

thread_local PhysicalInputBridge* PhysicalInputBridge::current_bridge_=nullptr;
thread_local std::shared_ptr<SceneFrame> PhysicalInputBridge::current_,PhysicalInputBridge::reporting_;
bool PhysicalInputBridge::Bind(ID3D12GraphicsCommandList* l,std::shared_ptr<SceneFrame> frame) {
    if(!l||!frame)return false;
    const auto id=na::observe::IdOf(l),recording=na::observe::ListRecording(l);if(!id||!recording)return false;
    na::nr::native::Maintain();
    std::lock_guard<std::mutex> lock(mutex_);
    bound_.erase(std::remove_if(bound_.begin(),bound_.end(),[](const Bound& x){return x.lease.Retired();}),bound_.end());
    for(const auto& x:bound_)if(x.id==id&&x.recording==recording)return x.frame==frame;
    if(bound_.size()>=128)return false;
    auto lease=na::nr::native::RetainRecording(l,frame);if(!lease)return false;
    bound_.push_back({l,id,recording,std::move(frame),std::move(lease)});return true;
}
std::shared_ptr<SceneFrame> PhysicalInputBridge::Find(ID3D12GraphicsCommandList* l) {
    if(!l)return {};const auto id=na::observe::IdOf(l),recording=na::observe::ListRecording(l);
    std::lock_guard<std::mutex> lock(mutex_);
    for(const auto& x:bound_)if(x.list==l&&x.id==id&&x.recording==recording&&!x.lease.Retired())return x.frame;return {};
}
na::j2::PhysicalLookup PhysicalInputBridge::Lookup(void* ctx,uint64_t color,uint64_t depth,ID3D12GraphicsCommandList* l,std::shared_ptr<const na::j2::PhysicalInput>* out) {
    auto* b=static_cast<PhysicalInputBridge*>(ctx);reporting_.reset();if(out)out->reset();
    auto f=l?b->Find(l):current_bridge_==b?current_:nullptr;
    if(!f||!f->Matches(color,depth))return na::j2::PhysicalLookup::None;
    const auto result=f->Input(out);if(result!=na::j2::PhysicalLookup::None)reporting_=f;return result;
}
void PhysicalInputBridge::Report(void*,uint64_t generation,na::j2::PhysicalOutcome result,const char*) {
    auto f=std::move(reporting_);if(f&&f->Generation()==generation)f->Outcome(result);
}
na::j2::PhysicalInputProvider PhysicalInputBridge::Callbacks(){return {&Lookup,&Report,this};}
PhysicalInputBridge::SubmissionScope::SubmissionScope(PhysicalInputBridge& b,ID3D12GraphicsCommandList* l)
    :prior_bridge_(current_bridge_),prior_(std::move(current_)){current_bridge_=&b;current_=b.Find(l);}
PhysicalInputBridge::SubmissionScope::~SubmissionScope(){current_bridge_=prior_bridge_;current_=std::move(prior_);}
} // namespace na::scale
