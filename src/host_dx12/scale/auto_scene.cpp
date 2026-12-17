#include "auto_scene.hpp"
#include "native_bindings.hpp"
#include "scoped_transfers.hpp"
#include "scene_frame.hpp"
#include "world_probe.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/diag/world_verdict.hpp"
#include "host_dx12/observe/producers.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/scale/settings_read_hook.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <cmath>
#include <tuple>
#include <deque>
#include <unordered_set>
#include <chrono>

namespace na::scale {
namespace {
using Microsoft::WRL::ComPtr;
using na::observe::NativeOperation;
using na::observe::TextureCall;
using na::observe::TextureKind;
using Clock=std::chrono::steady_clock;
struct Costs{std::atomic<uint64_t> wait_ns{0},hold_ns{0},max_hold_ns{0},worker_ns{0};};
class ControlLock{
    Costs& cost_;Clock::time_point start_=Clock::now();std::unique_lock<std::shared_mutex> lock_;Clock::time_point acquired_;
public:
    ControlLock(std::shared_mutex& mutex,Costs& cost):cost_(cost),lock_(mutex),acquired_(Clock::now()){
        cost_.wait_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(acquired_-start_).count(),std::memory_order_relaxed);}
    ~ControlLock(){const uint64_t ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-acquired_).count();
        cost_.hold_ns.fetch_add(ns,std::memory_order_relaxed);auto old=cost_.max_hold_ns.load(std::memory_order_relaxed);
        while(old<ns&&!cost_.max_hold_ns.compare_exchange_weak(old,ns,std::memory_order_relaxed)){} }
};
struct WorkerCost{Costs& cost;Clock::time_point start=Clock::now();~WorkerCost(){cost.worker_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count(),std::memory_order_relaxed);}};

uint64_t signature(const NativeOperation& op,const std::vector<uint64_t>& members){
    na::observe::OperationKey key;using K=na::observe::OperationKey;
    K::add(key.state,op.pipeline_id);K::add(key.state,op.compute);const auto root=reinterpret_cast<uintptr_t>(op.root.Get());K::add(key.state,root);
    bool rebase=false;const auto member=[&](uint64_t id){return std::binary_search(members.begin(),members.end(),id);};
    for(const auto& d:op.descriptors){key.descriptor(d.view,d.used);rebase|=d.used&&(member(d.view.resource)||member(d.view.counter));}
    for(const auto& c:op.constants){for(const auto& f:c.dimensions)key.constant(c.param,c.descriptor,c.resource_id,c.offset,f);rebase|=c.descriptor!=UINT_MAX;}
    for(const auto& d:op.colors){K::add(key.state,d.view.resource);K::add(key.state,d.view.rtv);}
    if(!op.compute){K::add(key.state,op.depth.view.resource);K::add(key.state,op.depth.view.dsv);}
    for(const auto& v:op.viewports)K::add(key.state,v);for(const auto& s:op.scissors)K::add(key.state,s);
    return key.finish(rebase);
}
uint64_t preparation_evidence(const NativeOperation& op){
    uint64_t h=1469598103934665603ull;using K=na::observe::OperationKey;
    for(const auto& c:op.constants){uint32_t state=0;const bool known=na::observe::KnownSubStateNow(c.resource_id,0,&state);K::add(h,known);K::add(h,state);
        for(const auto& f:c.dimensions){uint32_t value=0;const auto read=na::observe::ReadBuffer(c.resource_id,c.offset+f.offset,&value,4);K::add(h,read);K::add(h,value);}}
    return h;
}
struct TransferKey {
    TextureKind kind{};uint64_t source=0,destination=0;DXGI_FORMAT format{};
    bool operator<(const TransferKey& b)const{return std::tie(kind,source,destination,format)<std::tie(b.kind,b.source,b.destination,b.format);}
};
TransferKey transfer_key(const TextureCall& c){return {c.kind,c.source?na::observe::IdOf(c.source):0,
    c.destination?na::observe::IdOf(c.destination):c.target_id,c.format};}
