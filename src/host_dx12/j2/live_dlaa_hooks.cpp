// DLAA for DirectX 12 games: our eyes and hands inside the game's own recording: where the picture gets its final size, and where DLSS goes instead.
#include "host_dx12/j2/live_dlaa_parts.hpp"
#include "host_dx12/j2/full_hud12.hpp"
#include "host_dx12/j2/late_overlays12.hpp"
#include "host_dx12/j2/gliding12.hpp"

namespace na::j2 {

namespace {
// Native engine control owns sizing; J2 only supplies reconstruction at the
// observed source->native-destination pass. Reuse record(), its state restore,
// history commit, capture and per-recording lifetime machinery in both engines.
class NativeScaleHook final:public na::observe::ShaderOperationHook {
    struct DepthSnapshot {
        ComPtr<ID3D12Resource> texture;
        na::recordings::RecordingLease writer, reader;
        std::shared_ptr<uint64_t> owned_reader_fence;
    };
    // p34296: SE5 closes three scene-rendering lists per frame (70, 74, 76 all draw the scene
    // colour with depth), each taking a slot, and the game keeps its lists for several frames:
    // kRing+2 slots ran out on ~78% of frames ("no depth snapshot"). Sized for 3 closes x 8 frames.
    DepthSnapshot snapshots_[24];