struct MemberSeed {uint64_t id=0;ComPtr<ID3D12Resource> resource;Role role{};};
struct Built {
    std::shared_ptr<ShaderDescriptorArena> descriptors=std::make_shared<ShaderDescriptorArena>();
    std::shared_ptr<ShaderDescriptorArena> rtv_descriptors=std::make_shared<ShaderDescriptorArena>(D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1024);
    std::shared_ptr<ShaderDescriptorArena> dsv_descriptors=std::make_shared<ShaderDescriptorArena>(D3D12_DESCRIPTOR_HEAP_TYPE_DSV,1024);
    std::shared_ptr<const SceneGroup> group;
    std::shared_ptr<SceneFrame> prototype;
    std::shared_ptr<WorldProbe> probe;
    std::unordered_map<uint64_t,std::shared_ptr<const PreparedBindings>> bindings;
    std::map<TransferKey,std::shared_ptr<const PreparedTransfer>> transfers;
    std::unordered_map<uint64_t,std::string> failed;
    std::unordered_map<uint64_t,uint64_t> failed_evidence;
    std::vector<uint64_t> failed_keys;
    std::unordered_map<uint64_t,std::shared_ptr<std::atomic<uint64_t>>> last_seen;
    std::map<TransferKey,std::string> failed_transfers;
    ComPtr<ID3D12CommandAllocator> constant_allocator;
    ComPtr<ID3D12GraphicsCommandList> constant_prologue;
    std::vector<std::shared_ptr<const GpuConstants>> submission_constants;
    bool ready=false;
    uint64_t model=0,group_revision=0;int mode=0;bool optimal=false,optimal_available=false;
};
bool prepare_constants(ID3D12Device* device,Built& built,std::string& error){
    std::unordered_set<const GpuConstants*> seen;
    for(const auto& binding:built.bindings)for(const auto& use:binding.second->Constants())
        if(use.buffer->SubmissionCopy()&&seen.insert(use.buffer.get()).second)built.submission_constants.push_back(use.buffer);
    if(built.submission_constants.empty())return true;
    if(!na::observe::HostExecuteAvailable()){error="Waiting for the scene queue's original submission path.";return false;}
    if(FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&built.constant_allocator)))||
        FAILED(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,built.constant_allocator.Get(),nullptr,IID_PPV_ARGS(&built.constant_prologue)))){
        error="Could not prepare the scene's constant-copy commands.";return false;}
    std::vector<D3D12_RESOURCE_BARRIER> barriers;barriers.reserve(built.submission_constants.size());
    for(const auto& buffer:built.submission_constants)barriers.push_back(buffer->Transition(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,D3D12_RESOURCE_STATE_COPY_DEST));
    built.constant_prologue->ResourceBarrier(UINT(barriers.size()),barriers.data());
    for(const auto& buffer:built.submission_constants)buffer->CopyPrepared(built.constant_prologue.Get());
    for(auto& barrier:barriers)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
    built.constant_prologue->ResourceBarrier(UINT(barriers.size()),barriers.data());
    if(FAILED(built.constant_prologue->Close())){error="Could not close the scene's constant-copy commands.";return false;}return true;
}
struct Run {
    std::shared_ptr<Built> built;std::shared_ptr<SceneFrame> frame;
    uint64_t epoch=0,color=0,depth=0;std::atomic<bool> aborted{false},seeded{false},sealed{false},submitted{false};
    std::atomic<uint64_t> redirected{0};
    const char* abort_why = nullptr; // why the scene work went back to full size (world/all-or-nothing names it)
    bool private_comparison = false;
    uint64_t private_presentation_target = 0; // last submitted whole copy, under Automatic's lock
    std::atomic<na::j2::PhysicalOutcome> outcome{na::j2::PhysicalOutcome::Unavailable};
};
struct Bound {std::shared_ptr<Run> run;na::nr::native::RecordingLease lease;
    std::vector<FrameMemberState> checkpoint_states;
    std::unordered_set<const GpuConstants*> constants;std::vector<const GpuConstants*> constant_tail;
    struct PrivateState{ID3D12Resource* resource=nullptr;D3D12_RESOURCE_STATES state=D3D12_RESOURCE_STATE_COMMON;};
    // A flat list (a scene has a few dozen members at most): a map made a heap node per member on the
    // game's drawing thread for every recording.
    struct PrivateEntry{std::pair<uint64_t,UINT> first;PrivateState second;};
    std::vector<PrivateEntry> private_states;
    PrivateState& private_state(uint64_t member,UINT sub){
        for(auto& e:private_states)if(e.first.first==member&&e.first.second==sub)return e.second;
        private_states.push_back({{member,sub},{}});return private_states.back().second;}
    bool batch_open=false;
    const PreparedBindings* targets_plan=nullptr,*viewports_plan=nullptr,*scissors_plan=nullptr;
    uint64_t target_serial=0,viewport_serial=0,scissor_serial=0,restore_serial=0;
    ID3D12RootSignature* roots[2]{};uint64_t root_serial[2]{},root_restore_serial[2]{},restore_cbvs[2]{},cbv_serial[2][64]{},cbv_address[2][64]{};
    bool restore_targets=false,restore_viewports=false,restore_scissors=false;
};
class Automatic;
struct Acquisition{Automatic* owner=nullptr;ID3D12GraphicsCommandList* list=nullptr;Bound* bound=nullptr;uint64_t list_id=0,recording=0;};
thread_local Acquisition acquisition;
struct Submission {std::shared_ptr<Run> run;ComPtr<ID3D12CommandQueue> queue;std::vector<ID3D12CommandList*> lists;
    struct Part{ID3D12CommandList* list;std::shared_ptr<Run> run;};std::vector<Part> parts;
};
thread_local std::shared_ptr<Submission> submission,reporting;
struct SelectionContext {
    uint64_t color=0,depth=0,model=0;
    std::map<uint64_t,MemberSeed> members;
    std::vector<uint64_t> key_members;
    std::map<uint64_t,std::pair<uint64_t,ComPtr<ID3D12Resource>>> copied_from;
    std::unordered_map<uint64_t,std::shared_ptr<const NativeOperation>> observed;
    std::unordered_map<uint64_t,std::shared_ptr<std::atomic<uint64_t>>> last_seen;
    size_t failure_probe=0;
    std::deque<uint64_t> expiry_queue;
    std::deque<uint64_t> pending;
    std::unordered_set<uint64_t> queued;
    std::unordered_set<uint64_t> native_ops;
    uint64_t group_revision=1,worker_revision=0,failed_group_revision=0,last_novel_epoch=0;
    int worker_mode=-1,failed_group_mode=-1;
    bool worker_optimal=false,failed_group_optimal=false;
    std::map<TransferKey,TransferSpec> observed_transfers;
    std::shared_ptr<Built> built,prepared;std::shared_ptr<Run> current;
    std::map<uint64_t,uint64_t> list_queues;
    ComPtr<ID3D12CommandQueue> execution_queue;
    bool unsupported=false;
};
class Automatic final:public SelectionContext,public BindingProvider,public na::observe::TextureOperationHook,public std::enable_shared_from_this<Automatic>{
public:
    std::shared_mutex mutex;bool enabled=false;uint64_t epoch=1,next_generation=1;
    Costs cost;
    std::atomic<uint64_t> operations{0},redirected{0},fast_hits{0},snapshots{0},redirected_frames{0},constant_copies{0},constant_reuses{0};
    std::atomic<uint32_t> open_batches{0};
    std::atomic<bool> current_recording{false};
    std::atomic<bool> work_pending{false};
    std::deque<SelectionContext> selections,retired_selections;
    uint64_t candidate_color=0,candidate_depth=0,candidate_since=0;
    std::map<std::pair<uint64_t,uint64_t>,Bound> bound;
    // A complete colour+depth reset in a NEW recording is actual evidence of
    // another scene, even when its CPU recording precedes the previous Present.
    // Store only whole-view clear values, never borrowed rectangles/resources.
    struct Start {uint64_t recording=0;TextureCall color{},depth{};bool have_color=false,have_depth=false;};
    std::map<uint64_t,Start> starts;
    std::deque<Bound> retired_recordings;
    std::deque<std::shared_ptr<Run>> retired_runs;
    std::deque<std::shared_ptr<Built>> retired_profiles;
    // Probe commands have their own fence, independent of scene recording leases.
    std::map<ID3D12Device*,std::shared_ptr<WorldProbe>> probes;
    AutomaticSceneStats stats;
    bool manage_levels=false;
    uint32_t level=0, unsampled=0;
    uint64_t sample_frame=0, next_log=0, unavailable_until=0, checked_model=0, checked_scope=0;
    std::shared_ptr<Run> sample_candidate;
    std::atomic<bool> redirect_next{false}, private_next{false};
    std::atomic<uint32_t> next_level{0};
    std::atomic<uint32_t> delivered_level{0};
    referee::WorldCheck check;
    const void* unqualified_chain=nullptr;
    uint64_t unqualified_ordinal=0;
    bool unqualified_picture=false;
    referee::WorldRehearsal rehearsal;
    referee::WorldLevels levels; // what each level learned about waiting, kept while another is asked for
    // What this run decided per level, and the one timing trial (world/all-or-nothing, world/speed-trial).
    referee::WorldVerdicts verdicts;
    std::atomic<uint32_t> folded_levels{0}; // a bit per level decided Fold: read by mode() on the recording threads
    bool planned_live=false;  // the coming frame belongs to the live route (drawn small, or a Fold block of the timing trial)
    uint64_t presents=0,last_relook=0,relook_due=0; // frames counted here; the frame of the last look started for a new reader while live
    bool new_reader=false;    // an operation that reads a full-size picture of the scene was met for the first time
    uint32_t decided_told=0;  // the level whose Fold verdict the log and menu were last told
    uint32_t ledger_told=~0u; // what the Referee's ledger was last told (small, looking)
    Clock::time_point last_present{};
    int mode() const {
        if (!manage_levels) return static_cast<int>(settings::Get().j2_scale_mode.load());
        // TEMPORARY (was world_small_offered, and no method check): comparison control, remove before merge (Cort 2026-12-16)
        auto requested = settings::WorldSmallOffered() ? settings::Get().j2_fold_mode.load(std::memory_order_relaxed) : 0u;
        // A level decided Fold for this run prepares no reduced scene (world/all-or-nothing), unless the world drawn
        // small is picked by hand in the menu (TEMPORARY, as above).
        if (requested && requested < 32 && (folded_levels.load(std::memory_order_relaxed) >> requested & 1u) && !referee::WorldMethodDrawnSmall()) requested = 0;
        return requested == 2 ? 3 : requested == 3 ? 2 : requested == 1 ? 1 : 0;
    }
    void note(const char* text){std::snprintf(stats.reason,sizeof stats.reason,"%s",text);}
    void acquired(ID3D12GraphicsCommandList* list,Bound& binding,uint64_t id,uint64_t recording){acquisition={this,list,&binding,id,recording};}
    void acquired(ID3D12GraphicsCommandList* list){const auto id=na::observe::IdOf(list),recording=na::observe::ListRecording(list);
        const auto found=bound.find({id,recording});if(found!=bound.end())acquired(list,found->second,id,recording);}
    bool RecordingOwnsPlans()const noexcept override{return true;}
    bool KeepNativeBindings()const noexcept override{return true;}
    bool PrivateComparison(const na::observe::ShaderScope& scope) const noexcept override {
        const auto run = std::static_pointer_cast<Run>(scope.context);
        return run && run->private_comparison;
    }
    Changes BindingChanges(const std::shared_ptr<const PreparedBindings>& plan,const na::observe::ShaderState& native,const na::observe::ShaderScope& scope)noexcept override{
        Changes changes;changes.cbvs=0;if(!scope.opaque)return changes;auto& recording=*static_cast<Bound*>(scope.opaque);const auto& spec=plan->Spec();const unsigned c=spec.compute?1:0;
        const bool host_changed=recording.restore_serial!=native.restore_serial;
        const bool root_changed=recording.roots[c]!=native.root||recording.root_serial[c]!=native.root_serial||recording.root_restore_serial[c]!=native.restore_serial;
        if(recording.roots[c]!=native.root)recording.restore_cbvs[c]=0;
        recording.roots[c]=native.root;recording.root_serial[c]=native.root_serial;recording.root_restore_serial[c]=native.restore_serial;
        for(const auto& root:spec.root_cbvs){const auto address=spec.constants[root.constant].buffer->Address();const auto bit=uint64_t(1)<<root.param;
            if(root_changed||recording.cbv_serial[c][root.param]!=native.cbv_serial[root.param]||recording.cbv_address[c][root.param]!=address)changes.cbvs|=bit;
            recording.restore_cbvs[c]|=bit;recording.cbv_serial[c][root.param]=native.cbv_serial[root.param];recording.cbv_address[c][root.param]=address;}
        const auto targets_equal=[&]{const auto* old=recording.targets_plan;if(!old)return false;const auto& prior=old->Spec();
            if(prior.colors.size()!=spec.colors.size()||prior.depth.member!=spec.depth.member||std::memcmp(&prior.depth.view,&spec.depth.view,sizeof spec.depth.view))return false;
            for(size_t i=0;i<spec.colors.size();++i)if(prior.colors[i].member!=spec.colors[i].member||std::memcmp(&prior.colors[i].view,&spec.colors[i].view,sizeof spec.colors[i].view))return false;return true;};
        const auto same=[](const auto& a,const auto& b){return a.size()==b.size()&&(a.empty()||!std::memcmp(a.data(),b.data(),a.size()*sizeof(a[0])));};
        if(!spec.compute){changes.targets=host_changed||recording.target_serial!=native.target_serial||!targets_equal();
            changes.viewports=host_changed||recording.viewport_serial!=native.viewport_serial||!recording.viewports_plan||!same(recording.viewports_plan->Viewports(),plan->Viewports());
            changes.scissors=host_changed||recording.scissor_serial!=native.scissor_serial||!recording.scissors_plan||!same(recording.scissors_plan->Scissors(),plan->Scissors());
            recording.targets_plan=recording.viewports_plan=recording.scissors_plan=plan.get();recording.target_serial=native.target_serial;recording.viewport_serial=native.viewport_serial;recording.scissor_serial=native.scissor_serial;
            recording.restore_targets|=!spec.colors.empty()||spec.depth.member!=0;recording.restore_viewports|=!plan->Viewports().empty();recording.restore_scissors|=!plan->Scissors().empty();}
        if(!spec.compute)recording.restore_serial=native.restore_serial;return changes;
    }
    void restore_bindings(ID3D12GraphicsCommandList* list,Bound& recording){
        bool targets=recording.restore_targets,viewports=recording.restore_viewports,scissors=recording.restore_scissors;
        for(unsigned c=0;c<2;++c){const auto mask=recording.restore_cbvs[c];
            if(mask||targets||viewports||scissors){na::observe::RestoreBindingState(list,c!=0,false,mask,targets,viewports,scissors,recording.roots[c]);targets=viewports=scissors=false;}
            recording.restore_cbvs[c]=0;}
        recording.restore_targets=recording.restore_viewports=recording.restore_scissors=false;
        recording.targets_plan=recording.viewports_plan=recording.scissors_plan=nullptr;
    }
    void OperationScope(ID3D12GraphicsCommandList* list,na::observe::ShaderScope& scope)noexcept override{
        if(acquisition.owner!=this||acquisition.list!=list||!acquisition.bound)return;
        scope.context=acquisition.bound->run;scope.opaque=acquisition.bound;scope.list_id=acquisition.list_id;scope.recording=acquisition.recording;
    }
    bool RecordConstants(ID3D12GraphicsCommandList* list,const std::vector<ConstantUse>& constants,const na::observe::ShaderScope& scope)noexcept override{
        if(!scope.opaque)return false;
        auto& recording=*static_cast<Bound*>(scope.opaque);
        for(const auto& use:constants){const auto* buffer=use.buffer.get();
            if(buffer->SubmissionCopy()){++constant_reuses;continue;}
            if(buffer->ReusableWithinRecording()){
                if(recording.constants.count(buffer)){++constant_reuses;continue;}
                if(!buffer->RecordBefore(list,use.source_state))return false;
                recording.constants.insert(buffer);recording.constant_tail.push_back(buffer);++constant_copies;
            }else{if(!buffer->RecordBefore(list,use.source_state))return false;++constant_copies;}}
        return true;
    }
    void RestoreConstants(ID3D12GraphicsCommandList* list,const std::vector<ConstantUse>& constants)noexcept override{
        for(auto use=constants.rbegin();use!=constants.rend();++use)if(!use->buffer->ReusableWithinRecording())use->buffer->RecordAfter(list);
    }
    bool RecordResources(ID3D12GraphicsCommandList* list,const std::vector<ResourceUse>& uses,const na::observe::ShaderScope& scope)noexcept override{
        if(!scope.opaque)return false;auto& recording=*static_cast<Bound*>(scope.opaque);
        D3D12_RESOURCE_BARRIER barriers[32]{};UINT count=0;
        const auto add=[&](D3D12_RESOURCE_BARRIER value){barriers[count++]=value;if(count==32){list->ResourceBarrier(count,barriers);count=0;}};
        for(const auto& use:uses){const auto* member=recording.run->built->group->Find(use.member);if(!member)return false;
            const auto format=member->reduced_desc.Format;
            const bool stencil=format==DXGI_FORMAT_R32G8X24_TYPELESS||format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT||format==DXGI_FORMAT_R24G8_TYPELESS||format==DXGI_FORMAT_D24_UNORM_S8_UINT;
            const UINT first=use.subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES?0:use.subresource;
            const UINT end=use.subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES?(stencil?2u:1u):first+1;
            bool unordered=false;
            for(UINT sub=first;sub<end;++sub){auto& state=recording.private_state(use.member,sub);state.resource=member->reduced.Get();
                if(state.state!=use.state){D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition={state.resource,sub,state.state,use.state};add(barrier);state.state=use.state;}
                else unordered|=(use.state&D3D12_RESOURCE_STATE_UNORDERED_ACCESS)!=0;
            }
            if(unordered){D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;barrier.UAV.pResource=member->reduced.Get();add(barrier);}
        }
        if(count)list->ResourceBarrier(count,barriers);
        if(!recording.batch_open){recording.batch_open=true;++open_batches;}return true;
    }
    void flush_resources(ID3D12GraphicsCommandList* list,Bound& recording){
        const na::observe::HostWorkScope host;restore_bindings(list,recording);if(!recording.batch_open)return;
        D3D12_RESOURCE_BARRIER barriers[32]{};UINT count=0;
        for(auto& entry:recording.private_states){auto& state=entry.second;if(state.state==D3D12_RESOURCE_STATE_COMMON)continue;
            auto& barrier=barriers[count++];barrier={};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition={state.resource,entry.first.second,state.state,D3D12_RESOURCE_STATE_COMMON};state.state=D3D12_RESOURCE_STATE_COMMON;
            if(count==32){list->ResourceBarrier(count,barriers);count=0;}}
        if(count)list->ResourceBarrier(count,barriers);recording.batch_open=false;--open_batches;
    }
    void requested_native(ID3D12GraphicsCommandList* list,bool force=false){
        if(!force&&!current_recording.load())return;ControlLock lock(mutex,cost);
        const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});
        if(found!=bound.end()){checkpoint(list,found->second.run);
            if(!found->second.run->aborted)found->second.run->abort_why="an operation outside the prepared scene needed the full-size pictures";
            found->second.run->aborted=true;}
    }
    bool selected(uint64_t c,uint64_t d){return c&&d&&color==c&&depth==d;}
    bool select(uint64_t c,uint64_t d){
        if(selected(c,d)){candidate_color=candidate_depth=candidate_since=0;return true;}
        if(candidate_color!=c||candidate_depth!=d){candidate_color=c;candidate_depth=d;candidate_since=epoch;return false;}
        if(epoch-candidate_since<2)return false;
        SelectionContext previous=std::move(static_cast<SelectionContext&>(*this));
        const auto cached=std::find_if(selections.begin(),selections.end(),[&](const auto& s){return s.color==c&&s.depth==d;});
        if(cached!=selections.end()){static_cast<SelectionContext&>(*this)=std::move(*cached);selections.erase(cached);}
        else{static_cast<SelectionContext&>(*this)=SelectionContext{};color=c;depth=d;}
        if(current)retired_runs.push_back(std::move(current));if(previous.color&&previous.depth)selections.push_back(std::move(previous));
        // Current + one archived scene. Release discarded COM references on
        // the control worker, never while a recording thread holds this lock.
        while(selections.size()>1){retired_selections.push_back(std::move(selections.front()));selections.pop_front();}
        candidate_color=candidate_depth=candidate_since=0;
        const auto latest=prepared?prepared:built;
        work_pending.store(!latest||latest->model!=model||latest->group_revision!=group_revision||!pending.empty()||
            latest->mode!=mode());
        if(latest&&latest->group){stats.generation=latest->group->Generation();stats.render_w=latest->group->Render().width;stats.render_h=latest->group->Render().height;
            stats.out_w=latest->group->Output().width;stats.out_h=latest->group->Output().height;stats.members=UINT(members.size());stats.plans=UINT(latest->bindings.size());
            stats.failed_plans=latest->failed.size()+latest->failed_transfers.size();note("Using the scene's previously prepared rendering path.");}
        else note("Identifying the scene's rendering operations.");
        return true;
    }
    bool member(uint64_t id,ID3D12Resource* resource,Role role){
        if(!id||!resource||members.count(id))return false;
        const auto d=resource->GetDesc();if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||d.MipLevels!=1||d.DepthOrArraySize!=1||d.SampleDesc.Count!=1)return false;
        MemberSeed value;value.id=id;value.resource=resource;value.role=role;members.emplace(id,std::move(value));key_members.insert(std::lower_bound(key_members.begin(),key_members.end(),id),id);++model;++group_revision;work_pending.store(true);return true;
    }
    void dependency(uint64_t id){
        std::vector<uint64_t> chain;
        while(!members.count(id)&&chain.size()<32){
            if(std::find(chain.begin(),chain.end(),id)!=chain.end())return;
            const auto copy=copied_from.find(id);if(copy==copied_from.end())return;chain.push_back(id);id=copy->second.first;
        }
        if(!members.count(id))return;const auto role=members.at(id).role==Role::Depth?Role::Depth:Role::Intermediate;
        for(auto it=chain.rbegin();it!=chain.rend();++it)member(*it,copied_from.at(*it).second.Get(),role);
    }
    bool bind(ID3D12GraphicsCommandList* list,const std::shared_ptr<Run>& run){
        const auto key=std::make_pair(na::observe::IdOf(list),na::observe::ListRecording(list));if(!key.first||!key.second)return false;
        auto found=bound.find(key);if(found!=bound.end())return found->second.run==run;
        for(auto i=bound.begin();i!=bound.end();)if(i->second.lease.Retired()){
            retired_recordings.push_back(std::move(i->second));i=bound.erase(i);
        }else++i;
        if(bound.size()>=1024)return false;
        auto lease=na::nr::native::RetainRecording(list,run);if(!lease)return false;
        Bound recording{run,std::move(lease)};recording.checkpoint_states.reserve(run->built->group->Members().size()*2);
        bound.emplace(key,std::move(recording));return true;
    }
    std::shared_ptr<Run> run_for(ID3D12GraphicsCommandList* list){
        const auto key=std::make_pair(na::observe::IdOf(list),na::observe::ListRecording(list));
        const auto found=bound.find(key);if(found!=bound.end())return found->second.run->sealed?std::shared_ptr<Run>{}:found->second.run;
        if(current&&current->epoch==epoch&&current->sealed)return {};
        if((manage_levels&&!redirect_next.load())||unsupported||work_pending.load()||!built||!built->ready||built->model!=model||epoch-last_novel_epoch<3||!built->failed.empty()||!built->failed_transfers.empty()||built->bindings.empty()||!na::j2::Enabled()||na::j2::Paused())return {};
        const auto q=list_queues.find(key.first);
        if(!execution_queue||q==list_queues.end()||q->second!=na::observe::IdOf(execution_queue.Get()))return {};
        if(!current||current->epoch!=epoch){
            if(built->mode!=mode())return {};
            current=std::make_shared<Run>();current->built=built;current->frame=built->prototype->NewFrame();current->epoch=epoch;current->color=color;current->depth=depth;++stats.frames;
            current->private_comparison = manage_levels && private_next.load(std::memory_order_relaxed);
            current_recording=true;
            char text[192];std::snprintf(text,sizeof text,"Scene rendering at %u x %u; DLSS status is shown below.",built->group->Render().width,built->group->Render().height);note(text);
        }
        if(!bind(list,current))return {};return current;
    }
    std::shared_ptr<Run> sealed_for(ID3D12GraphicsCommandList* list){
        const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});
        const auto run=found!=bound.end()?found->second.run:current;
        return run&&run->sealed?run:nullptr;
    }
    bool begin_after_seal(ID3D12GraphicsCommandList* list,const TextureCall& call){
        const auto id=na::observe::IdOf(list),recording=na::observe::ListRecording(list);
        if(!id||!recording||bound.count({id,recording})||call.rect_count)return false;
        const bool c=call.kind==TextureKind::ClearColor&&call.target_id==color;
        const bool d=call.kind==TextureKind::ClearDepth&&call.target_id==depth&&(call.flags&D3D12_CLEAR_FLAG_DEPTH);
        if(!c&&!d)return false;
        if(!starts.count(id)&&starts.size()>=256)starts.erase(starts.begin());
        auto& start=starts[id];if(start.recording!=recording){start={};start.recording=recording;}
        if(c){start.color=call;start.have_color=true;}else{start.depth=call;start.have_depth=true;}
        if(!start.have_color||!start.have_depth)return false;
        const auto first=c?start.depth:start.color;starts.erase(id);
        if(current)retired_runs.push_back(std::move(current));
        auto run=run_for(list);if(!run)return false;
        const auto transfer=run->built->transfers.find(transfer_key(first));const char* why=nullptr;
        if(transfer==run->built->transfers.end()||!transfer->second->Record(list,first,&why)){
            abort(list,run,why?why:"The next scene's initial clear is not prepared yet.");return false;
        }
        // The original first clear already ran. Mirror its exact values now,
        // before the first scene draw; neither original call is suppressed.
        run->frame->Written(first.target_id,list);run->frame->NativeCurrent(first.target_id,list);
        if(first.kind==TextureKind::ClearDepth&&(first.flags&D3D12_CLEAR_FLAG_STENCIL))run->frame->StencilCleared(first.target_id);
        return true;
    }
    const std::vector<FrameMemberState>& states(ID3D12GraphicsCommandList* list,const std::shared_ptr<Run>& run,bool seed=false){
        const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});
        static const std::vector<FrameMemberState> empty;if(found==bound.end())return empty;
        auto& result=found->second.checkpoint_states;result.clear();
        for(const auto& m:run->built->group->Members()){
            const bool stencil=m.role==Role::Depth&&m.native_desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS;
            const UINT first=seed&&stencil?1:0,count=stencil&&!seed?2:first+1;
            for(UINT sub=first;sub<count;++sub){uint32_t state=0;
                // An absent local barrier is inherited from earlier GPU lists,
                // not from whichever CPU thread updated global evidence last.
                // The frame also has the original typed use of this recording.
                if(na::observe::ListStateSub(list,m.id,sub,&state)==na::observe::StateLookup::Known){
                    FrameMemberState value{m.id,static_cast<D3D12_RESOURCE_STATES>(state)};value.native_planes=1u<<sub;result.push_back(value);}}
        }
        return result;
    }
    bool checkpoint(ID3D12GraphicsCommandList* list,const std::shared_ptr<Run>& run){
        if(!run)return true;
        const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});if(found!=bound.end())flush_resources(list,found->second);
        if (run->private_comparison) return true; // the game has its own current writes
        if(!run->frame->HasPending(list))return true;
        if(!run->frame->Checkpoint(list,states(list,run)))return false;
        ++stats.checkpoints;return true;
    }
    void abort(ID3D12GraphicsCommandList* list,const std::shared_ptr<Run>& run,const char* why){
        if(run&&!run->aborted){checkpoint(list,run);run->aborted=true;run->abort_why=why;}stats.active=false;++stats.misses;note(why);
    }
    std::shared_ptr<const PreparedBindings> Acquire(ID3D12GraphicsCommandList* list,const na::observe::ShaderCall& call)noexcept override{
        acquisition={};
        if (manage_levels && private_next.load(std::memory_order_relaxed)) {
            na::observe::DrawInfo draw;
            if (call.indirect || call.kind == na::observe::ShaderKind::Dispatch ||
                !na::observe::ListDrawState(list, draw) || !draw.restorable ||
                !draw.shader_readonly || draw.query_active || !na::observe::ListHostDrawAllowed(list)) {
                ControlLock lock(mutex,cost);
                const auto bound_run = bound.find({na::observe::IdOf(list), na::observe::ListRecording(list)});
                if (bound_run != bound.end() && bound_run->second.run->private_comparison)
                    abort(list, bound_run->second.run, "A scene operation cannot be repeated without affecting the game.");
                return {};
            }
        }
        if(mode()==0){requested_native(list);return {};}
        uint64_t d=0,c=0;na::observe::GetLiveSelection(&d,&c);if(!c||!d){requested_native(list);return {};}
        const bool compute=call.kind==na::observe::ShaderKind::Dispatch;
        na::observe::NativeOperationKey stamp;bool known=false;
        {
            std::shared_lock<std::shared_mutex> lock(mutex);if(!enabled||!selected(c,d)){lock.unlock();requested_native(list);return {};}
            if(const auto run=sealed_for(list)){
                // The reconstruction boundary ends this source. Later native
                // finishing/UI work is not another scene to learn or redirect.
                // Publish remaining depth/dependencies before forwarding it.
                lock.unlock();ControlLock finish(mutex,cost);
                if(!checkpoint(list,run))abort(list,run,"The reconstructed scene's native dependencies could not be restored.");
                return {};
            }
            known=na::observe::ListNativeOperationKey(list,compute,key_members.data(),key_members.size(),stamp);
            if(!known&&(!stamp.list||(!stamp.recording&&!na::observe::ListRecording(list))))return {}; // no observed executable recording
            if(known){const auto binding=bound.find({stamp.list,stamp.recording});
                if(binding!=bound.end()){const auto& run=binding->second.run;
                    if(run->epoch==epoch&&!run->aborted&&run->seeded){const auto plan=run->built->bindings.find(stamp.key);
                        if(plan!=run->built->bindings.end()){const auto seen=run->built->last_seen.find(stamp.key);if(seen!=run->built->last_seen.end())seen->second->store(epoch,std::memory_order_relaxed);
                            acquired(list,binding->second,stamp.list,stamp.recording);++operations;++fast_hits;return plan->second;}}
                }
                const bool learning=unsupported||work_pending.load()||!built||built->model!=model||epoch-last_novel_epoch<3||
                    !built->failed.empty()||!built->failed_transfers.empty();
                if(observed.count(stamp.key)&&(learning||(binding!=bound.end()&&binding->second.run->aborted))){
                    const auto seen=last_seen.find(stamp.key);if(seen!=last_seen.end())seen->second->store(epoch,std::memory_order_relaxed);++operations;
                    const bool has_run=binding!=bound.end();lock.unlock();if(has_run)requested_native(list,true);return {};}
            }
        }
        if(known){
            ControlLock lock(mutex,cost);if(!selected(c,d))return {};
            auto run=run_for(list);
            if(native_ops.count(stamp.key)){++operations;if(run&&!checkpoint(list,run))abort(list,run,"A native consumer could not restore its current scene.");return {};}
            const auto latest=prepared?prepared:built;
            if(latest&&latest->group_revision==group_revision&&latest->failed.count(stamp.key)){++operations;return {};}
            if(run&&!run->aborted){const auto plan=run->built->bindings.find(stamp.key);
                if(plan!=run->built->bindings.end()){
                    if(!run->seeded){run->frame->UpdateStates(states(list,run,true),true);
                        run->frame->ObserveNativeUses(list,plan->second->Uses());
                        if(!run->frame->SeedHistories(list)){abort(list,run,"The scene's initial contents are not available yet.");return {};}run->seeded=true;}
                    const auto seen=run->built->last_seen.find(stamp.key);if(seen!=run->built->last_seen.end())seen->second->store(epoch,std::memory_order_relaxed);
                    acquired(list);++operations;++fast_hits;return plan->second;
                }
            }
        }
        ++snapshots;
        NativeOperation op;const char* snapshot_reason=nullptr;
        const bool have=na::observe::ListNativeOperation(list,call.kind==na::observe::ShaderKind::Dispatch,op,&snapshot_reason);
        ControlLock lock(mutex,cost);if(!enabled||!selected(c,d))return {};++operations;
        auto run=run_for(list);
        if(!have){++stats.snapshot_failures;const char* why=snapshot_reason?snapshot_reason:"An operation's native bindings are not yet available.";
            if(run)abort(list,run,why);else note(why);return {};}
        bool scene=!op.compute&&op.depth.view.resource==d;
        if(!scene&&!op.compute)for(const auto& rt:op.colors)scene|=rt.view.resource==c||members.count(rt.view.resource)!=0;
        bool reads_depth=false,buffer_outputs=true,has_buffer_output=false;
        for(const auto& v:op.descriptors)if(v.used){reads_depth|=v.view.kind==NA_DESC_SRV&&v.view.resource==d;
            if(v.view.kind==NA_DESC_UAV&&v.resource){const bool buffer=v.resource->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER;buffer_outputs&=buffer;has_buffer_output|=buffer;}}
        scene|=op.compute&&reads_depth&&buffer_outputs&&has_buffer_output;
        if(!scene){bool native_scene_write=false;for(const auto& v:op.descriptors)native_scene_write|=v.used&&v.view.kind==NA_DESC_UAV&&members.count(v.view.resource)!=0;
            // A native writer must keep invalidating reduced provenance on
            // subsequent frames, not become a cached read-only consumer.
            if(known&&!native_scene_write&&native_ops.size()<4096)native_ops.insert(stamp.key);
            if(run&&!checkpoint(list,run))abort(list,run,"A native consumer could not restore its current scene.");
            if(run&&native_scene_write)abort(list,run,"A native compute pass changes the scene; using its complete native picture.");return {};}
        ComPtr<ID3D12Resource> native_color,native_depth;
        if(members.count(c))native_color=members.at(c).resource;else native_color.Attach(na::observe::AcquireResource(c));
        if(members.count(d))native_depth=members.at(d).resource;else native_depth.Attach(na::observe::AcquireResource(d));
        if(!native_color||!native_depth)return {};
        const auto native_size=native_color->GetDesc();member(c,native_color.Get(),Role::Color);member(d,native_depth.Get(),Role::Depth);
        // A copied full-size picture is a scene dependency only when scene
        // work actually binds it. Presentation copies are native consumers.
        for(const auto& view:op.descriptors)if(view.used&&view.view.kind==NA_DESC_SRV)dependency(view.view.resource);
        for(const auto& rt:op.colors)if(rt.resource){const auto size=rt.resource->GetDesc();
            if(size.Width==native_size.Width&&size.Height==native_size.Height)member(rt.view.resource,rt.resource.Get(),rt.view.resource==c?Role::Color:Role::Intermediate);}
        const uint64_t key=signature(op,key_members);
        const auto seen=last_seen.find(key);if(seen!=last_seen.end())seen->second->store(epoch,std::memory_order_relaxed);
        else last_seen.emplace(key,std::make_shared<std::atomic<uint64_t>>(epoch));
        if(!observed.count(key)&&observed.size()<16384){
            // world/all-or-nothing: a new operation that reads a full-size picture of the scene could come out
            // wrong drawn small; while the route is live judging it would put comparison frames on screen.
            for(const auto& v:op.descriptors)new_reader|=v.used&&v.view.kind==NA_DESC_SRV&&members.count(v.view.resource)!=0;
            observed.emplace(key,std::make_shared<const NativeOperation>(std::move(op)));expiry_queue.push_back(key);++model;
            pending.push_back(key);queued.insert(key);work_pending.store(true);last_novel_epoch=epoch;}
        if(!run||run->aborted)return {};
        const auto learned=observed.find(key);if(learned==observed.end()){abort(list,run,"The bounded scene plan cache is full.");return {};}
        for(const auto& descriptor:learned->second->descriptors)if(descriptor.used&&members.count(descriptor.view.resource)&&!run->built->group->Find(descriptor.view.resource)){
            abort(list,run,"Preparing a newly observed scene dependency.");return {};
        }
        const auto plan=run->built->bindings.find(key);
        if(plan==run->built->bindings.end()){++stats.unknown_operations;abort(list,run,"Preparing a newly observed scene operation.");return {};}
        if(!run->seeded){run->frame->UpdateStates(states(list,run,true),true);
            run->frame->ObserveNativeUses(list,plan->second->Uses());
            if(!run->frame->SeedHistories(list)){abort(list,run,"The scene's initial contents are not available yet.");return {};}run->seeded=true;}
        acquired(list);return plan->second;
    }
    void Refused(ID3D12GraphicsCommandList* list,const na::observe::ShaderCall&,const char* why)noexcept override{
        ControlLock lock(mutex,cost);const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});
        ++stats.binding_failures;unsupported=true;
        abort(list,found==bound.end()?nullptr:found->second.run,why);
    }
    void AppliedScope(ID3D12GraphicsCommandList*,const na::observe::ShaderCall&,const std::shared_ptr<const PreparedBindings>& plan,const na::observe::ShaderScope& scope)noexcept override{
        const auto run=std::static_pointer_cast<Run>(scope.context);
        if(!run)return; // an already-recorded draw must be marked even if another list just aborted
        run->frame->Applied(scope.list_id,scope.recording,plan->Uses());++redirected;++run->redirected;
    }
    void Closing(ID3D12GraphicsCommandList* list)noexcept override{
        ControlLock lock(mutex,cost);const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});
        if(found!=bound.end())flush_resources(list,found->second);
        if(found!=bound.end()){for(const auto* buffer:found->second.constant_tail)buffer->RecordAfter(list);found->second.constant_tail.clear();found->second.constants.clear();}
        if(found!=bound.end()&&!checkpoint(list,found->second.run))abort(list,found->second.run,"A scene list could not publish its full-size dependencies.");
    }
    void NativeBoundary(ID3D12GraphicsCommandList* list)noexcept override{
        ControlLock lock(mutex,cost);const auto found=bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});
        if(found!=bound.end()&&found->second.run->sealed){
            if(!checkpoint(list,found->second.run))abort(list,found->second.run,"The reconstructed scene's native dependencies could not be restored.");return;}
        if(found!=bound.end()){unsupported=true;++stats.native_boundaries;abort(list,found->second.run,"The scene uses an indirect, bundle or render-pass operation; using its current native picture.");}
    }
    na::observe::ShaderScope Before(ID3D12GraphicsCommandList* list,const TextureCall& call)noexcept override{
        if(mode()==0)return {};
        uint64_t d=0,c=0;na::observe::GetLiveSelection(&d,&c);
        const auto key=transfer_key(call);na::observe::OperationDescriptor descriptor;
        if(call.target.ptr)na::observe::NativeDescriptor(call.target,descriptor);
        ControlLock lock(mutex,cost);if(!enabled||!selected(c,d))return {};
        if(const auto run=sealed_for(list)){
            if(!begin_after_seal(list,call)){
                if(!checkpoint(list,run))abort(list,run,"The reconstructed scene's native transfer input could not be restored.");
                return {};
            }
        }
        if((call.kind==TextureKind::Copy||call.kind==TextureKind::CopyRegion||call.kind==TextureKind::Resolve)&&(members.count(key.source)||copied_from.count(key.source))&&call.destination){
            const auto a=call.source->GetDesc(),b=call.destination->GetDesc();
            if(a.Width==b.Width&&a.Height==b.Height&&(copied_from.size()<256||copied_from.count(key.destination)))copied_from[key.destination]={key.source,call.destination};
        }
        if(members.count(key.destination)&&(key.source==0||members.count(key.source))&&!observed_transfers.count(key)){
            TransferSpec value;value.kind=key.kind;value.source=key.source;value.destination=key.destination;value.resolve_format=key.format;
            value.color=descriptor.view.rtv;value.depth=descriptor.view.dsv;
            if(!descriptor.view.explicit_view&&descriptor.resource){value.color.Format=value.depth.Format=descriptor.resource->GetDesc().Format;
                value.color.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2D;value.depth.ViewDimension=D3D12_DSV_DIMENSION_TEXTURE2D;}
            observed_transfers.emplace(key,value);++model;work_pending.store(true);last_novel_epoch=epoch;
        }

        auto run=run_for(list);if(!run||run->aborted)return {};
        if(!run->built->group->Find(key.destination)&&!run->built->group->Find(key.source))return {};
        // Publish pending scene writes before the native copy reads them. The
        // native operation still runs, keeping full-size clear/copy semantics.
        if(!checkpoint(list,run)&&run->seeded){abort(list,run,"A scene transfer could not publish its input.");return {};}
        const auto transfer=run->built->transfers.find(key);
        if(transfer==run->built->transfers.end()){
            if(run->built->group->Find(key.destination))abort(list,run,"Preparing a newly observed scene transfer.");return {};
        }
        const char* why=nullptr;
        if(!transfer->second->Record(list,call,&why)){++stats.transfer_failures;unsupported=true;abort(list,run,why?why:"The scene transfer changed.");return {};}
        if(call.kind==TextureKind::ClearDepth&&(call.flags&D3D12_CLEAR_FLAG_STENCIL))run->frame->StencilCleared(key.destination);
        return {na::observe::ShaderAction::Forward,run};
    }
    void After(ID3D12GraphicsCommandList* list,const TextureCall& call,na::observe::ShaderScope& scope)noexcept override{
        const auto run=std::static_pointer_cast<Run>(scope.state);if(!run)return;
        ControlLock lock(mutex,cost);const auto key=transfer_key(call);
        run->frame->Written(key.destination,list);run->frame->NativeCurrent(key.destination,list);
    }
};
std::shared_ptr<Automatic>& automatic(){static auto* value=new std::shared_ptr<Automatic>();return *value;}
void submit_constants(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists){
    const auto current=submission;if(!current||current->queue.Get()!=queue)return;
    std::vector<const Built*> done;done.reserve(current->parts.size());const na::observe::HostWorkScope host;
    for(const auto& part:current->parts){bool included=false;for(UINT i=0;i<count;++i)included|=lists[i]==part.list;
        const auto& built=part.run->built;if(!included||!built->constant_prologue||std::find(done.begin(),done.end(),built.get())!=done.end())continue;
        done.push_back(built.get());ID3D12CommandList* prologue=built->constant_prologue.Get();
        // Run's existing game-recording lease owns Built and these commands
        // through every submitted occurrence. J1's late upload writes precede
        // this actual-forward boundary; the copies execute on the same queue.
        na::observe::ExecuteHostCommands(queue,1,&prologue);if(auto owner=automatic())owner->constant_copies.fetch_add(built->submission_constants.size());
    }
}
na::j2::PhysicalLookup lookup(void*,uint64_t color,uint64_t depth,ID3D12GraphicsCommandList* list,std::shared_ptr<const na::j2::PhysicalInput>* out){
    auto a=automatic();if(!a||!out)return na::j2::PhysicalLookup::None;out->reset();std::shared_ptr<Run> run;
    {ControlLock lock(a->mutex,a->cost);
        if(list){const auto found=a->bound.find({na::observe::IdOf(list),na::observe::ListRecording(list)});if(found!=a->bound.end()){
            a->flush_resources(list,found->second);run=found->second.run;}}
        else if(submission)run=submission->run;
        if(!run||run->aborted||run->private_comparison||run->color!=color||run->depth!=depth)return na::j2::PhysicalLookup::None;
        if(run->sealed)return na::j2::PhysicalLookup::Unavailable; // one source owner, no second evaluation
        if(submission)reporting=submission;else{reporting=std::make_shared<Submission>();reporting->run=run;}
    }
    if(list){std::vector<FrameMemberState> current;
        for(const auto& member:run->built->group->Members()){
            uint32_t state=0;const auto evidence=na::observe::ListStateSub(list,member.id,0,&state);
            if(evidence==na::observe::StateLookup::Known||(evidence==na::observe::StateLookup::Absent&&na::observe::KnownSubStateInCurrentSubmission(member.id,0,&state)))
                current.push_back({member.id,static_cast<D3D12_RESOURCE_STATES>(state)});
        }
        run->frame->UpdateStates(current);
    }
    return run->frame->Input(out);
}
void outcome(void*,uint64_t generation,na::j2::PhysicalOutcome result,const char*){
    auto report=std::move(reporting);if(report&&report->run&&report->run->built->group->Generation()==generation){
        report->run->frame->Outcome(result);report->run->outcome=result;report->run->sealed=true;
    }
}
}
void ConfigureAutomaticScene(bool enabled,bool manage_levels){
    if(!enabled)return;
    auto a=std::make_shared<Automatic>();a->enabled=true;a->stats.enabled=true;a->manage_levels=manage_levels;a->stats.manages_levels=manage_levels;a->note("Waiting for the game's scene selection.");automatic()=a;
    na::observe::SetOperationSnapshots(true);na::observe::SetRasterStateTracking(true);
    na::observe::SetShaderOperationHook(na::observe::ShaderLane::Bindings,std::make_shared<BindingHook>(a));
    na::observe::SetTextureOperationHook(na::observe::TextureLane::Bindings,a);na::j2::SetPhysicalInputProvider({&lookup,&outcome,nullptr,true});
    na::nr::native::SetSubmissionPrepareCallback(&submit_constants);
}
void PollAutomaticScene(){
    auto a=automatic();if(!a)return;
    WorkerCost measured{a->cost};
    const bool optimal_available=na::dlss::GetCapabilities().optimal_settings;
    std::map<uint64_t,MemberSeed> members;std::unordered_map<uint64_t,std::shared_ptr<const NativeOperation>> observed;
    std::vector<std::shared_ptr<const NativeOperation>> retired_requests;
    std::vector<uint64_t> expired;
    std::unordered_map<uint64_t,std::shared_ptr<std::atomic<uint64_t>>> usage;
    struct Probe{uint64_t key,evidence;std::shared_ptr<const NativeOperation> request;};std::vector<Probe> probes;
    std::deque<SelectionContext> retired_selections;
    std::deque<Bound> retired_recordings;
    std::deque<std::shared_ptr<Run>> retired_runs;
    std::deque<std::shared_ptr<Built>> retired_profiles;
    std::map<TransferKey,TransferSpec> transfers;std::shared_ptr<Built> previous;uint64_t model=0,color=0,depth=0,generation=0,group_revision=0;int mode=0;
    bool batch_complete=false;size_t source_operations=0,source_transfers=0;
    {ControlLock lock(a->mutex,a->cost);mode=a->mode();
        retired_selections.swap(a->retired_selections);
        retired_recordings.swap(a->retired_recordings);retired_runs.swap(a->retired_runs);retired_profiles.swap(a->retired_profiles);
        // Material/streaming resources belong to executable recordings, not an
        // immortal discovery cache. Evicted plans remain alive through leases.
        const size_t sweep=std::min(size_t(16),a->expiry_queue.size());
        for(size_t i=0;i<sweep;++i){const auto key=a->expiry_queue.front();a->expiry_queue.pop_front();const auto seen=a->last_seen.find(key);
            if(seen==a->last_seen.end())continue;
            if(a->epoch-seen->second->load(std::memory_order_relaxed)>240){const auto old=a->observed.find(key);
                if(old!=a->observed.end()){retired_requests.push_back(std::move(old->second));a->observed.erase(old);}expired.push_back(key);a->last_seen.erase(seen);
            }else a->expiry_queue.push_back(key);}
        if(!a->enabled||!a->color||!a->depth||a->members.size()<2||mode<=0){if(mode<=0){
            if(a->prepared)retired_profiles.push_back(std::move(a->prepared));a->failed_group_revision=0;a->worker_revision=0;}a->work_pending.store(false);return;}
        const auto latest=a->prepared?a->prepared:a->built;
        if(a->failed_group_revision==a->group_revision&&a->failed_group_mode==mode&&a->failed_group_optimal==optimal_available){a->work_pending.store(false);return;}
        const bool current_basis=latest&&latest->mode==mode&&latest->group_revision==a->group_revision&&latest->optimal_available==optimal_available;
        if(!latest||a->worker_revision!=a->group_revision||a->worker_mode!=mode||a->worker_optimal!=optimal_available){
            a->pending.clear();a->queued.clear();
            for(const auto& op:a->observed){a->pending.push_back(op.first);a->queued.insert(op.first);}
            a->worker_revision=a->group_revision;a->worker_mode=mode;a->worker_optimal=optimal_available;
        }
        // Only shared request pointers cross the control lock; descriptor
        // vectors/resources are immutable and prepared outside it.
        constexpr size_t budget=16;
        while(!a->pending.empty()&&observed.size()<budget){const auto key=a->pending.front();a->pending.pop_front();a->queued.erase(key);
            const auto request=a->observed.find(key);if(request==a->observed.end())continue;
            if(current_basis&&(latest->bindings.count(key)||latest->failed.count(key)))continue;
            observed.insert(*request);
            const auto seen=a->last_seen.find(key);if(seen!=a->last_seen.end())usage.insert(*seen);
        }
        for(const auto& transfer:a->observed_transfers){
            if(current_basis&&(latest->transfers.count(transfer.first)||latest->failed_transfers.count(transfer.first)))continue;
            if(transfers.size()+observed.size()>=budget)break;transfers.insert(transfer);
        }
        if(current_basis&&!latest->failed_keys.empty()&&observed.size()+transfers.size()<budget){
            const auto start=a->failure_probe%latest->failed_keys.size();
            const auto probe_budget=budget-observed.size()-transfers.size();
            for(size_t i=0;i<std::min(probe_budget,latest->failed_keys.size());++i){const auto key=latest->failed_keys[(start+i)%latest->failed_keys.size()];
                const auto request=a->observed.find(key),seen=a->observed.end();const auto fingerprint=latest->failed_evidence.find(key);
                if(request!=seen&&fingerprint!=latest->failed_evidence.end())probes.push_back({key,fingerprint->second,request->second});}
            a->failure_probe+=probe_budget;
        }
        if(current_basis&&observed.empty()&&transfers.empty()&&probes.empty()&&expired.empty()){a->work_pending.store(false);return;}
        members=a->members;previous=latest;model=a->model;color=a->color;depth=a->depth;group_revision=a->group_revision;
        batch_complete=a->pending.empty();source_operations=a->observed.size();source_transfers=a->observed_transfers.size();
    }
    std::vector<uint64_t> retry;
    for(const auto& probe:probes)if(preparation_evidence(*probe.request)!=probe.evidence){observed.emplace(probe.key,probe.request);retry.push_back(probe.key);}
    if(previous&&previous->group_revision==group_revision&&previous->mode==mode&&previous->optimal_available==optimal_available&&observed.empty()&&transfers.empty()&&expired.empty()){
        ControlLock lock(a->mutex,a->cost);if(a->color==color&&a->depth==depth&&a->model==model)a->work_pending.store(!a->pending.empty());return;}
    const na::observe::HostWorkScope host;
    ComPtr<ID3D12Device> device;if(FAILED(members.at(color).resource->GetDevice(IID_PPV_ARGS(&device))))return;
    const auto native=members.at(color).resource->GetDesc();const Extent output{UINT(native.Width),native.Height};
    const double fraction=FractionForMode(mode);Extent render{UINT(std::max(1.0,std::round(output.width*fraction))),UINT(std::max(1.0,std::round(output.height*fraction)))};
    const na::dlss::Quality qualities[]={na::dlss::Quality::DLAA,na::dlss::Quality::MaxQuality,na::dlss::Quality::Balanced,na::dlss::Quality::MaxPerformance,na::dlss::Quality::UltraPerformance};
    na::dlss::OptimalSettings optimal;
    const bool optimal_used=mode>=1&&mode<=4&&na::dlss::IsBoundTo(device.Get())&&na::dlss::QueryOptimal(output.width,output.height,qualities[mode],&optimal)&&optimal.valid;
    if(optimal_used)
        render={optimal.render_w,optimal.render_h};
    auto next=std::make_shared<Built>();next->mode=mode;next->model=model;next->group_revision=group_revision;next->optimal=optimal_used;next->optimal_available=optimal_available;std::string error;
    bool same=previous&&previous->mode==mode&&previous->group->Render()==render&&previous->group->Output()==output&&previous->group->Members().size()==members.size();
    if(same)for(const auto& m:members)same&=previous->group->Find(m.first)!=nullptr;
    if(same){next->group=previous->group;next->prototype=previous->prototype;next->descriptors=previous->descriptors;next->rtv_descriptors=previous->rtv_descriptors;next->dsv_descriptors=previous->dsv_descriptors;
        next->bindings=previous->bindings;next->failed=previous->failed;next->failed_evidence=previous->failed_evidence;next->last_seen=previous->last_seen;
        next->transfers=previous->transfers;next->failed_transfers=previous->failed_transfers;}
    else{
        {ControlLock lock(a->mutex,a->cost);generation=a->next_generation++;}
        std::vector<MemberRequest> requests;for(const auto& value:members)requests.push_back({value.first,value.second.resource.Get(),value.second.role,render});
        next->group=SceneGroup::Create(device.Get(),generation,output,render,requests,error);
        if(next->group){FrameSpec frame;frame.group=next->group;frame.color=color;frame.depth=depth;
            if(a->manage_levels)frame.world_level=mode==2?3:mode==3?2:mode;
            for(const auto& m:members){const auto state=m.second.role==Role::Depth?D3D12_RESOURCE_STATE_DEPTH_WRITE:D3D12_RESOURCE_STATE_RENDER_TARGET;
                const bool transfer_only=(m.second.resource->GetDesc().Flags&(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET|D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL|D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))==0;
                frame.members.push_back({m.first,state,false,state,transfer_only});}
            next->prototype=SceneFrame::Create(device.Get(),std::move(frame),error);}
    }
    if(next->prototype&&a->manage_levels){
        // Poll runs on the single session worker. Reuse its probe through
        // scene and level changes, even while a sample is still in flight.
        auto found=a->probes.find(device.Get());
        if(found==a->probes.end()){
            auto probe=std::make_shared<WorldProbe>();
            found=a->probes.emplace(device.Get(),probe->Prepare(device.Get())?probe:nullptr).first;
        }
        next->probe=found->second;
    }
    if(next->prototype){
        for(const auto key:expired){next->bindings.erase(key);next->failed.erase(key);next->failed_evidence.erase(key);next->last_seen.erase(key);}
        for(const auto key:retry){next->failed.erase(key);next->failed_evidence.erase(key);}
        for(const auto& value:usage)next->last_seen[value.first]=value.second;
        for(const auto& op:observed)if(!next->bindings.count(op.first)&&!next->failed.count(op.first)){
            const auto fingerprint=preparation_evidence(*op.second);
            BindingSpec spec;if(!NativeBindingSpec(*op.second,next->group,spec,error,true)){next->failed.emplace(op.first,error);next->failed_evidence.emplace(op.first,fingerprint);continue;}
            spec.descriptors=next->descriptors;spec.rtv_descriptors=next->rtv_descriptors;spec.dsv_descriptors=next->dsv_descriptors;
            auto plan=PreparedBindings::Create(device.Get(),std::move(spec),error);if(plan)next->bindings.emplace(op.first,std::move(plan));else{next->failed.emplace(op.first,error);next->failed_evidence.emplace(op.first,fingerprint);}
        }
        for(auto transfer:transfers)if(!next->transfers.count(transfer.first)&&!next->failed_transfers.count(transfer.first)){
            transfer.second.group=next->group;transfer.second.rtv_descriptors=next->rtv_descriptors;transfer.second.dsv_descriptors=next->dsv_descriptors;auto plan=PreparedTransfer::Create(device.Get(),std::move(transfer.second),error);if(plan)next->transfers.emplace(transfer.first,std::move(plan));else next->failed_transfers.emplace(transfer.first,error);
        }
    }
    next->failed_keys.reserve(next->failed.size());for(const auto& failure:next->failed)next->failed_keys.push_back(failure.first);
    const bool complete=batch_complete&&next->bindings.size()>=source_operations&&next->transfers.size()>=source_transfers&&next->failed.empty()&&next->failed_transfers.empty();
    if(next->prototype&&complete)next->ready=prepare_constants(device.Get(),*next,error);
    ControlLock lock(a->mutex,a->cost);
    ++a->stats.poll_builds;
    if(a->color!=color||a->depth!=depth||mode!=a->mode()||a->group_revision!=group_revision){a->worker_revision=0;return;}
    if(!next->prototype){a->failed_group_revision=group_revision;a->failed_group_mode=mode;a->failed_group_optimal=optimal_available;
        a->stats.failed_plans=1;a->work_pending.store(false);a->note(error.empty()?"Preparing scene bindings.":error.c_str());return;}
    a->prepared=std::move(next);a->stats.generation=a->prepared->group->Generation();a->stats.render_w=render.width;a->stats.render_h=render.height;
    a->stats.out_w=output.width;a->stats.out_h=output.height;a->stats.members=UINT(members.size());a->stats.plans=UINT(a->prepared->bindings.size());
    a->stats.failed_plans=a->prepared->failed.size()+a->prepared->failed_transfers.size();if(!same)++a->stats.group_builds;
    {const auto v=a->prepared->descriptors->GetStats(),r=a->prepared->rtv_descriptors->GetStats(),d=a->prepared->dsv_descriptors->GetStats();
        a->stats.shader_heaps=v.heaps;a->stats.shader_descriptors=v.descriptors;a->stats.shared_tables=v.shared_hits;
        a->stats.rtv_heaps=r.heaps;a->stats.dsv_heaps=d.heaps;a->stats.heap_failures=v.failures+r.failures+d.failures;
        a->stats.heap_hr=v.last_hr?v.last_hr:r.last_hr?r.last_hr:d.last_hr;
        std::map<std::string,uint64_t> kinds;for(const auto& f:a->prepared->failed)++kinds[f.second.substr(0,f.second.find(" ("))];
        for(const auto& f:a->prepared->failed_transfers)++kinds["transfer: "+f.second.substr(0,f.second.find(" ("))];
        std::string summary;for(const auto& k:kinds){if(!summary.empty())summary+="; ";summary+=std::to_string(k.second)+"x "+k.first;}
        std::snprintf(a->stats.failure_kinds,sizeof a->stats.failure_kinds,"%s",summary.c_str());}
    if(a->stats.failed_plans)a->note(!a->prepared->failed.empty()?a->prepared->failed.begin()->second.c_str():a->prepared->failed_transfers.begin()->second.c_str());
    else if(!complete){char text[160];std::snprintf(text,sizeof text,"Preparing scene bindings (%u of %u operations).",UINT(a->prepared->bindings.size()),UINT(source_operations));a->note(text);}
    else a->note(!a->prepared->ready?error.c_str():"Reduced scene prepared; applying at the next frame boundary.");
    bool more=!a->pending.empty();for(const auto& transfer:a->observed_transfers)more|=!a->prepared->transfers.count(transfer.first)&&!a->prepared->failed_transfers.count(transfer.first);
    a->work_pending.store(more);
}
bool AutomaticSceneWorkPending(){auto a=automatic();return a&&a->work_pending.load();}

bool AutomaticWorldOwnsNextFrame() {
    return AutomaticWorldLevelNextFrame()!=0;
}

uint32_t AutomaticWorldLevelNextFrame() {
    auto a=automatic();
    return a&&a->manage_levels?a->next_level.load(std::memory_order_relaxed):0;
}

uint32_t AutomaticWorldLevelShown() {
    auto a=automatic();
    return a&&a->manage_levels?a->delivered_level.load(std::memory_order_relaxed):0;
}

void SampleAutomaticWorld(ID3D12CommandQueue* queue,ID3D12Resource* picture,const void* chain,uint64_t ordinal) {
    auto a=automatic();
    if(!a||!a->manage_levels)return;
    ControlLock lock(a->mutex,a->cost);
    if(a->unqualified_picture){
        a->unqualified_chain=chain;
        a->unqualified_ordinal=ordinal;
    }
    if(!a->built||!a->built->probe||!a->sample_frame)return;
    auto candidate = std::move(a->sample_candidate);
    if (!candidate && !na::referee_ledger::MayLook(a->check.HasQualified())) {
        a->sample_frame = 0;
        return;
    }
    ID3D12Resource* observed = picture;
    if (candidate) {
        const uint64_t screen = na::observe::IdOf(picture);
        const auto* color = candidate->built->group->Find(candidate->color);
        observed = color && screen && candidate->private_presentation_target == screen ? color->reduced.Get() : nullptr;
    }
    if(queue==a->execution_queue.Get()&&a->built->probe->Submit(queue,observed,a->sample_frame, bool(candidate))) {
        a->check.Drawn(candidate?referee::WorldCheck::Frame::Private:referee::WorldCheck::Frame::Reference,
                       a->sample_frame,false);
        if (candidate) ++a->stats.private_frames;
        a->unsampled=0;
    } else if(++a->unsampled>=referee::WorldCheck::kAwaitFrames) {
        a->unavailable_until=a->epoch+referee::WorldCheck::kFirstRest;
        a->check.Reset();
        a->stats.held=true;
        a->note("The game-facing picture could not be sampled on the scene queue.");
    }
    a->sample_frame=0;
}