    void snapshot_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth,
                        SceneInput& saved, uint32_t state,
                        std::vector<ComPtr<ID3D12Resource>>& owned)
    {
        if (!g_trace.learned_pso.load(std::memory_order_acquire) || list->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        const auto desc=depth->GetDesc();
        if (desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1 ||
            !na::depth::PlaneZeroCopiesToR32F(desc.Format)) { g_nb.snap_format.fetch_add(1,std::memory_order_relaxed); return; }
        const uint32_t mip=saved.depth_sub%(std::max)(1u,uint32_t(desc.MipLevels));
        const auto w=uint32_t((std::max)(uint64_t{1},desc.Width>>mip));
        const auto h=(std::max)(1u,desc.Height>>mip);
        const uint64_t done=g.fence->GetCompletedValue();
        if (done==UINT64_MAX) return;
        // A retained SceneInput/Candidate reserves these pixels even after its
        // writer retires. Completion alone would allow a later Close to replace
        // the selected depth between the consumer's Before/After callbacks.
        auto* slot=std::find_if(std::begin(snapshots_),std::end(snapshots_),[done](const auto& s){
            return (!s.writer || s.writer.Retired()) && (!s.reader || s.reader.Retired()) &&
                (!s.owned_reader_fence || (s.owned_reader_fence.use_count()==1 && *s.owned_reader_fence<=done));
        });
        if (slot==std::end(snapshots_)) { g_nb.snap_no_slot.fetch_add(1,std::memory_order_relaxed); return; }
        if (!slot->texture || slot->texture->GetDesc().Width!=w || slot->texture->GetDesc().Height!=h) {
            slot->texture.Reset();
            if (!texture(w,h,DXGI_FORMAT_R32_FLOAT,false,D3D12_RESOURCE_STATE_COPY_DEST,slot->texture)) return;
        }
        g_nb.snap_taken.fetch_add(1,std::memory_order_relaxed);
        if (!slot->owned_reader_fence) slot->owned_reader_fence=std::make_shared<uint64_t>(0);
        // Same depth-plane copy J2 already performs. This version runs inside
        // the owner list, where the game's exact state is established.
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        addsub(barriers,depth,saved.depth_sub,state,D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush(list,barriers);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.Type=dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource=depth;src.SubresourceIndex=saved.depth_sub;
        dst.pResource=slot->texture.Get();
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        addsub(barriers,depth,saved.depth_sub,D3D12_RESOURCE_STATE_COPY_SOURCE,state);
        flush(list,barriers);
        saved.native_depth_snapshot=slot->texture;
        saved.native_depth_reader_fence=slot->owned_reader_fence;
        owned.push_back(slot->texture);
        slot->writer=saved.native_origin;
        slot->reader={};
    }
    struct Candidate {
        uint64_t color=0,depth=0,dest=0,recording=0;uint32_t sub=0;
        ComPtr<ID3D12Resource> source,guide,target;
        // The producer qualified BEFORE the dispatch belongs to this operation.
        // Another recording can Close while the original dispatch is forwarded;
        // it must not replace this dependency in After().
        SceneInput producer;
        // Audit F10 (f905099 run: src fmt 10, full_target fmt 27): the pass that
        // reads the small HDR scene ALSO tone-maps into a full-size target of
        // another format. DLSS then runs BEFORE that draw into a private
        // full-size HDR texture, and the draw reads it instead of the scene.
        uint64_t other=0;ComPtr<ID3D12Resource> other_target;
        bool rebound=false;
        uint64_t input=0; // stretch finder: DLSS reads this render-size image (0 = the scene colour)
        bool native_dlaa=false;
        bool verify=false, verify_rt=false; NativeCrossing crossing; // provisional: mark the game's own image, no DLSS
        std::shared_ptr<na::observe::NativeOperation> lighting_reader;
        bool separate_reader=false;
        std::shared_ptr<LateInputBinding> late_input;
        bool late=false; // staged for submission-time resolution (stage_late); After() arms the boundary watch
    };
    // Private full-size HDR image for the F10 route (recreated on size/format change).
    struct Full { ComPtr<ID3D12Resource> tex; uint32_t w=0,h=0; DXGI_FORMAT f=DXGI_FORMAT_UNKNOWN; };
    Full full_;
    // Shader-visible ring for the rebound draw's resource tables; a range is
    // reused only once the recording that bound it has completed.
    struct Ring {
        ComPtr<ID3D12DescriptorHeap> heap; UINT size=0,next=0,inc=0;
        struct Use { na::recordings::RecordingLease lease; UINT start=0,count=0; };
        std::deque<Use> uses;
    };
    Ring ring_;
    std::mutex ring_m_;
    bool alloc_ring(UINT n, UINT& start) {
        auto& r=ring_;
        if(!r.heap){
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1u<<16,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            if(FAILED(g.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&r.heap))))return false;
            r.size=hd.NumDescriptors;r.inc=g.device->GetDescriptorHandleIncrementSize(hd.Type);
        }
        // The team 697b223: a range is reusable only once its recording can never execute
        // again (Reset or released), not merely when its last submission completed.
        while(!r.uses.empty()&&r.uses.front().lease.Retired())r.uses.pop_front();
        if(n==0||n>r.size/2)return false;
        if(r.uses.empty()){start=r.next+n<=r.size?r.next:0;r.next=start+n;return true;}
        const UINT tail=r.uses.front().start;
        if(r.next>=tail){
            if(r.next+n<=r.size)start=r.next;else if(n<tail)start=0;else return false;
        }else if(r.next+n<tail)start=r.next;else return false;
        r.next=start+n;return true;
    }
    bool ensure_full(uint32_t w,uint32_t h,DXGI_FORMAT f){
        if(full_.tex&&full_.w==w&&full_.h==h&&full_.f==f)return true;
        full_={};
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;rd.Width=w;rd.Height=h;rd.DepthOrArraySize=1;rd.MipLevels=1;
        rd.Format=f;rd.SampleDesc.Count=1;rd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if(FAILED(g.device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&full_.tex))))return false;
        full_.w=w;full_.h=h;full_.f=f;return true;
    }
    // Copy the draw's resource tables into the ring with the scene colour's SRV
    // pointing at the DLSS image, and bind them (sampler heap/tables kept).
    // Prepared before DLSS is recorded (the team 697b223: no DLSS without a valid redirect).
    struct Prepared{bool ok=false,compute=false;D3D12_GPU_DESCRIPTOR_HANDLE gpu{};na::observe::ShaderState st;};
    bool prepare(ID3D12GraphicsCommandList* l,const na::observe::NativeOperation& op,uint64_t scene_color,ID3D12Resource* replacement,DXGI_FORMAT format,
                const std::shared_ptr<std::vector<ComPtr<ID3D12Resource>>>& owned,Prepared& out,const char** why){
        const bool compute=op.compute;
        auto& st=out.st;
        if(!na::observe::ListShaderState(l,compute,st)||!st.root){*why="The pass's binding state could not be read.";return false;}
        UINT total=0;for(const auto& t:op.tables)total+=t.count;
        std::lock_guard<std::mutex> lock(ring_m_);
        UINT start=0;if(!alloc_ring(total,start)){*why="No free descriptor range for the redirected pass.";return false;}
        auto lease=na::recordings::RetainRecording(l,owned);if(!lease){*why="The recording could not be retained.";return false;}
        D3D12_CPU_DESCRIPTOR_HANDLE cpu=ring_.heap->GetCPUDescriptorHandleForHeapStart();cpu.ptr+=SIZE_T(start)*ring_.inc;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu=ring_.heap->GetGPUDescriptorHandleForHeapStart();gpu.ptr+=UINT64(start)*ring_.inc;
        bool replaced=false;UINT at=0;
        for(const auto& t:op.tables)for(uint32_t i=0;i<t.count;++i,++at){
            const auto& d=op.descriptors[t.first+i];
            D3D12_CPU_DESCRIPTOR_HANDLE h{cpu.ptr+SIZE_T(at)*ring_.inc};
            const auto& v=d.view;
            if(v.kind==NA_DESC_SRV&&v.resource==scene_color){
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=format;sd.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;sd.Texture2D.MipLevels=1;
                g.device->CreateShaderResourceView(replacement,&sd,h);replaced=true;
            }else if(v.kind==NA_DESC_CBV)g.device->CreateConstantBufferView(&v.cbv,h);
            else if(v.kind==NA_DESC_SRV&&(d.resource||v.explicit_view))g.device->CreateShaderResourceView(d.resource.Get(),v.explicit_view?&v.srv:nullptr,h);
            else if(v.kind==NA_DESC_UAV&&(d.resource||v.explicit_view))g.device->CreateUnorderedAccessView(d.resource.Get(),d.counter.Get(),v.explicit_view?&v.uav:nullptr,h);
            else{ // unused/empty slot: a null 2D SRV
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};sd.Format=DXGI_FORMAT_R8G8B8A8_UNORM;sd.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;sd.Texture2D.MipLevels=1;
                g.device->CreateShaderResourceView(nullptr,&sd,h);
            }
            if(d.resource)owned->push_back(d.resource);
        }
        if(!replaced){*why="The scene colour is not in the pass's descriptor tables.";return false;}
        ring_.uses.push_back({lease,start,total});
        out.ok=true;out.compute=compute;out.gpu=gpu;
        return true;
    }
    // After DLSS is recorded: bind the prepared tables. Cannot fail.
    void apply(ID3D12GraphicsCommandList* l,const na::observe::NativeOperation& op,const Prepared& p){
        const auto& st=p.st;const bool compute=p.compute;
        ID3D12DescriptorHeap* heaps[2]{ring_.heap.Get(),st.samplers};
        const na::observe::HostWorkScope own;
        l->SetDescriptorHeaps(st.samplers?2:1,heaps);
        // Changing the heap invalidates every table: rebind resource tables into
        // the ring, sampler tables to their own (unchanged) handles.
        const auto bind=[&](uint32_t param,UINT64 h){if(compute)l->SetComputeRootDescriptorTable(param,{h});else l->SetGraphicsRootDescriptorTable(param,{h});};
        for(uint32_t k=0;k<st.count;++k)if(st.tables[k].sampler)bind(st.tables[k].param,st.tables[k].handle);
        UINT at=0;for(const auto& t:op.tables){bind(t.param,p.gpu.ptr+UINT64(at)*ring_.inc);at+=t.count;}
    }
    // Late-bound learned dispatch: nothing is recorded into the game's list. The scene
    // producer (g.native_scene, published at its Close with a depth snapshot) and the
    // dispatch's table snapshot are staged; record_deferred_native resolves the table at
    // ExecuteCommandLists and records DLSS into our own list spliced right after this one.
    na::observe::ShaderScope stage_late(ID3D12GraphicsCommandList* l,na::observe::NativeOperation&& snapshot,
                                        const NativeCrossing& learned,uint64_t scene,uint64_t depth,bool aux_counted=false)
    {
        (void)scene; // the scene producer is matched at submission (record_deferred_native)
        if (snapshot.tables.empty()) { native_reject(g_nb.st_no_input,"The learned upscale step binds no descriptor table."); return {}; }
        std::lock_guard<std::mutex> lock(g.m);
        const auto refuse=[&](const char* why){ native_reject(g_nb.after_skipped,why); return na::observe::ShaderScope{}; };
        if (g.latched || Paused() || !g.device || !g.dlss_ready) return refuse("DLSS is not ready (paused, stopped or still starting).");
        if (g.inl.valid || g.submitted_frame==g.frame) return refuse("This frame already has its DLSS.");
        if (g.native_deferred.list) return refuse("Another upscale step of this frame is already staged.");
        // The scene producer is taken from g.native_scene at submission: when the scene is
        // drawn in this same list (SE5 p44372: list 78 draws the scene colour and runs pso
        // 556), it is published only at this list's Close, after this call.
        const auto writer=na::observe::IdOf(l);
        if (!writer) return refuse("The upscale step's recording is unknown.");
        DeferredNativeScale staged;
        staged.list=writer;staged.recording=na::observe::ListRecording(l);staged.frame=g.frame;staged.pso=learned.pso;
        staged.depth.Attach(na::observe::AcquireResource(depth));
        staged.op=std::make_shared<na::observe::NativeOperation>(std::move(snapshot));staged.late=true;staged.aux_counted=aux_counted;
        if (!staged.depth) return refuse("The scene depth has retired.");
        g.native_deferred=std::move(staged);
        g_nb.st_candidates.fetch_add(1,std::memory_order_relaxed);
        g_nb.st_late_staged.fetch_add(1,std::memory_order_relaxed);
        // After() arms the list-boundary watch once the dispatch itself is recorded.
        auto c=std::make_shared<Candidate>();c->late=true;c->recording=staged_recording(l);
        return {na::observe::ShaderAction::Forward,c};
    }
    static uint64_t staged_recording(ID3D12GraphicsCommandList* l){ return na::observe::ListRecording(l); }
    na::observe::ShaderScope stretch(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call)
    {
        // A learned dispatch (groups recorded) or a learned draw (gx==0, f1d0594 run: SE5's
        // canvas base is a draw writing an output-size UAV).
        const bool dispatch=call.kind==na::observe::ShaderKind::Dispatch;
        if (call.indirect || l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
        const uint64_t pso=g_trace.learned_pso.load(std::memory_order_acquire);
        if (!pso || na::observe::ListPipelineId(l)!=pso) return {};
        NativeCrossing learned;
        {
            std::lock_guard<std::mutex> lock(g_trace.m);
            learned=g_trace.learned;
        }
        NativeExtent extent;
        { std::lock_guard<std::mutex> lock(g_up_m); extent=g_native_extent; }
        uint64_t depth=0,scene=0;
        na::observe::GetLiveSelection(&depth,&scene);
        if (!depth || scene!=learned.scene || extent.rw!=learned.rw || extent.rh!=learned.rh ||
            extent.ow!=learned.ow || extent.oh!=learned.oh || dispatch!=(learned.gx!=0) ||
            (dispatch && (call.args[0]!=learned.gx || call.args[1]!=learned.gy || call.args[2]!=learned.gz))) {
            native_reject(g_nb.st_gated,"The learned upscale step ran with another scene, size or dispatch than learned.");
            return {};
        }
        g.q_attempt_frame.store(g.frame,std::memory_order_relaxed); // the learned step ran this frame
        na::observe::NativeOperation op;
        const char* why=nullptr;
        // Only read the bindings. Use the same reflection-bounded view as the
        // learner, including a statically used register in an unbounded table.
        if (!na::observe::ListNativeOperation(l,dispatch,op,&why,true) || !op.reflection_complete ||
            op.pipeline_id!=learned.pso) {
            native_reject(g_nb.snapshot,why?why:"The learned upscale step's bindings could not be read.");
            return {};
        }
        // A dispatch in a list other than the scene's (SE5: the upscale list follows the scene
        // list): its table descriptors are not trusted now. p11148 frame dumps show the game
        // fills pso 556's table after the Dispatch is recorded (stale ring content at record
        // time: 1x1 dummies, another frame's images), so an inline rebind here would copy
        // stale descriptors. The step is staged and resolved at submission; DLSS then goes
        // into the list boundary after this list (record_deferred_native).
        // p44372 (11e3365 run): every tabled op of the frame had its descriptors rewritten
        // between recording and submission (late=4516/4516), and the upscale list also draws
        // the scene, so the route must not depend on the list being separate. Once a trace
        // has seen late-bound tables in this process, every learned dispatch goes through
        // the submission-time route; otherwise the inline route stays (fresh tables), with
        // the late route as the fallback when the record-time table does not match.
        const bool late_eligible=dispatch;
        if (late_eligible && g_trace.late_total.load(std::memory_order_relaxed)) {
            // p27252: the game's list layout moves (pso 556 ends list 76 in some frames, sits
            // before the HUD blends inside list 78 in others), so a list boundary is not always
            // there. Inline DLSS after the dispatch needs its images at record time without the
            // table: the output is the learned one (constant), the input is the learned
            // render-size image written in THIS recording (render-target writes are recorded
            // correctly; the step alternates between two inputs, both drawn in its own list).
            std::vector<uint64_t> inputs;
            { std::lock_guard<std::mutex> lock(g_trace.m); inputs=g_trace.learned_inputs; }
            if (std::find(inputs.begin(),inputs.end(),learned.input)==inputs.end()) inputs.push_back(learned.input);
            // A learned descriptor coordinate is stable even when the image is
            // not the last RTV, or the game fills its table after recording.
            std::shared_ptr<LateInputBinding> binding;
            if(learned.input_param!=UINT_MAX &&
               (learned.in_view==DXGI_FORMAT_R8G8B8A8_UNORM || learned.in_view==DXGI_FORMAT_R16G16B16A16_FLOAT)){
                na::observe::ShaderState state;
                if(na::observe::ListShaderState(l,true,state) && state.resources){
                    for(const auto& table:op.tables) if(table.param==learned.input_param && learned.input_offset<table.count){
                        for(uint32_t i=0;i<state.count;++i)if(!state.tables[i].sampler && state.tables[i].param==table.param){
                            UINT increment=0;
                            {std::lock_guard<std::mutex> lock(g.m);if(g.device)increment=g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
                            if(increment){
                                binding=std::make_shared<LateInputBinding>();binding->heap=state.resources;
                                binding->srv.ptr=state.tables[i].handle+UINT64(learned.input_offset)*increment;
                            }
                        }
                    }
                }
            }
            uint64_t chosen=binding?learned.input:0; unsigned written=0;
            if(!binding){
                for (const auto id:inputs) if (na::observe::ListInsertionDecision(l,id).writes>0) { chosen=id; ++written; }
                if (written!=1) chosen=inputs.size()==1?inputs[0]:0;
            }
            // Two execution-resolved traces established that this consumer reads
            // the last drawn target. Sniper unbinds its RTV before dispatching;
            // retain the actual draw evidence rather than its current OM state.
            // Extent, format, state and producer checks below still apply.
            if(!binding && learned.input_is_last_draw){
                const auto drawn=na::observe::ListLastDrawTarget(l);
                if(drawn && na::observe::ListInsertionDecision(l,drawn).writes>0)chosen=drawn;
            }
            // With binding, chosen is only a size/format template; never sampled.
            // Inline only when its dependencies are established BEFORE the dispatch is appended
            // (the team audit items 1, 4, 5): the scene producer is this list or an already
            // submitted recording, and the input's state is known here or on the queue. Else
            // the list-boundary route, decided before the operation so After() arms the watch.
            bool inline_ok=false;
            SceneInput producer;
            if (chosen) {
                const bool local=na::observe::ListRendersTo(l,scene,depth);
                bool producer_ok=local;
                if (!producer_ok) {
                    std::lock_guard<std::mutex> lock(g.m);
                    if (const auto* p=pick_producer_locked(scene,depth,g.queue.Get(),nullptr,0,0)) {
                        producer=*p;producer_ok=true;
                    }
                }
                uint32_t st=0;
                const auto evidence=binding?na::observe::StateLookup::Known:na::observe::ListStateSub(l,chosen,0,&st);
                const bool state_ok=bool(binding) || evidence==na::observe::StateLookup::Known ||
                    (evidence==na::observe::StateLookup::Absent && g.queue && na::observe::KnownSubStateOnQueueNow(g.queue.Get(),chosen,0,&st));
                if (!producer_ok) g_nb.st_late_no_producer.fetch_add(1,std::memory_order_relaxed);
                if (!state_ok) g_nb.st_late_no_state.fetch_add(1,std::memory_order_relaxed);
                inline_ok=producer_ok&&state_ok;
            }
            if (inline_ok) {
                auto c=std::make_shared<Candidate>();
                c->color=scene;c->depth=depth;c->recording=op.recording;
                c->producer=std::move(producer);c->late_input=std::move(binding);
                c->source.Attach(na::observe::AcquireResource(chosen));
                c->guide.Attach(na::observe::AcquireResource(depth));
                c->target.Attach(na::observe::AcquireResource(learned.output));
                if (c->source && c->guide && c->target) {
                    const auto sd=c->source->GetDesc(), od=c->target->GetDesc();
                    if (sd.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && od.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                        sd.Width==extent.rw && sd.Height==extent.rh && od.Width==extent.ow && od.Height==extent.oh &&
                        typed(sd.Format)==typed(od.Format)) {
                        if(learned.input_is_last_draw){
                            std::lock_guard<std::mutex> lock(g_trace.m);
                            if(g_trace.learned.same_step(learned))g_trace.note_input(chosen);
                        }
                        c->input=chosen;c->dest=learned.output;c->separate_reader=learned.separate_reader;
                        g_nb.st_candidates.fetch_add(1,std::memory_order_relaxed);
                        g_nb.st_late_inline.fetch_add(1,std::memory_order_relaxed);
                        return {na::observe::ShaderAction::Forward,c};
                    }
                }
            }
            return stage_late(l,std::move(op),learned,scene,depth);
        }

        const na::observe::OperationDescriptor* input=nullptr;
        const na::observe::OperationDescriptor* output=nullptr;
        // Same rule as trace_analyze (pick_scene_input): the unique render-size
        // input through one view, any other 2D input smaller (auxiliary).
        std::vector<TraceIo> srvs; std::vector<const na::observe::OperationDescriptor*> srv_of;
        for (const auto& d:op.descriptors) {
            if (!d.used || !d.resource) continue;
            const auto desc=d.resource->GetDesc();
            if (d.view.kind==NA_DESC_SRV && desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                const auto& s=d.view.srv;
                srvs.push_back(trace_view(d.resource.Get(),d.view.resource,d.view.explicit_view?uint32_t(s.Format):uint32_t(desc.Format),
                    !d.view.explicit_view || (s.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D && !s.Texture2D.MostDetailedMip &&
                        !s.Texture2D.PlaneSlice && s.Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING),'s'));
                srv_of.push_back(&d);
            } else if (d.view.kind==NA_DESC_UAV) {
                if (output) return {};
                output=&d;
            }
        }
        const auto pick=pick_scene_input(srvs,extent.rw,extent.rh,extent.ow,extent.oh);
        if (!pick.ok) {
            if (late_eligible) return stage_late(l,std::move(op),learned,scene,depth);
            native_reject(g_nb.st_ambiguous,pick.why); return {};
        }
        input=srv_of[pick.at];
        if (pick.aux) g_nb.st_aux.fetch_add(1,std::memory_order_relaxed); // observed at record time, whichever route delivers
        if (!input || !output || input->view.resource!=learned.input || output->view.resource!=learned.output) {
            if (late_eligible) return stage_late(l,std::move(op),learned,scene,depth,pick.aux!=0);
            native_reject(g_nb.st_no_input,"The learned upscale step reads or writes other images than learned.");
            return {};
        }
        const auto& srv=input->view.srv;
        const auto& uav=output->view.uav;
        const auto in_desc=input->resource->GetDesc(), out_desc=output->resource->GetDesc();
        const auto in=trace_view(input->resource.Get(),learned.input,
            input->view.explicit_view?uint32_t(srv.Format):uint32_t(in_desc.Format),
            !input->view.explicit_view || (srv.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D &&
                !srv.Texture2D.MostDetailedMip && !srv.Texture2D.PlaneSlice &&
                srv.Shader4ComponentMapping==D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING));
        const auto out=trace_view(output->resource.Get(),learned.output,
            output->view.explicit_view?uint32_t(uav.Format):uint32_t(out_desc.Format),
            !output->view.explicit_view || (uav.ViewDimension==D3D12_UAV_DIMENSION_TEXTURE2D &&
                !uav.Texture2D.MipSlice && !uav.Texture2D.PlaneSlice));
        if (!in.whole || !out.whole || in.vfmt!=learned.in_view || out.vfmt!=learned.out_view ||
            in.w!=extent.rw || in.h!=extent.rh || out.w!=extent.ow || out.h!=extent.oh ||
            typed(in_desc.Format)!=typed(out_desc.Format)) {
            native_reject(g_nb.st_no_input,"The learned upscale step's views changed size or format.");
            return {};
        }
        // Inline needs an established producer (this list, or a submitted recording) before the
        // dispatch is appended; otherwise the list-boundary route, decided here before the
        // operation (the team audit items 1, 5).
        SceneInput producer;
        if (!na::observe::ListRendersTo(l,scene,depth)) {
            bool producer_ok=false;
            {
                std::lock_guard<std::mutex> lock(g.m);
                if (const auto* p=pick_producer_locked(scene,depth,g.queue.Get(),nullptr,0,0)) {
                    producer=*p;producer_ok=true;
                }
            }
            if (!producer_ok) { g_nb.st_late_no_producer.fetch_add(1,std::memory_order_relaxed); return stage_late(l,std::move(op),learned,scene,depth,pick.aux!=0); }
        }
        auto c=std::make_shared<Candidate>();
        c->producer=std::move(producer);
        c->color=scene;
        c->depth=depth;
        c->recording=op.recording;
        c->source=input->resource;
        c->guide.Attach(na::observe::AcquireResource(depth));
        c->input=in.id;
        c->separate_reader=learned.separate_reader;
        c->dest=out.id;
        c->target=output->resource;
        if (!c->guide) return {};
        g_nb.st_candidates.fetch_add(1,std::memory_order_relaxed);
        return {na::observe::ShaderAction::Forward,c};
    }
    // The copy points of the HUD-free picture (Frame Generation, Neural Rendering). They belong to the game's interface draws,
    // so they are the same whether or not the screen discovery is reading the frame.
    static void live_hud_draw(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call) noexcept {
        if(const int64_t k=g_live_snapshot_k.load(std::memory_order_relaxed);k>=0 && call.kind!=na::observe::ShaderKind::Dispatch && live_fg_on()){
            na_object_id rt=0,ds=0; // hudfree/snapshot-before-interface: the first interface draw on the shown picture takes the HUD-free copy
            if(na::observe::ListCurrentTargets(l,&rt,&ds)&&rt)live_hud_count_draw(l,call,uint64_t(rt),k);
        }
        if(const uint64_t pass=g_live_pass.load(std::memory_order_relaxed);pass && call.kind==na::observe::ShaderKind::Dispatch && live_fg_on() &&
           uint64_t(na::observe::ListPipelineId(l))==pass)live_hud_before_pass(l);
        if(const uint64_t sheet=g_hud_sheet_id.load(std::memory_order_relaxed);sheet && call.kind!=na::observe::ShaderKind::Dispatch){
            // The sheet's first HUD draw in a recording takes the pre-HUD copy; with live Frame
            // Generation, the draw into a shown picture is the final draw, run once more per recording.
            na_object_id rt=0,ds=0;
            if(na::observe::ListCurrentTargets(l,&rt,&ds)&&rt){
                if(uint64_t(rt)==sheet){hud_sheet_grab(l,sheet);full_hud12::Draw(l,call);} // after its copy point, at the screen's size too
                else if(live_fg_on()){
                    bool shown=false;
                    {std::lock_guard<std::mutex> hud_lock(g_live_hud.m);shown=g_live_hud.learned&&live_hud_is_shown(uint64_t(rt));}
                    if(shown)live_hud_redraw(l,call,sheet,uint64_t(rt));
                }
            }
        }
    }
public:
    na::observe::ShaderScope Before(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call) noexcept override {
        gliding12::Ask(l, call);
        auto scope = before_native(l, call);
        // After everything above (an inline DLAA for this operation is recorded first): the game's temporal pass, left
        // out when DLAA's picture stands in for it.
        if (scope.action == na::observe::ShaderAction::Forward && !scope.state && taa12_before_pass(l, call))
            scope.action = na::observe::ShaderAction::Replaced;
        if (scope.action == na::observe::ShaderAction::Forward && !scope.state) late_overlays12::Before(l, call, scope);
        if (scope.action == na::observe::ShaderAction::Forward && !scope.state) gliding12::Move(l);
        return scope;
    }
    na::observe::ShaderScope before_native(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call) noexcept {
        const bool reduced = g_native_reduced.load(std::memory_order_relaxed);
        const bool discover = g_native_discovery.load(std::memory_order_relaxed) && native_discovery_enabled();
        if(!reduced && !discover){
            if(g_capture_frame_record.load(std::memory_order_relaxed) && g_trace.armed.load(std::memory_order_relaxed)){try{trace_op(l,call);}catch(...){}}
            live_hud_draw(l,call);
            t_native_hint=nullptr;return {};}
        try{
            if (discover && !reduced) {
                auto scope = discovered(l, call); // DLAA first: the HUD-free picture must carry it
                live_hud_draw(l, call);
                return scope;
            }
            if(g_trace.armed.load(std::memory_order_relaxed))trace_op(l,call);
            else if(!g_trace.learned_pso.load(std::memory_order_relaxed))trace_present_writer(l,call);
            if (g_trace.learned_pso.load(std::memory_order_acquire)) return stretch(l,call);
            if (g_trace.provisional_pso.load(std::memory_order_acquire)) { auto v=verify_step(l,call); if (v.state) return v; }
            auto r=hinted(l,call);
            return r;
        }catch(...){return {};}
    }
    void Unseen(ID3D12GraphicsCommandList* l) noexcept override { late_overlays12::Unseen(l); }
    void DepthClearing(ID3D12GraphicsCommandList* l, uint64_t depth, uint32_t flags, bool before) noexcept override { late_overlays12::Clearing(l, depth, flags, before); }
    bool IdleForDraw(uint64_t pipeline) noexcept override {
        if(!late_overlays12::Idle(pipeline)||!gliding12::Idle(pipeline))return false;
        // Before() with none of its readers awake: no picture being traced, no interface copy wanted, and this is not
        // one of the passes DLAA is tied to, the game's own temporal pass among them (taa12_before_pass).
        if(g_native_reduced.load(std::memory_order_relaxed)||g_trace.armed.load(std::memory_order_relaxed)||
           g_live_snapshot_k.load(std::memory_order_relaxed)>=0||g_hud_sheet_id.load(std::memory_order_relaxed))return false;
        if(g_taa12_met.load(std::memory_order_relaxed)&&
           (pipeline==g_taa12_pass.load(std::memory_order_relaxed)||t_taa12_pending.list||t_taa12_now.list))return false;
        return pipeline&&pipeline!=g_trace.active_lighting.load(std::memory_order_acquire)&&
               pipeline!=g_trace.provisional_pso.load(std::memory_order_acquire)&&pipeline!=g_trace.learned_pso.load(std::memory_order_acquire);
    }
    na::observe::ShaderScope discovered(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call){
        if (g_trace.armed.load(std::memory_order_relaxed)) trace_op(l, call);
        if (g_trace.active_lighting.load(std::memory_order_acquire)) {
            auto match = verify_step(l, call, true, true);
            auto c = std::static_pointer_cast<Candidate>(match.state);
            if (c) {
                c->native_dlaa = true;
                c->source.Attach(na::observe::AcquireResource(c->crossing.input));
                c->guide.Attach(na::observe::AcquireResource(c->depth));
                if (c->source && c->guide) reconstruct(l, c, nullptr, nullptr);
            }
            return {};
        }
        if (g_trace.provisional_pso.load(std::memory_order_acquire)) {
            auto match = verify_step(l, call);
            if (match.state) return match;
        }
        if (g_trace.learned_pso.load(std::memory_order_acquire)) {
            auto match = verify_step(l, call, true);
            auto c = std::static_pointer_cast<Candidate>(match.state);
            if (c) {
                c->native_dlaa = true;
                c->source.Attach(na::observe::AcquireResource(c->color));
                c->guide.Attach(na::observe::AcquireResource(c->depth));
                if (c->source && c->guide) reconstruct(l, c, nullptr, nullptr);
            }
            return {};
        }
        return {};
    }
    na::observe::ShaderScope hinted(ID3D12GraphicsCommandList* l,na::observe::ShaderCall& call){
        if(t_native_hint!=l||!t_native_budget)return {};
        try {
            if(na::observe::ListRecording(l)!=t_native_recording){t_native_hint=nullptr;return {};} // a reused list: stale hint
            --t_native_budget;g_nb.examined.fetch_add(1,std::memory_order_relaxed);
            const bool compute=call.kind==na::observe::ShaderKind::Dispatch;
            na::observe::NativeOperation op;const char* why=nullptr;
            if(!na::observe::ListNativeOperation(l,compute,op,&why)){native_reject(g_nb.snapshot,why?why:"The operation's bindings could not be read.");return {};}
            // This exact operation must read the scene colour (a later draw
            // that merely inherits the bind but samples something else is not
            // the upscale pass, and must not consume the hint either).
            bool reads=false;
            for(const auto& d:op.descriptors)reads|=d.used&&d.view.kind==NA_DESC_SRV&&d.view.resource==t_native_color;
            if(!reads){native_reject(g_nb.not_reading,"An operation after the scene bind does not read the scene colour.");return {};}
            NativeExtent extent;{std::lock_guard<std::mutex> lock(g_up_m);extent=g_native_extent;}
            auto c=std::make_shared<Candidate>();c->color=t_native_color;c->depth=t_native_depth;c->recording=op.recording;
            c->source.Attach(na::observe::AcquireResource(c->color));c->guide.Attach(na::observe::AcquireResource(c->depth));
            if(!c->source||!c->guide){native_reject(g_nb.snapshot,"The scene colour or depth has retired.");return {};}
            const auto source=c->source->GetDesc();
            {std::lock_guard<std::mutex> lock(g_nb.m);g_nb.src_w=uint32_t(source.Width);g_nb.src_h=source.Height;g_nb.src_fmt=uint32_t(source.Format);}
            if(source.Width!=extent.rw||source.Height!=extent.rh||source.DepthOrArraySize!=1||source.MipLevels!=1||source.SampleDesc.Count!=1){
                // Logged with the sizes: an engine that renders a sub-rectangle
                // of a full allocation shows up here (see the audit document).
                native_reject(g_nb.source_size,"The scene colour is not exactly the game's reported scene size.");return {};
            }
            uint32_t full_seen=0;
            const auto match=[&](const na::observe::OperationDescriptor& d){
                if(!d.resource||d.view.resource==c->color||!d.used)return;
                const auto target=d.resource->GetDesc();
                if(target.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||target.Width!=extent.ow||target.Height!=extent.oh)return;
                ++full_seen;{std::lock_guard<std::mutex> lock(g_nb.m);g_nb.seen_w=uint32_t(target.Width);g_nb.seen_h=target.Height;g_nb.seen_fmt=uint32_t(target.Format);}
                if(target.SampleDesc.Count!=1||target.DepthOrArraySize!=1||target.MipLevels!=1)return;
                if(typed(target.Format)!=typed(source.Format)){
                    if(c->other&&c->other!=d.view.resource)c->other=~0ull;else{c->other=d.view.resource;c->other_target=d.resource;}
                    return;
                }
                if(c->dest&&c->dest!=d.view.resource){c->dest=~0ull;return;}
                c->dest=d.view.resource;c->target=d.resource;
            };
            if(compute){for(const auto& d:op.descriptors)if(d.view.kind==NA_DESC_UAV)match(d);}
            else {
                na::observe::DrawInfo draw;
                // Several render targets are allowed (an upscale pass that also
                // writes history/luminance): exactly one full-output target of
                // the scene's format must exist, and nothing may be blended.
                if(!na::observe::ListDrawState(l,draw)||!draw.pipeline_known||draw.depth_enable!=0||draw.rt_count<1||draw.blend_mask!=0){
                    native_reject(g_nb.draw_state,"The pass reading the scene uses depth, blending or unknown pipeline state.");return {};}
                if(op.viewports.empty()||op.viewports[0].TopLeftX!=0||op.viewports[0].TopLeftY!=0||
                   op.viewports[0].Width!=float(extent.ow)||op.viewports[0].Height!=float(extent.oh)){
                    native_reject(g_nb.viewport,"The pass reading the scene does not cover the full output.");return {};}
                for(const auto& sc:op.scissors)if(sc.left>0||sc.top>0||sc.right<LONG(extent.ow)||sc.bottom<LONG(extent.oh)){
                    native_reject(g_nb.viewport,"The pass reading the scene is clipped to part of the output.");return {};}
                for(const auto& d:op.colors)match(d);
            }
            if(c->dest==~0ull){native_reject(g_nb.ambiguous,"The pass writes several full-size targets of the scene format.");return {};}
            if(!c->dest&&!compute&&c->other&&c->other!=~0ull){
                // F10: DLSS first, into a private full-size HDR image; the game's
                // own tone-map/upscale draw then reads that image (normalized UVs).
                const char* redirect_why=nullptr;
                if(reconstruct(l,c,&op,&redirect_why)){
                    t_native_hint=nullptr;g_nb.candidates.fetch_add(1,std::memory_order_relaxed);g_nb.redirected.fetch_add(1,std::memory_order_relaxed);
                    c->rebound=true;return {na::observe::ShaderAction::Forward,c};
                }
                native_reject(g_nb.redirect_failed,redirect_why?redirect_why:"The tone-mapping upscale pass could not be redirected to the DLSS image.");return {};
            }
            if(!c->dest){native_reject(g_nb.no_destination,full_seen?"The full-size output of the pass has another format than the scene (for example after tone mapping).":
                "The pass reading the scene writes nothing at full output size.");return {};}
            t_native_hint=nullptr;g_nb.candidates.fetch_add(1,std::memory_order_relaxed);
            return {na::observe::ShaderAction::Forward,c};
        }catch(...){return {};}
    }
    // The provisional crossing's dispatch (exact pipeline, groups, input and output):
    // after it runs, the screen probe marks the game's own image (no DLSS).
    na::observe::ShaderScope verify_step(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call,
                                        bool learned=false, bool rotating=false){
        const bool dispatch=call.kind==na::observe::ShaderKind::Dispatch;
        if (call.indirect || l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
        const uint64_t pso = (rotating ? g_trace.active_lighting :
            learned ? g_trace.learned_pso : g_trace.provisional_pso).load(std::memory_order_acquire);
        if (!pso || na::observe::ListPipelineId(l)!=pso) return {};
        NativeCrossing p, peer;
        {
            std::lock_guard<std::mutex> lock(g_trace.m);
            p = rotating ? g_trace.lighting[0] : learned ? g_trace.learned : g_trace.provisional;
            if (rotating) peer = g_trace.lighting[1];
        }
        if (rotating && !p.lighting_pair(peer)) return {};
        if (p.native_depth) {
            uint64_t color = 0, depth = 0;
            if (learned) na::observe::GetLiveSelection(&depth, &color);
            else na::observe::GetScreenSelection(&depth, &color);
            if (p.scene != color || p.native_depth != depth || !na::observe::ListStateRestorable(l) ||
                na::observe::ListPredication(l, nullptr, nullptr, nullptr)) return {};
        }
        const auto refuse=[&](const char* why){native_reject(g_nb.st_gated,why);return na::observe::ShaderScope{};};
        if (p.pso!=pso || dispatch!=(p.gx!=0) || (dispatch && (call.args[0]!=p.gx || call.args[1]!=p.gy || call.args[2]!=p.gz))) return refuse("Screen check: the provisional step ran with other groups than traced.");
        na::observe::NativeOperation op;const char* why=nullptr;
        if (!na::observe::ListNativeOperation(l,dispatch,op,&why,true) || !op.reflection_complete) return refuse(why?why:"Screen check: the provisional step's bindings could not be read.");
        std::vector<TraceIo> srvs;const na::observe::OperationDescriptor* output=nullptr;
        for (const auto& d:op.descriptors) {
            if (!d.used || !d.resource) continue;
            const auto desc=d.resource->GetDesc();
            if (d.view.kind==NA_DESC_SRV && desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D)
                srvs.push_back(trace_view(d.resource.Get(),d.view.resource,d.view.explicit_view?uint32_t(d.view.srv.Format):uint32_t(desc.Format),true,'s'));
            else if (d.view.kind==NA_DESC_UAV) { if (output) return refuse("Screen check: the provisional step writes two images."); output=&d; }
        }
        const auto pick=pick_scene_input(srvs,p.rw,p.rh,p.ow,p.oh);
        if (!pick.ok) return refuse(pick.why);
        if (rotating && srvs[pick.at].id == peer.input) p = peer;
        // A draw may write the full-size image as its render target instead of a UAV.
        bool rt=false;
        if (!output && !dispatch && op.colors.size()==1 && op.colors[0].resource && op.colors[0].view.resource==p.output) { output=&op.colors[0]; rt=true; }
        if (srvs[pick.at].id!=p.input || !output || output->view.resource!=p.output) return refuse("Screen check: the provisional step reads or writes other images than traced.");
        auto c=std::make_shared<Candidate>();
        if (p.native_depth) {
            TraceOp actual;
            trace_fill_io(op, actual);
            const auto input = pick_scene_input(actual.in, p.rw, p.rh, p.ow, p.oh);
            if (!input.ok || actual.in[input.at].vfmt != p.in_view || op.heap_indexing ||
                actual.out.size() != 1 || !actual.out.front().whole ||
                actual.out.front().vfmt != p.out_view ||
                (rt && (op.depth.resource || op.viewports.size() != 1 || op.scissors.size() != 1))) return {};
            const auto expected = rt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            uint32_t state = 0;
            if (na::observe::ListStateSub(l, p.output, 0, &state) != na::observe::StateLookup::Known ||
                !(state & expected)) return {};
            c->color = p.scene;
            c->depth = p.native_depth;
            c->recording = op.recording;
        }
        c->verify=!learned;c->verify_rt=rt;c->crossing=p;c->target=output->resource;c->dest=p.output;
        if (rotating) c->lighting_reader = std::make_shared<na::observe::NativeOperation>(std::move(op));
        return {na::observe::ShaderAction::Forward,c};
    }    void After(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call,na::observe::ShaderScope& scope) noexcept override {
        gliding12::After(l);
        if (late_overlays12::After(l, call, scope)) return;
        taa12_after_pass(l);
        auto c=std::static_pointer_cast<Candidate>(scope.state);if(!c)return;
        if(c->late){
            // The dispatch is recorded now: from here on any further work in this recording
            // removes the list boundary DLSS needs (checked again at submission).
            try{
                std::lock_guard<std::mutex> lock(g.m);
                auto& w=g.native_deferred;
                if(w.late&&w.list==na::observe::IdOf(l)&&w.recording==c->recording&&w.frame==g.frame&&!na::observe::ListWorkTailUnchanged(l,true)){
                    native_reject(g_nb.after_skipped,"The upscale step's recording cannot be watched for a list boundary.");
                    w={};
                }
            }catch(...){}
            return;
        }
        if(c->verify){
            if (c->crossing.native_depth && (!g_native_discovery.load(std::memory_order_relaxed) || !native_discovery_enabled())) return;
            try{
                uint64_t frame;
                { std::lock_guard<std::mutex> lock(g.m); frame = g.frame; }
                if(probe_verify_mark(l,c->target.Get(),c->crossing.out_view,frame,c->crossing,c->verify_rt)&&!na::observe::RestoreListState(l)){
                    std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: the screen probe could not restore game state.");
                }
            }catch(...){}
            return;
        }
        if(c->rebound){ // the redirected draw ran: give the game its own heaps and tables back
            if(!na::observe::RestoreListState(l)){std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: the redirected upscale pass could not restore game state.");}
            return;
        }
        g.q_dry_hit.store(false,std::memory_order_relaxed);
        const bool delivered=reconstruct(l,c,nullptr,nullptr);
        if(c->input) {
            if(delivered) g_nb.st_recorded.fetch_add(1,std::memory_order_relaxed);
            else if(g.q_dry_hit.load(std::memory_order_relaxed)) g_nb.q_warmup.fetch_add(1,std::memory_order_relaxed);
            else g_nb.st_failed.fetch_add(1,std::memory_order_relaxed);
        }
    }
    // Records DLSS for this frame at the native upscale pass. op==nullptr: into
    // the pass's own same-format destination, after it. op!=nullptr (F10): into
    // the private full-size image, before the pass, which is then rebound.
    bool reconstruct(ID3D12GraphicsCommandList* l,const std::shared_ptr<Candidate>& c,const na::observe::NativeOperation* op,const char** out_why) noexcept {
        try {
            std::lock_guard<std::mutex> lock(g.m);
            const auto skip=[&](const char* why){native_reject(g_nb.after_skipped,why);if(out_why)*out_why=why;};
            if(c->input&&!op)g_nb.q_entered.fetch_add(1,std::memory_order_relaxed);
            if(g.latched||Paused()||!g.device||!g.dlss_ready){skip("DLSS is not ready (paused, stopped or still starting).");return false;}
            if(g.inl.valid||g.submitted_frame==g.frame){if(out_why)*out_why="This frame already has its DLSS.";return false;}
            if(na::observe::ListRecording(l)!=c->recording||!na::observe::ListStateRestorable(l)){skip("The game's state at the upscale pass cannot be restored.");return false;}
            uint64_t depth=0,color=0;na::observe::GetLiveSelection(&depth,&color);
            if(color!=c->color||depth!=c->depth){skip("The scene selection changed during the frame.");return false;}
            const bool rotating = c->native_dlaa && c->crossing.light_peer;
            if (rotating && (!g.placement_trial.UsesCandidate() || g.placement_lighting != c->crossing.pso ||
                !g.placement_trial.Matches({color, depth, g.router.Current().history_generation,
                                            na::observe::LiveSelectionVersion(), g.placement_lighting})))
                return false;
            const uint64_t render_color = rotating ? c->crossing.input : color;
            ID3D12CommandList* one[]{l};SceneInput saved;
            const bool local=na::observe::ListRendersTo(l,render_color,depth);
            if(!local){
                // Inline work depends on the producer's GPU work, so the producer must already
                // be ordered before this list: submitted. A closed, unsubmitted one is not
                // accepted here (recorded commands cannot be cancelled by a later order check);
                // such a frame goes to the list-boundary route from stretch() instead.
                const auto* p=c->input ? &c->producer :
                    pick_producer_locked(render_color,depth,g.queue.Get(),nullptr,0,0,/*allow_unsubmitted=*/!c->native_dlaa);
                if (c->native_dlaa && p && (p->frame != g.frame || !p->native_origin.SubmissionOrder(g.queue.Get()))) p = nullptr;
                if(c->input) {
                    const auto order=p->native_origin.SubmissionOrder(g.queue.Get());
                    if(!p->native_origin || p->color!=color || p->depth!=depth || !p->native_origin.Ready(g.queue.Get()) ||
                       (order?order<=g.consumed_native_order:p->native_serial<=g.consumed_foreign_native_source))p=nullptr;
                }
                if(!p){skip(c->input?"No submitted scene producer matches this upscale step.":"No unused executable or submitted scene producer matches this upscale pass.");return false;}
                saved=*p;
            }
            // Stretch finder: DLSS reads the step's own render-size input (already
            // post-processed); camera, depth and producer stay the scene's.
            SceneInput staged;
            const uint64_t in_id=c->input?c->input:render_color;
            if(c->input){
                if(local){
                    staged.frame=g.frame;staged.depth=depth;
                    staged.native_viewport = na::observe::ListSceneViewportJitter(l, depth);
                    uint32_t cs=0;
                    if(!na::observe::ListSceneSubresource(l,color,depth,&cs,&staged.depth_sub)){skip("The scene's depth view in this recording cannot be placed.");return false;}
                    staged.has_camera=find_camera(one,0,depth,&staged.vp,&staged.reversed,&staged.interlopers);staged.judged=true;
                    staged.injected=g_injected;staged.jitter[0]=g_injected?g.jit.px[0]:0;staged.jitter[1]=g_injected?g.jit.px[1]:0;
                }else staged=saved; // an established (submitted) producer, see pick_producer_locked
                staged.color=c->input;staged.color_sub=0;staged.late_input=c->late_input;
                if (staged.native_depth_snapshot) staged.depth_sub=0;
                staged.require_current_states=true;
                if(!uav_store(typed(c->source->GetDesc().Format))){skip("The upscale step's input format cannot be written by DLSS.");return false;}
                // Every check before GPU work passed: this frame could deliver. Written only
                // once that has held for g_quality_warmup consecutive frames.
                g.q_ok_frame.store(g.frame,std::memory_order_relaxed);
                if(g.q_run<g_quality_warmup){g.q_dry_hit.store(true,std::memory_order_relaxed);if(out_why)*out_why="Quality is warming up: waiting for consecutive frames that can deliver.";return false;}
            }
            if(local&&(!g.inline_camera_submitted||(g.jit.valid&&g.jit.applied)))jitter_batch(one,1);
            g.inline_sample_locked=true;
            const uint32_t slot=g.slot;PendingHistory pending;ID3D12GraphicsCommandList* out=nullptr;bool touched=false;
            if (c->native_dlaa) pending.referee_boundary = c->crossing.pso;
            pending.screen_region = c->native_dlaa && c->crossing.screen_region();
            if (rotating) {
                pending.referee_handoff = true;
                pending.referee_logical_color = color;
                pending.referee_lighting_reader = c->lighting_reader;
            }
            auto owned=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();owned->reserve(16);
            *owned={c->source,c->guide,c->target};
            auto lease=na::recordings::RetainRecording(l,owned);if(!lease)return false;
            if(c->late_input && !na::recordings::RetainRecording(l,c->late_input))return false;
            if (staged.native_depth_snapshot) {
                owned->push_back(staged.native_depth_snapshot);
                for (auto& snapshot:snapshots_) if (snapshot.texture.Get()==staged.native_depth_snapshot.Get()) snapshot.reader=lease;
            }
            UpscaleTarget previous;
            UpscaleTarget target{c->dest,c->sub,0,0};
            target.require_delivery=true;
            if (c->native_dlaa) target = {}; // write native-size DLAA back before the game's real reader
            if(op){
                const auto sd=c->source->GetDesc();const auto od=c->other_target->GetDesc();
                const DXGI_FORMAT f=typed(sd.Format);
                if(!ensure_full(uint32_t(od.Width),od.Height,f)){skip("The private full-size DLSS image could not be created.");return false;}
                owned->push_back(full_.tex);
                target={0,0,0,0,full_.tex.Get(),uint32_t(D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),true};
            }
            // The team 697b223: the redirect is prepared (and can fail) BEFORE DLSS is
            // recorded, so a failure leaves the game's pass and history untouched.
            Prepared prepared;
            if(op){
                const char* why=nullptr;
                if(!prepare(l,*op,in_id,full_.tex.Get(),full_.f,owned,prepared,&why)){
                    native_reject(g_nb.redirect_failed,why?why:"The upscale pass could not be prepared for the DLSS image.");
                    if(out_why)*out_why=why?why:"The upscale pass could not be prepared for the DLSS image.";
                    return false;
                }
            }
            {std::lock_guard<std::mutex> up(g_up_m);previous=g_up;g_up=target;}
            struct RestoreTarget{UpscaleTarget old;~RestoreTarget(){std::lock_guard<std::mutex> up(g_up_m);g_up=old;}} restore_target{previous};
            const bool ok=record(one,0,depth,in_id,&out,pending,l,&touched,c->input?&staged:local?nullptr:&saved);
            if(!local){pending.native_source=saved.native_origin;pending.native_source_serial=saved.native_serial;}
            pending.native_delivery=ok;
            // The same existing recording lease handles submit, Reset/discard,
            // pooled-list reuse and completion. Include resources allocated by
            // record() even when it only recorded a partial failed attempt.
            if(touched){
                // Appended, never replaced: the prepared tables' resources stay owned too.
                for(const auto& r:{c->source,c->guide,c->target,g.color_in,g.depth32,g.motion,g.output,g.sharp,g.provenance,g.jshift})if(r)owned->push_back(r);
                g_fold.pass.ForEachResource([&](const ComPtr<ID3D12Resource>& r){owned->push_back(r);});
                if(op)owned->push_back(full_.tex); // The team 697b223: the private image lives as long as the recording
                if(c->late_input && g.slots[slot].late_input_buffer.resource)owned->push_back(g.slots[slot].late_input_buffer.resource);
                g.slots[slot].native_scale_use=lease;
            }
            // Delivery probe (diagnostic sessions only): after the write-back into the
            // game's target, before its own later work; game state restored below.
            if(ok&&c->input&&!op&&c->target){
                uint32_t view=0;{std::lock_guard<std::mutex> t(g_trace.m);view=g_trace.learned.out_view;}
                if(probe_mark(l,c->target.Get(),view,g.frame))touched=true;
            }
            if(touched&&!na::observe::RestoreListState(l)){g.latched=true;reason("Stopped: native-scale pass could not restore game state.");return false;}
            if(!ok){na::capture::j2::Discard(pending.capture,true);++g.stats.inline_record_failed;
                if(c->input&&!op){g_nb.q_failed.fetch_add(1,std::memory_order_relaxed);std::lock_guard<std::mutex> nb(g_nb.m);native_refusal_locked(g.stats.reason);}
                g_nb.record_failed.fetch_add(1,std::memory_order_relaxed);
                {std::lock_guard<std::mutex> nb(g_nb.m);std::snprintf(g_nb.reason,sizeof g_nb.reason,"DLSS recording at the upscale pass failed: %s",g.stats.reason);}
                if(out_why)*out_why="DLSS recording at the upscale pass failed.";
                return false;}
            g.inl_redirected=false;
            if(op){
                // DLSS wrote the private image (left in ALL_SHADER_RESOURCE); the
                // game's own pass now reads it through the prepared tables.
                {std::lock_guard<std::mutex> ring_lock(ring_m_);apply(l,*op,prepared);}
                g.inl_redirected=true;
            }
            g_nb.recorded.fetch_add(1,std::memory_order_relaxed);

            {std::lock_guard<std::mutex> nb(g_nb.m);std::snprintf(g_nb.reason,sizeof g_nb.reason,"%s",c->input?"DLSS reconstructs at the game's own upscale step (its render-size input).":"DLSS reconstructs at the game's own upscale pass.");}
            g.slot=(slot+1)%kRing;g.inl.list=l;g.inl.rec=c->recording;g.inl.frame=g.frame;g.inl.slot=slot;
            g.inl.writes=na::observe::ListInsertionDecision(l,render_color).writes;g.inl.color=render_color;g.inl.history=pending;g.inl.boundary={};g.inl.valid=true;g.inl_frame=g.frame;
            g.inl.producer={};g.inl.producer_list=0;g.inl.producer_rec=0;
            if(!local){g.inl.producer=saved.native_origin;g.inl.producer_list=saved.native_list;g.inl.producer_rec=saved.native_recording;}
            g.inl.dest=c->dest;g.inl.dest_writes=c->dest?na::observe::ListInsertionDecision(l,c->dest).writes:0;
            ++g.stats.inline_recorded;g.inline_mode=true;
            return true;
        }catch(...){const bool restored=na::observe::RestoreListState(l);std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: native-scale recording failed.");
            if(restored)note_retryable_latch("native-scale recording failed");}
        return false;
    }
    void BeforeRenderPass(ID3D12GraphicsCommandList* l, RenderPassStart& p) noexcept override {
        handover_before_pass(l, p);
        uint64_t depth = 0, color = 0;
        na::observe::GetLiveSelection(&depth, &color);
        late_overlays12::PassBegins(l, color && std::find(p.rt, p.rt + p.n, color) != p.rt + p.n);
    }
    void AfterRenderPass(ID3D12GraphicsCommandList* l) noexcept override { taa12_after_pass(l); }
    void Closing(ID3D12GraphicsCommandList* l) noexcept override {
        late_overlays12::Closing(l);
        // What was still to be done after the game's temporal pass cannot be done any more: none of its pictures stay held
        // (a resolution change fails while anything holds the screen's).
        if (g_taa12_met.load(std::memory_order_relaxed) && (t_taa12_now.list || t_taa12_pending.list)) {
            const uint64_t id = uint64_t(na::observe::IdOf(l));
            if (t_taa12_now.list == id) t_taa12_now = {};
            if (t_taa12_pending.list == id) t_taa12_pending = {};
        }
        // DLAA at the game's temporal pass keeps the scene's recording too: the pass may be in a later list (taa12_fire).
        const bool taa_route = g_taa12_early.load(std::memory_order_relaxed);
        if ((!taa_route && !g_native_reduced.load(std::memory_order_relaxed) &&
             !(g_native_discovery.load(std::memory_order_relaxed) &&
               (g_trace.learned_pso.load(std::memory_order_relaxed) || g_trace.active_lighting.load(std::memory_order_relaxed)))) ||
            Paused()) return;
        try{
            uint64_t depth=0,color=0;na::observe::GetLiveSelection(&depth,&color);
            if(!color||!depth)return;
            uint64_t peer = 0;
            if (g_trace.active_lighting.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> trace_lock(g_trace.m);
                const auto& first = g_trace.lighting[0];
                if (first.scene == color && first.native_depth == depth && first.lighting_pair(g_trace.lighting[1]))
                    peer = first.input == color ? first.light_peer : first.input;
            }
            const bool selected_written = na::observe::ListRendersTo(l,color,depth);
            const bool peer_written = peer && na::observe::ListRendersTo(l,peer,depth);
            if (!selected_written && !peer_written) return;
            std::lock_guard<std::mutex> lock(g.m);ID3D12CommandList* one[]{l};
            if(g.latched||!g.device)return;
            // A merged recording already owns its reconstruction/history and
            // inputs. Publishing it again as an unused producer would permit
            // an unrelated later list to consume the same scene a second time.
            if(g.inl.valid&&g.inl.list==l&&g.inl.rec==na::observe::ListRecording(l))return;
            // No rendering or GPU readback at Close. Preserve the actual scene
            // camera/sample for a separate post-processing recording, using J1.
            if(!g.inline_camera_submitted||(g.jit.valid&&g.jit.applied))jitter_batch(one,1);
            // The game's shift is read from the scene's own list as it closes, so a pass recorded in a later list (before
            // any submission) has this frame's.
            if (taa_route && selected_written) {
                taa12_camera(one, 0, color);
                std::lock_guard<std::mutex> tl(g_taa12.m);
                g_taa12.ready_frame = g.frame;
            }
            if (peer_written) save_producer(l, peer, depth, false);
            if (selected_written) save_producer(l, color, depth, true);
        }catch(...){}
    }
    void save_producer(ID3D12GraphicsCommandList* l, uint64_t color, uint64_t depth, bool incumbent) {
            ID3D12CommandList* one[]{l};
            SceneInput saved;saved.frame=g.frame;saved.color=color;saved.depth=depth;
            saved.native_recording=na::observe::ListRecording(l);
            saved.native_list=na::observe::IdOf(l);
            saved.native_viewport = na::observe::ListSceneViewportJitter(l, depth);
            if(!saved.native_recording)return;
            if(!na::observe::ListSceneSubresource(l,color,depth,&saved.color_sub,&saved.depth_sub))return;
            const bool depth_known=na::observe::ListStateSub(l,depth,saved.depth_sub,&saved.depth_state)==na::observe::StateLookup::Known;
            saved.native_states=depth_known &&
                na::observe::ListStateSub(l,color,saved.color_sub,&saved.color_state)==na::observe::StateLookup::Known;
            saved.has_camera=find_camera(one,0,depth,&saved.vp,&saved.reversed,&saved.interlopers);
            saved.judged=true;
            saved.injected=g_injected;saved.jitter[0]=g_injected?g.jit.px[0]:0;saved.jitter[1]=g_injected?g.jit.px[1]:0;
            auto owner=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();
            ComPtr<ID3D12Resource> image,guide;image.Attach(na::observe::AcquireResource(color));guide.Attach(na::observe::AcquireResource(depth));
            if(!image||!guide)return;*owner={image,guide};
            saved.native_origin=na::recordings::RetainRecording(l,owner);if(!saved.native_origin)return;
            g_nb.snap_closes.fetch_add(1,std::memory_order_relaxed);
            if (depth_known) snapshot_depth(l,guide.Get(),saved,saved.depth_state,*owner);
            else g_nb.snap_depth_unknown.fetch_add(1,std::memory_order_relaxed);
            saved.native_serial=++g.next_native_source;

            if (incumbent) g.native_scene=saved;
            g.native_producers.push_back(std::move(saved));
            while(g.native_producers.size()>8)g.native_producers.pop_front();
    }
};
} // namespace

namespace dlaa12 {
void InstallScreenDiscovery() {
    KeepOperationRecords();
    na::observe::SetTextureTraceListener(trace_texture);
    na::observe::SetShaderOperationHook(na::observe::ShaderLane::Reconstruction, std::make_shared<NativeScaleHook>());
    g_screen_discovery_installed.store(true, std::memory_order_release);
}
} // namespace dlaa12

} // namespace na::j2