void AutomaticWorldPresentResult(const void* chain,uint64_t ordinal,bool accepted){
    auto a=automatic();
    if(!a||!a->manage_levels)return;
    ControlLock lock(a->mutex,a->cost);
    if(a->unqualified_chain!=chain||a->unqualified_ordinal!=ordinal)return;
    a->unqualified_chain=nullptr;
    if(accepted)na::referee_ledger::Exposed(na::referee::Control::WorldRoute,1);
}

// A level whose verdict for this run is the shaders method (core/referee_world_verdict.hpp): nothing is
// redirected, rehearsed or looked at, no reduced scene is prepared (mode() is 0 for it), and the Fold shows the
// level. Under Automatic's lock, on the presenting thread.
static void HoldDecidedWorld(Automatic& a,uint32_t requested){
    auto& s=a.stats;
    if(requested<32)a.folded_levels.fetch_or(1u<<requested,std::memory_order_relaxed);
    if(a.decided_told!=requested){
        a.decided_told=requested;
        na::eventlog::Emit("dx12_world_route","state=fold level=%u why=\"%s\" frames{small=%llu comparison=%llu held=%llu} looks=%u",
            requested,a.verdicts.At(requested).why,(unsigned long long)s.small_frames,(unsigned long long)s.comparison_frames,
            (unsigned long long)s.held_frames,a.check.Looks());
        a.levels.Leave(a.level,a.checked_scope,a.check,a.rehearsal,a.epoch,a.unavailable_until);
        a.check.Reset();
        a.rehearsal.Reset();
        a.level=requested;
        a.checked_model=a.model;
        a.checked_scope=a.color*0x9E3779B97F4A7C15ull^a.depth;
        a.unsampled=0;
        na::referee_ledger::Judge(na::referee::Control::WorldRoute,true,0,false,false,false);
        a.ledger_told=0;
    }
    s.delivered_level=0;
    a.delivered_level.store(0,std::memory_order_relaxed);
    a.unqualified_picture=false;
    a.unqualified_chain=nullptr;
    a.next_level.store(0,std::memory_order_relaxed);
    a.redirect_next.store(false,std::memory_order_relaxed);
    a.private_next.store(false,std::memory_order_relaxed);
    a.sample_frame=0;
    a.sample_candidate.reset();
    a.planned_live=false;
    s.trial=false;
    s.held=true;
    a.note("Drawing the 3D world small was tried at this level and ended for this game; the shaders method shows the level (dx12_world_verdict in the log says why).");
    na::referee_ledger::Withdraw(na::referee::Control::WorldRoute,1);
}

static void WorldPresent(Automatic& a) {
    using Check=referee::WorldCheck;
    auto& s=a.stats;
    ++a.presents;
    referee::NoteWorldMethod(); // TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
    // TEMPORARY (was world_small_offered): comparison control, remove before merge (Cort 2026-12-16)
    const uint32_t requested=na::j2::Enabled()&&!na::j2::Paused()&&settings::Get().referee_enabled.load()&&settings::WorldSmallOffered()
        ? settings::Get().j2_fold_mode.load():0;
    s.requested_level=requested;
    // world/speed-trial: the frame interval, present to present on the presenting thread.
    const auto present=Clock::now();
    const double interval_ms=a.last_present==Clock::time_point{}?0.0:std::chrono::duration<double,std::milli>(present-a.last_present).count();
    a.last_present=present;
    const bool new_reader=a.new_reader;
    a.new_reader=false;
    if(!requested)referee::WorldTrialFrame(a.verdicts,true,0,false,0.0); // a trial in progress is abandoned
    // What an earlier launch of this game decided about this level; a level decided Fold is not tried again.
    if(requested)referee::RecallWorldVerdict(a.verdicts,true,requested);
    if(requested&&referee::WorldFoldedNow(a.verdicts,requested)){ // TEMPORARY (was a.verdicts.Folded): comparison control, remove before merge (Cort 2026-12-16)
        referee::WorldTrialFrame(a.verdicts,true,requested,false,0.0);
        HoldDecidedWorld(a,requested);
        return;
    }
    a.decided_told=0;
    const bool previous_trial=a.next_level.load(std::memory_order_relaxed)!=0;
    const bool previous_small=a.redirect_next.load(std::memory_order_relaxed);
    const uint64_t scope=a.color*0x9E3779B97F4A7C15ull^a.depth;
    // The route has been live at this level on this world (the Referee settled and small frames were shown).
    const bool live_level=requested&&a.level==requested&&a.checked_scope==scope&&a.check.Steady()&&a.verdicts.At(requested).went_live;
    // world/all-or-nothing: while the route is live at this level, the first frame that was not all small ends
    // it for the rest of the run (no going back to counting and looking, which flipped the level between the two
    // methods). A frame held as a whole (the scene work never went small) is not such a frame. A new operation
    // that reads a full-size picture of the scene would need a look, and a look puts full-size comparison frames
    // on screen: it ends the route too.
    if(live_level){
        const auto& run=a.current;
        const uint64_t went=run&&run->epoch==a.epoch&&run->submitted&&!run->private_comparison?run->redirected.load():0;
        const bool mixed=a.planned_live&&went&&run->aborted;
        const char* code=nullptr;
        char text[240];
        bool remember=true;
        // A new reader is looked at when the last such look is long enough ago (two comparison frames on screen at
        // most once a minute, where before it was every time); met sooner, the level ends for this run only.
        const bool relook=new_reader&&(!a.last_relook||a.presents-a.last_relook>=referee::WorldRelookGapFrames());
        if(relook){
            a.last_relook=a.presents;
            na::eventlog::Emit("dx12_world_check","verdict=look-again why=\"an operation that reads a full-size picture was met for the first time while the world was drawn small\"");
            a.check.Requalify();
            na::referee_ledger::Judge(na::referee::Control::WorldRoute,true,0,false,false,false);
            na::referee_ledger::NewUserSetting(na::referee::Control::WorldRoute,1);
        }else if(new_reader){
            // Met sooner than a minute after the last such look: not drawn small unjudged. The level shows the Fold
            // until the minute is up, then one look takes in everything new since. The level is not ended for it.
            a.relook_due=a.last_relook+referee::WorldRelookGapFrames();
            na::eventlog::Emit("dx12_world_check","verdict=look-again-later wait_frames=%llu why=\"another operation that reads a full-size picture was met less than a minute after the last such look: "
                               "the shaders method shows until then, and one look takes in everything new\"",(unsigned long long)(a.relook_due-a.presents));
            a.check.Requalify();
            na::referee_ledger::Judge(na::referee::Control::WorldRoute,true,0,false,false,false);
            na::referee_ledger::NewUserSetting(na::referee::Control::WorldRoute,1);
        }else if(mixed){
            code="mixed";
            std::snprintf(text,sizeof text,"a frame mixed small and full-size drawing: the scene work went back to full size after %llu operations had gone small (%s)",
                          (unsigned long long)went,run->abort_why?run->abort_why:"no reason given");
        }
        // TEMPORARY (was `if(code){ FoldWorldLevel(...);`): comparison control, remove before merge (Cort 2026-12-16).
        // With a method picked by hand in the menu nothing is ended and the frame carries on.
        if(code&&referee::FoldWorldLevel(a.verdicts,true,requested,code,text,remember)){
            HoldDecidedWorld(a,requested);
            return;
        }
    }
    // A new operation that reads no picture of the scene changes nothing a look could see: once the route is live
    // it is prepared and drawn small without another look (before, every new operation started the looks over).
    if(live_level&&a.checked_model!=a.model)a.checked_model=a.model;
    const bool changed=a.level!=requested||a.checked_model!=a.model||a.checked_scope!=scope;
    s.delivered_level=s.reconstructed&&a.current&&!changed&&a.current->built->mode==a.mode()?requested:0;
    a.delivered_level.store(s.delivered_level,std::memory_order_relaxed);
    a.unqualified_picture=s.delivered_level&&!a.check.Steady();
    a.unqualified_chain=nullptr;
    if(changed) {
        if (a.level != requested) {
            na::referee_ledger::Judge(na::referee::Control::WorldRoute,true,0,false,false,false);
            na::referee_ledger::NewUserSetting(na::referee::Control::WorldRoute,1);
        }
        // Save the layout that earned the waiting time. A target change may already have
        // replaced a.color/a.depth before this Present.
        if (a.level == requested && previous_trial) a.rehearsal.Frame(false);
        a.levels.Leave(a.level,a.checked_scope,a.check,a.rehearsal,a.epoch,a.unavailable_until);
        a.level=requested;
        a.checked_model=a.model;
        a.checked_scope=scope;
        a.unsampled=0;
        a.planned_live=false;
        a.relook_due=0;
        if(a.levels.Enter(requested,scope,a.check,a.rehearsal,a.epoch,&a.unavailable_until))
            na::eventlog::Emit("dx12_world_levels","level=%u resumed=1 failed=%d rest_frames=%u rested=%u clean_run_needed=%u why=\"this level was used before on the same world: its waiting times are kept, the picture is looked at afresh\"",
                requested,a.check.Failed()?1:0,a.check.RestFrames(),a.check.Rested(),a.rehearsal.Needed());
    }
    {   // The way of giving inputs that held up in an earlier launch of this game is looked at first (a hint).
        static const auto remembered=referee::memory::PreferredWorldInputs(true);
        if(remembered)a.check.Prefer(*remembered,true);
    }
    const char* why=nullptr;
    const bool ready=a.built&&a.built->probe&&a.built->ready&&a.built->mode==a.mode()&&
        a.built->model==a.model&&!a.work_pending.load()&&!a.unsupported&&a.execution_queue;
    if(requested) {
        if(s.delivered_level) ++s.small_frames;
        else if(!changed&&previous_trial&&!previous_small) ++s.comparison_frames;
        else ++s.held_frames;
        if(a.built&&a.built->probe) {
            uint64_t tag=0;
            referee::WorldGrid cells;
            while(a.built->probe->Poll(tag,cells)){

                const auto verdict=a.check.Sampled(tag,cells,GetTickCount64());
                if(verdict==Check::Verdict::None)continue;
                if(a.check.WithdrewChoice())
                    na::referee_ledger::WorldInquiry(a.check,true,"choice withdrawn","the delivered world failed its comparison");
                if(verdict==Check::Verdict::Passed)
                    na::referee_ledger::WorldInquiry(a.check,true,"settled","the world matched its reference pictures");
                else if(verdict==Check::Verdict::NextInputs)
                    na::referee_ledger::WorldInquiry(a.check,true,"check chosen","try the next remaining input recipe with the same comparison");

                const char* name=verdict==Check::Verdict::Passed?(a.check.Coarse()?"right(coarse comparison, view moving)":"right"):
                    verdict==Check::Verdict::Inconclusive?"waiting-for-comparable-pictures":
                    verdict==Check::Verdict::Failed?(a.check.Coarse()?"wrong:every-way(coarse comparison, view moving)":"wrong:every-way"):"look-again";
                na::eventlog::Emit("dx12_world_check","verdict=%s looks=%u differs=%.3f motion=%.3f black=%.3f",
                    name,a.check.Looks(),a.check.LastFraction(),a.check.LastMotion(),a.check.LastBlack());
            }
        }
        if(!changed&&previous_small&&!s.delivered_level&&!a.private_next.load(std::memory_order_relaxed)){
            // Held as a whole (a frame that mixed ended the route above). The Referee's verdict stands: looking
            // again would put full-size comparison frames on screen between small ones.
            a.rehearsal.Frame(false);
            why="The redirected frame did not reach a verified DLSS reader.";
        }else a.rehearsal.Frame(ready);
        if(a.check.Failed()){
            why=a.check.Inconclusive() ? "Waiting for comparable pictures before drawing the 3D world small." :
                                         "The reduced world failed the Referee picture check.";
            if(a.check.Rest())a.rehearsal.Reset();
        }
        if(a.unavailable_until>a.epoch)
            why="The Referee could not get comparable pictures. Waiting before trying again.";
        else if(a.built&&a.built->ready&&!a.built->probe)
            why="The graphics device does not support the world picture probe.";
    }
    if(na::referee_ledger::Expired(na::referee::Control::WorldRoute,1)){
        a.check.Reset();
        na::referee_ledger::Judge(na::referee::Control::WorldRoute,true,0,false,false);
        na::eventlog::Emit("referee_inquiry","path=dx12 event=\"choice withdrawn\" why=\"the comparison expired; draw at native size\"");
    }
    // world/speed-trial: the frame that ended counts toward the timing trial (or abandons it when the route
    // stopped being live); a trial that finished gives the level its verdict.
    if(referee::WorldTrialFrame(a.verdicts,true,requested,a.planned_live&&!changed,interval_ms)==referee::WorldVerdict::Fold){
        HoldDecidedWorld(a,requested);
        return;
    }
    bool can_check=requested&&ready&&!a.check.Failed()&&a.unavailable_until<=a.epoch&&a.rehearsal.Live();
    if(!can_check)na::referee_ledger::Withdraw(na::referee::Control::WorldRoute,1);
    else if(!a.check.Looking()&&!a.check.Steady()){
        if(a.relook_due&&a.presents<a.relook_due){can_check=false;na::referee_ledger::Withdraw(na::referee::Control::WorldRoute,1);} // the Fold shows until the delayed look is due
        else{
            if(a.relook_due){a.last_relook=a.presents;a.relook_due=0;}
            can_check=na::referee_ledger::BeginWorld(a.check,true);
        }
    }
    if(a.check.Looking()) a.check.Drawn(Check::Frame::Reference,0,false);
    a.sample_candidate.reset();
    if (can_check && !changed && a.check.PrivateCandidate() && a.current && a.current->private_comparison &&
        a.current->submitted && !a.current->aborted && a.current->redirected)
        a.sample_candidate = a.current;
    const bool reference = can_check && !previous_small && previous_trial && a.check.Next() == Check::Frame::Reference;
    a.sample_frame = a.check.WantsSample() && (reference || a.sample_candidate) ? a.epoch : 0;
    // Once the route is live there are no more looks (world/all-or-nothing): before, a look was started again every
    // 600 frames, and its comparison frames were full-size frames on screen between small ones.
    const bool steady=can_check&&a.check.Steady();
    // world/speed-trial: the first time this level is live with nothing decided or remembered, the world drawn small
    // and the Fold are timed against each other. In a Fold block nothing is redirected and the Fold shows.
    const bool trialling=steady&&referee::WorldTrialBegin(a.verdicts,true,requested);
    if(steady)a.verdicts.At(requested).went_live=true;
    a.planned_live=steady;
    s.trial=trialling;
    const bool fold_block=trialling&&!a.verdicts.trial.SmallNow();
    a.next_level.store(can_check&&!fold_block?requested:0,std::memory_order_relaxed);
    // A scratch frame spends the budget before any of its commands enter the game's list.
    const bool compare = can_check && a.check.PrivateCandidate() && na::referee_ledger::MayLook(a.check.HasQualified());
    a.private_next.store(compare, std::memory_order_relaxed);
    a.redirect_next.store(can_check && ((a.check.Steady() && !fold_block) || compare), std::memory_order_relaxed);
    {
        // The Referee's ledger: is the world drawn small now, and is a look in progress.
        const bool drawn_small=can_check&&a.check.Steady(),looking=can_check&&a.check.Looking();
        const uint32_t now_state=(drawn_small?1u:0u)|(looking?2u:0u);
        if(now_state!=a.ledger_told){a.ledger_told=now_state;na::referee_ledger::Judge(na::referee::Control::WorldRoute,true,drawn_small?1u+unsigned(a.check.Inputs()):0u,looking,false,!a.check.Coarse());}
    }
    s.held=requested&&(why||a.unsupported||s.failed_plans);
    if(why)a.note(why);
    const uint64_t now=GetTickCount64();
    if((requested&&now>=a.next_log)||changed){
        a.next_log=now+1000;
        na::eventlog::Emit("dx12_world_route",
            "state=%s level=%u why=\"%s\" frames{small=%llu comparison=%llu held=%llu} last_frame{redirected_ops=%llu delivered_level=%u} held_by{unknown=%llu binding=%llu boundary=%llu transfer=%llu} fold_frames=%llu trial=%d",
            !requested?"off":s.delivered_level?"small":s.held?"held":"preparing",requested,s.reason,
            (unsigned long long)s.small_frames,(unsigned long long)s.comparison_frames,(unsigned long long)s.held_frames,
            (unsigned long long)(a.current&&a.current->submitted?a.current->redirected.load():0),
            s.delivered_level,(unsigned long long)s.unknown_operations,(unsigned long long)s.binding_failures,
            (unsigned long long)s.native_boundaries,(unsigned long long)s.transfer_failures,
            (unsigned long long)na::j2::FoldDeliveredFrames(),trialling?1:0);
    }
}

void AutomaticScenePresent(){auto a=automatic();if(!a)return;uint64_t depth=0,color=0;na::observe::GetLiveSelection(&depth,&color);
    ControlLock lock(a->mutex,a->cost);
    a->stats.active=a->current&&a->current->submitted&&a->current->redirected&&!a->current->aborted&&!a->current->private_comparison;
    a->stats.reconstructed=a->stats.active&&a->current->outcome==na::j2::PhysicalOutcome::Evaluated;
    if(a->stats.active)++a->redirected_frames;if(a->stats.reconstructed)++a->stats.reconstructed_frames;
    if(a->manage_levels)WorldPresent(*a);
    ++a->epoch;
    // A CPU-recorded next scene is not the picture being presented. Its exact
    // recording leases survive this boundary and remain the submission owner.
    if(a->current&&!a->current->submitted){a->current->epoch=a->epoch;a->current_recording=true;}
    else{a->current_recording=false;if(a->current)a->retired_runs.push_back(std::move(a->current));}
    if(color&&depth)a->select(color,depth);
    if(a->mode()==0){if(a->built)a->retired_profiles.push_back(std::move(a->built));a->stats.active=false;a->stats.reconstructed=false;
        if(!a->decided_told)a->note("Rendering at native resolution.");} // a level decided Fold keeps its own reason
    else if(a->prepared&&a->prepared->ready&&a->built!=a->prepared){if(a->built)a->retired_profiles.push_back(std::move(a->built));a->built=a->prepared;}}
AutomaticSceneStats GetAutomaticSceneStats(){auto a=automatic();if(!a)return {};std::shared_lock<std::shared_mutex> lock(a->mutex);auto result=a->stats;
    result.operations=a->operations.load();result.redirected=a->redirected.load();result.fast_hits=a->fast_hits.load();result.snapshots=a->snapshots.load();
    result.constant_copies=a->constant_copies.load();result.constant_reuses=a->constant_reuses.load();
    result.presents=a->epoch-1;result.redirected_frames=a->redirected_frames.load();
    if(!a->manage_levels&&a->current){result.active=a->current->submitted&&a->current->redirected&&!a->current->aborted;result.reconstructed=result.active&&a->current->outcome==na::j2::PhysicalOutcome::Evaluated;}
    result.control_wait_us=a->cost.wait_ns.load()/1000;result.control_hold_us=a->cost.hold_ns.load()/1000;result.control_max_us=a->cost.max_hold_ns.load()/1000;result.worker_us=a->cost.worker_ns.load()/1000;return result;}
AutomaticSceneSubmission::AutomaticSceneSubmission(ID3D12CommandQueue* queue,UINT count,ID3D12CommandList* const* lists){
    prior_=submission;auto a=automatic();if(!a){submission.reset();return;}
    auto value=std::make_shared<Submission>();value->queue=queue;value->lists.assign(lists,lists+count);
    ControlLock lock(a->mutex,a->cost);bool mixed=false;
    for(UINT i=0;i<count;++i){const auto key=std::make_pair(na::observe::IdOf(lists[i]),na::observe::ListRecording(lists[i]));
        const uint64_t queue_id=na::observe::IdOf(queue);const auto old=a->list_queues.find(key.first);
        if(old!=a->list_queues.end()&&old->second!=queue_id)old->second=0;else if(old==a->list_queues.end())a->list_queues.emplace(key.first,queue_id);
        if(!a->execution_queue&&queue->GetDesc().Type==D3D12_COMMAND_LIST_TYPE_DIRECT&&a->color&&a->depth&&na::observe::ListRendersTo(lists[i],a->color,a->depth))a->execution_queue=queue;
        const auto found=a->bound.find(key);
        if (auto& trial = a->current; trial && trial->private_comparison) {
            // An unmodelled list after the copy may write either picture.
            // Require the copy at the end of submitted work and after the candidate scene.
            const bool recorded_scene = found != a->bound.end() && found->second.run == trial;
            trial->private_presentation_target = a->execution_queue.Get() == queue && key.first && key.second &&
                (trial->submitted || recorded_scene) && trial->redirected
                ? na::observe::ListTerminalCopyDestination(lists[i], trial->color) : 0;
        }
        if(found==a->bound.end())continue;found->second.run->submitted=true;value->parts.push_back({lists[i],found->second.run});
        if(value->run&&value->run!=found->second.run)mixed=true;else if(!value->run)value->run=found->second.run;}
    if(mixed)value->run.reset();
    if(value->run){if(a->execution_queue&&a->execution_queue.Get()!=queue){
            if(!value->run->aborted)value->run->abort_why="the scene was submitted on another queue";value->run->aborted=true;}
        else a->execution_queue=queue;}
    submission=std::move(value);
}
AutomaticSceneSubmission::~AutomaticSceneSubmission(){submission=std::static_pointer_cast<Submission>(prior_);}
}
