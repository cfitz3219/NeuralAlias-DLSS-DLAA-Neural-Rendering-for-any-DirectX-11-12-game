// DLAA for DirectX 12 games: watching what the game does with the picture on its way to the screen, and proving that ours got there.
#include "host_dx12/j2/live_dlaa_parts.hpp"

namespace na::j2 {

namespace dlaa12 {
NativeTrace& g_trace=*new NativeTrace;
DeliveryProbe& g_probe=*new DeliveryProbe;
uint64_t g_last_fold_frame = ~uint64_t{0};
std::atomic<uint64_t> g_folded_nvidia_pairs{0}; // level pairs measured by NVIDIA's engine on the small picture
std::atomic<uint64_t> g_fold_delivered_frames{0};
} // namespace dlaa12

namespace {
uint32_t g_record_stage=0;
bool g_record_done=false; // the presenting thread's only
bool live_variant_active();
bool live_variant_active() { return g_hud_sheet_id.load(std::memory_order_acquire) != 0 || g_live_snapshot_k.load(std::memory_order_acquire) >= 0; }

// Present-time bookkeeping while the sheet is in use: the pictures the game presents, frames with
// no final draw or no sheet copy (menus, loading, cutscenes, a changed frame shape), relearning.
// Returns true when the learned shape no longer matches and must be learned again.
bool live_hud_present(uint64_t shown, uint64_t sheet_copies)
{
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    ++g_live_hud.presents;
    for (size_t i = 0; i < g_live_hud.retired.size();)
        if (g_live_hud.retired[i].second <= g_live_hud.presents) g_live_hud.retired.erase(g_live_hud.retired.begin() + static_cast<std::ptrdiff_t>(i)); else ++i;
    if (shown && !live_hud_is_shown(shown)) { g_live_hud.shown[2] = g_live_hud.shown[1]; g_live_hud.shown[1] = g_live_hud.shown[0]; g_live_hud.shown[0] = shown; }
    g_live_hud.retry.Observe(na::present::HudGameplayRequested(), g_live_hud.learn_after);
    if (!g_live_hud.learned) return false;
    if (g_live_hud.cover_drop) { // judged on the picture: not an interface. Real frames only; looked for again later.
        g_live_hud.cover_drop = false;
        na::present::NoteHudRelearn();
        g_live_hud.frames_without_copy = g_live_hud.frames_without_final = 0;
        g_live_hud.learned = 0;
        g_live_hud.variant = 0;
        g_live_hud.refused = false;
        g_live_hud.cover_barred_until.Set(g_live_hud.presents, 1800, GetTickCount64());
        g_live_hud.learn_after.Set(g_live_hud.presents, 600, GetTickCount64());
        snprintf(g_live_hud.verdict, sizeof g_live_hud.verdict, "No generated pictures: what was separated as interface covered most of the screen (%.0f%%), so it is not an interface; looked for again later",
                 double(g_live_hud.cover.last_share) * 100.0);
        snprintf(g_live_hud.method, sizeof g_live_hud.method, "none: HUD not separable, real frames only");
        return true;
    }
    const bool copied = sheet_copies != g_live_hud.copies_at_present;
    g_live_hud.copies_at_present = sheet_copies;
    const bool final_seen = g_live_hud.attempts_at_present != 0;
    g_live_hud.attempts_at_present = 0;
    g_live_hud.frames_without_copy = copied ? 0 : g_live_hud.frames_without_copy + 1;
    g_live_hud.frames_without_final = final_seen ? 0 : g_live_hud.frames_without_final + 1;
    if (!copied) live_hud_skip("no HUD was drawn on the learned sheet this frame (menu, loading or cutscene)");
    else if (!final_seen) live_hud_skip("the game's final draw into the shown picture was not seen this frame");
    const unsigned missing = g_live_hud.retry.playing ? 12u : 120u;
    if (g_live_hud.frames_without_copy >= missing || g_live_hud.frames_without_final >= missing) {
        const bool no_copy = g_live_hud.frames_without_copy >= missing;
        na::referee_ledger::EndHudSearch(g_live_hud.split, true);
        ++g_live_hud.relearns;
        na::present::NoteHudRelearn(); // the still-area steadying drops its frame pair
        na::eventlog::Emit("fg_hud", "relearning the HUD sheet (%llu): %s for %u frames in a row", static_cast<unsigned long long>(g_live_hud.relearns),
                           no_copy ? "nothing was drawn on the learned sheet" : "no final draw into the shown picture was seen", missing);
        g_live_hud.frames_without_copy = g_live_hud.frames_without_final = 0;
        g_live_hud.learned = 0;
        g_live_snapshot_k.store(-1, std::memory_order_release);
        g_live_hud.refused = false;
        g_live_hud.learn_after.Clear(g_live_hud.presents); // at once
        snprintf(g_live_hud.verdict, sizeof g_live_hud.verdict, "The HUD sheet is being learned again (the frame's shape changed).");
        return true;
    }
    return false;
}

constexpr uint64_t kTraceOps=60000;

// The draws recorded on this thread in a window of the game's-own-TAA observer (trace_op).
thread_local na::taa::DrawRun t_trace_run;

void trace_append(ID3D12GraphicsCommandList* l, TraceOp&& op)
{
    const auto key = std::make_pair(uint64_t(na::observe::IdOf(l)), na::observe::ListRecording(l));
    if (!key.first || !key.second) return;
    NativeExtent e;
    { std::lock_guard<std::mutex> lock(g_up_m); e=g_native_extent; }
    std::lock_guard<std::mutex> lock(g_trace.m);
    if (!g_trace.armed.load(std::memory_order_relaxed) || g_trace.ops >= kTraceOps) return;
    ++g_trace.ops;
    op.list=key.first; op.recording=key.second;
    // Whole output-size images: the candidates an inferred op can be shown to sample.
    if (!op.inferred) for (const auto& o : op.out)
        if (o.id && o.whole && o.w==e.ow && o.h==e.oh &&
            std::find(g_trace.full_ids.begin(),g_trace.full_ids.end(),o.id)==g_trace.full_ids.end()) {
            if (g_trace.full_ids.size()>=64) g_trace.full_ids.erase(g_trace.full_ids.begin());
            g_trace.full_ids.push_back(o.id);
        }
    g_trace.recs[key].push_back(std::move(op));
}

// An op whose bindings cannot be snapshotted even with the reflected registers
// (a runtime-indexed unbounded array, a missing typed view ...). Only a draw on a
// direct list is described: its bound render target, and as LEADS (binding 'l')
// the whole output-size images already seen written that this recording sampled
// somewhere. A lead is not proof the draw read it (6a48746): trace_analyze
// stops at such a writer and names it instead of walking through it.
bool trace_inferred(ID3D12GraphicsCommandList* l, TraceOp& t)
{
    if (l->GetType()!=D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    na_object_id rt=0, ds=0;
    if (!na::observe::ListCurrentTargets(l,&rt,&ds) || !rt) return false;
    ComPtr<ID3D12Resource> target;
    target.Attach(na::observe::AcquireResource(rt));
    if (!target) return false;
    t.inferred=true; t.direct=true; t.pso=na::observe::ListPipelineId(l);
    na::observe::DrawInfo d;
    if (na::observe::ListDrawState(l,d)) { t.blend=d.blend_mask!=0&&d.blend_mask!=NA_UNKNOWN_U32; t.depth=d.depth_enable==1; }
    t.preserves=t.blend||t.depth;
    t.out.push_back(trace_view(target.Get(),rt,uint32_t(target->GetDesc().Format),true,'r'));
    std::vector<uint64_t> ids;
    { std::lock_guard<std::mutex> lock(g_trace.m); ids=g_trace.full_ids; }
    for (const auto id : ids) {
        if (id==rt || !na::observe::ListSamplesTexture(l,id)) continue;
        ComPtr<ID3D12Resource> r;
        r.Attach(na::observe::AcquireResource(id));
        if (r) t.in.push_back(trace_view(r.Get(),id,uint32_t(r->GetDesc().Format),true,'l'));
    }
    return true;
}

void trace_note_inferred(const char* why, bool present)
{
    std::lock_guard<std::mutex> lock(g_trace.m);
    ++g_trace.inferred; if (present) ++g_trace.inferred_present;
    std::snprintf(g_trace.inferred_reason,sizeof g_trace.inferred_reason,"%s",why?why:"unknown");
}

// Submission: the table descriptors are final now (the game must have written them before
// ExecuteCommandLists). A changed slot replaces the record-time binding; the record-time
// view is kept for the frame dump.
void trace_refresh(TraceOp& t){
    if(!t.snap)return;
    ++g_trace.late_tabled;
    const uint32_t changed=na::observe::RefreshNativeOperation(*t.snap);
    if(changed){
        t.in_rec=t.in;t.out_rec=t.out;
        trace_fill_io(*t.snap,t);
        t.late=changed;++g_trace.late_ops;g_trace.late_total.fetch_add(1,std::memory_order_relaxed);
    }
    t.snap.reset();
}

int trace_describe(char* out,size_t n,const TraceOp& t){
    int k=t.transfer?std::snprintf(out,n,"[copy"):
        t.compute?std::snprintf(out,n,"[cs pso=%llu g=%u,%u,%u",(unsigned long long)t.pso,t.gx,t.gy,t.gz)
                   :std::snprintf(out,n,"[draw pso=%llu vp=%ux%u%s%s",(unsigned long long)t.pso,t.vw,t.vh,t.blend?" blend":"",t.depth?" depth":"");
    if(k<0 || size_t(k)>=n)return 0;size_t used=size_t(k);
    const int detail=std::snprintf(out+used,n-used," %s/%u",t.reflected?"exact":"table",t.descriptor_slots);
    if(detail>0)used=(std::min)(n-1,used+size_t(detail));
    const auto list=[&](const char* tag,const std::vector<TraceIo>& v){
        for(size_t i=0;i<v.size()&&i<4&&used+48<n;++i){
            const int m=std::snprintf(out+used,n-used," %s%c#%llu=%ux%u/%u(%u)",tag,v[i].binding?v[i].binding:'-',(unsigned long long)v[i].id,v[i].w,v[i].h,v[i].fmt,v[i].vfmt);
            if(m>0)used+=size_t(m);
        }
        if(v.size()>4&&used+12<n){const int m=std::snprintf(out+used,n-used," %s+%zu",tag,v.size()-4);if(m>0)used+=size_t(m);}
    };
    list("out",t.out);list("in",t.in);
    if(used+2<n){out[used++]=']';out[used]=0;}
    return int(used);
}

bool trace_same_color(uint32_t input, uint32_t output)
{
    return (output==DXGI_FORMAT_R8G8B8A8_UNORM &&
        (input==DXGI_FORMAT_R8G8B8A8_UNORM || input==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) ||
        (input==DXGI_FORMAT_R16G16B16A16_FLOAT && output==input);
}

// One complete traced frame, written once when the scene is first reduced and again
// whenever the J2 capture is armed (F8): every op in submission order with its list,
// recording, queue, type, pipeline, viewport/groups, blend/depth/preserves, reflection
// state and every input/output (id, size, format, view, binding), plus the lists that
// had no traced op. %LOCALAPPDATA%\NeuralAlias\captures\framedump-p<pid>\frame-<n>.txt
// (copied by the package's Results action). Read-only diagnostic.
bool g_initial_frame_dump_attempted = false;

bool g_dump_armed_seen = false;

void trace_dump_frame(ID3D12CommandQueue* queue,uint64_t presented,const NativeExtent& e,uint64_t frame_no)
{
    const auto& ops = g_trace.frame;
    uint64_t budget = 16 * 1024 + 128 * g_trace.untraced_lists.size();
    for (const auto& op : ops) {
        budget += 512 + 80 * (op.in.size() + op.out.size());
        if (op.late) budget += 80 * (op.in_rec.size() + op.out_rec.size());
        if (op.why) budget += std::strlen(op.why);
    }
    wchar_t base[MAX_PATH]{};
    if(!GetEnvironmentVariableW(L"LOCALAPPDATA",base,MAX_PATH))return;
    wchar_t dir[MAX_PATH]{};
    swprintf_s(dir,L"%s\\NeuralAlias\\captures\\framedump-p%lu",base,GetCurrentProcessId());
    wchar_t mid[MAX_PATH]{};swprintf_s(mid,L"%s\\NeuralAlias",base);CreateDirectoryW(mid,nullptr);
    swprintf_s(mid,L"%s\\NeuralAlias\\captures",base);CreateDirectoryW(mid,nullptr);
    const na::capture::CaptureWriteGuard guard(dir, budget, na::capture::CaptureWriteMode::TryOnly);
    if (!guard) return;
    CreateDirectoryW(dir,nullptr);
    wchar_t path[MAX_PATH]{};swprintf_s(path,L"%s\\frame-%llu.txt",dir,(unsigned long long)frame_no);
    FILE* fp=nullptr;if(_wfopen_s(&fp,path,L"wb")||!fp)return;
    std::fprintf(fp,"frame=%llu presented=#%llu queue=%p scene=%ux%u output=%ux%u ops=%zu traced_lists=%u untraced=%u late_ops=%u tabled_ops=%u\r\n",
        (unsigned long long)frame_no,(unsigned long long)presented,(void*)queue,e.rw,e.rh,e.ow,e.oh,ops.size(),g_trace.traced_lists,g_trace.untraced,
        g_trace.late_ops,g_trace.late_tabled);
    for(const auto& u:g_trace.untraced_lists)
        std::fprintf(fp,"untraced_list list=%llu rec=%llu type=%d queue_type=%d at=%zu\r\n",(unsigned long long)u.id,(unsigned long long)u.recording,u.type,u.queue_type,u.at);
    const auto io=[&](const char* tag,const std::vector<TraceIo>& v){
        for(const auto& x:v)std::fprintf(fp," %s%c#%llu=%ux%u/%u(%u)%s",tag,x.binding?x.binding:'-',(unsigned long long)x.id,x.w,x.h,x.fmt,x.vfmt,x.whole?"":"[part]");
    };
    for(size_t i=0;i<ops.size();++i){
        const auto& op=ops[i];
        std::fprintf(fp,"%zu list=%llu rec=%llu q=%s %s pso=%llu",i,(unsigned long long)op.list,(unsigned long long)op.recording,op.queue==queue?"present":"other",
            op.transfer?"copy":op.compute?"cs":op.pso?"draw":"clear",(unsigned long long)op.pso);
        if(op.compute)std::fprintf(fp," g=%u,%u,%u",op.gx,op.gy,op.gz);else if(op.pso)std::fprintf(fp," vp=%ux%u",op.vw,op.vh);
        std::fprintf(fp,"%s%s%s%s%s%s",op.blend?" blend":"",op.depth?" depth":"",op.preserves?" preserves":"",op.reflected?" reflected":" table",
            op.inferred?" inferred":"",op.heap_indexing?" heap_indexing":"");
        if(op.why)std::fprintf(fp," why=\"%s\"",op.why);
        io("out",op.out);io("in",op.in);
        std::fprintf(fp,"%s",op.out.end()!=std::find_if(op.out.begin(),op.out.end(),[&](const TraceIo& x){return x.id==presented;})?" <PRESENTED>":"");
        // Descriptors written by the game after this op was recorded: what the record-time
        // snapshot showed (the bindings above are the submission-time ones).
        if(op.late){std::fprintf(fp," late=%u record_time:[",op.late);io("out",op.out_rec);io("in",op.in_rec);std::fprintf(fp," ]");}
        std::fprintf(fp,"\r\n");
    }
    std::fclose(fp);
    na::eventlog::Emit("native_trace","frame dump written: frame=%llu ops=%zu (captures\\framedump-p%lu\\frame-%llu.txt)",
        (unsigned long long)frame_no,ops.size(),GetCurrentProcessId(),(unsigned long long)frame_no);
}

void trace_analyze(ID3D12CommandQueue* queue, uint64_t presented, bool sdr_present)
{
    NativeExtent e;
    { std::lock_guard<std::mutex> lock(g_up_m); e=g_native_extent; }
    if (g_trace.native_resolution) e = g_trace.discovery_extent;
    {   // Frame dump: the first trace of the session, and once per armed J2 capture (F8).
        const bool armed=na::capture::j2::Armed();
        if (!g_initial_frame_dump_attempted || (armed && !g_dump_armed_seen)) {
            g_initial_frame_dump_attempted = true;
            trace_dump_frame(queue, presented, e, g_trace.presents);
        }
        g_dump_armed_seen=armed;
    }
    uint64_t depth=0, scene=0;
    if (g_trace.native_resolution) na::observe::GetScreenSelection(&depth, &scene);
    else na::observe::GetLiveSelection(&depth, &scene);
    const auto& ops=g_trace.frame;
    auto* result=g_trace.result;
    const size_t capacity=sizeof g_trace.result;
    size_t used=0;
    const auto add=[&](const char* format,auto... args) {
        if (used+1>=capacity) return;
        const int n=std::snprintf(result+used,capacity-used,format,args...);
        if (n>0) used=(std::min)(capacity-1,used+size_t(n));
    };
    add("ops=%zu lists=%u untraced=%u scene=%ux%u output=%ux%u presented=%llu late=%u/%u late_total=%llu",
        ops.size(),g_trace.traced_lists,g_trace.untraced,e.rw,e.rh,e.ow,e.oh,
        static_cast<unsigned long long>(presented),g_trace.late_ops,g_trace.late_tabled,
        static_cast<unsigned long long>(g_trace.late_total.load(std::memory_order_relaxed)));
    // type 0 direct, 2 compute, 3 copy; at = ops of the frame submitted before it.
    if (!g_trace.untraced_lists.empty()) {
        add(" untraced_lists=[");
        for (const auto& u : g_trace.untraced_lists)
            add(" list=%llu rec=%llu type=%d queue=%d at=%zu", (unsigned long long)u.id, (unsigned long long)u.recording,
                u.type, u.queue_type, u.at);
        add(" ]");
    }

    // Index writers in actual submission order. Every lookup asks for the
    // resource contents that existed immediately before the consuming op.
    std::unordered_map<uint64_t,std::vector<size_t>> writers;
    uint32_t presented_other_queue=0;
    for (size_t i=0;i<ops.size();++i) {
        if (ops[i].queue!=queue) {
            // The team: check queue identity. Ordering against another queue is not
            // known here, so such a writer is reported, never followed.
            for (const auto& out:ops[i].out) if (out.id==presented) ++presented_other_queue;
            continue;
        }
        for (const auto& out:ops[i].out)
            if (out.id && (out.binding!='u' || ops[i].reflected)) writers[out.id].push_back(i);
    }
    if (presented_other_queue) { ++g_trace.other_queue; add(" presented_writer_other_queue=%u",presented_other_queue); }
    const auto writer=[&](uint64_t id,size_t before) -> size_t {
        const auto found=writers.find(id);
        if (found==writers.end()) return ops.size();
        const auto& history=found->second;
        const auto at=std::lower_bound(history.begin(),history.end(),before);
        return at==history.begin() ? ops.size() : *std::prev(at);
    };
    if (g_trace.native_resolution) {
        // VARIANT: placement/native-screen-verified
        NativeCrossing next;
        // A full-size texture alone could be the HUD, reflection, or a spare branch.
        // Offer only actual readers of the selected, depth-paired scene after its
        // final write. Ask the existing screen probe which consumer survives.
        const auto scene_writer = writer(scene, ops.size());
        const bool screen_region = e.rw != e.ow || e.rh != e.oh;
        const bool inspect_lighting = !screen_region && g_trace.find_lighting &&
            !g_trace.lighting_pso.load(std::memory_order_relaxed);
        if (g_trace.provisional.light_peer && inspect_lighting &&
            g_trace.presents - g_trace.lighting_probe_at <= 240) return; // finish the current screen challenge first
        if (scene_writer < ops.size() && depth && ops[scene_writer].paired_depth == depth &&
            (!g_trace.learned.pso || inspect_lighting)) {
            for (size_t i = scene_writer + 1; i < ops.size(); ++i) {
                const auto& op = ops[i];
                if (op.queue != queue || !op.direct || !op.pso || !op.reflected || op.inferred ||
                    op.heap_indexing || op.late || op.depth || op.blend || op.out.size() != 1)
                    continue;
                const auto& out = op.out.front();
                const bool output_extent = (out.w == e.ow && out.h == e.oh) ||
                    (screen_region && out.w == e.rw && out.h == e.rh);
                if (!out.whole || out.id == scene || !output_extent ||
                    writer(out.id, ops.size()) != i ||
                    (op.compute ? (op.uavs != 1 || !op.gx || !op.gy || op.gz != 1) : out.binding != 'r'))
                    continue;
                const auto pick = pick_scene_input(op.in, e.rw, e.rh, e.ow, e.oh);
                if (!pick.ok) continue;
                const auto& in = op.in[pick.at];
                if (!trace_same_color(in.vfmt, out.vfmt)) continue;
                const auto has_gap = [&](size_t first, size_t last) {
                    return std::any_of(g_trace.untraced_lists.begin(), g_trace.untraced_lists.end(),
                        [&](const NativeTrace::Untraced& list) { return list.at > first && list.at <= last; });
                };
                const uint64_t peer = inspect_lighting ? na::j2::LightingPeer(ops, i, scene, depth, in, writer, has_gap) : 0;
                if (!peer && (in.id != scene || g_trace.learned.pso)) continue;
                if (peer && std::any_of(ops.begin(), ops.begin() + i, [&](const TraceOp& earlier) {
                    return earlier.pso == op.pso && earlier.queue == queue &&
                        std::any_of(earlier.out.begin(), earlier.out.end(), [&](const TraceIo& view) { return view.id == out.id; }) &&
                        std::any_of(earlier.in.begin(), earlier.in.end(), [&](const TraceIo& view) { return view.id == in.id; });
                })) continue;
                NativeCrossing c{op.pso, in.id, out.id, scene, e.rw, e.rh, e.ow, e.oh,
                                 in.vfmt, out.vfmt, op.gx, op.gy, op.gz};
                c.native_depth = depth;
                c.light_peer = peer;
                if (g_trace.CoolingDown(c, GetTickCount64()) || (peer && g_trace.ProvedLighting(c))) continue;
                if (!(g_trace.provisional == c)) ++g_trace.provisionals;
                next = c;
                add(" dlaa_screen_candidate=%llu input=%llu output=%llu",
                    (unsigned long long)c.pso, (unsigned long long)c.input, (unsigned long long)c.output);
                break;
            }
        }
        g_trace.provisional = next;
        g_trace.lighting_probe_at = next.light_peer ? g_trace.presents : 0;
        g_trace.provisional_pso.store(next.pso, std::memory_order_release);
        add(" dlaa_screen_learned=%llu refuted=%llu", (unsigned long long)g_trace.learned.pso,
            (unsigned long long)g_trace.refutations);
        add(" lighting_reader=%llu", (unsigned long long)g_trace.lighting_pso.load(std::memory_order_relaxed));
        return;
    }
    const auto traces_scene=[&](uint64_t id,size_t before) {
        std::vector<std::pair<uint64_t,size_t>> pending{{id,before}};
        std::vector<size_t> visited;
        while (!pending.empty() && visited.size()<128) {
            const auto next=pending.back();
            pending.pop_back();
            // The scene itself is the goal even when it was written outside the
            // traced ops (its producer list may precede the trace window).
            if (scene && next.first==scene) return true;
            const size_t index=writer(next.first,next.second);
            if (index==ops.size() || std::find(visited.begin(),visited.end(),index)!=visited.end()) continue;
            visited.push_back(index);
            const auto& op=ops[index];
            if (op.reflected || op.transfer) for (const auto& in:op.in)
                if (in.whole && in.w==e.rw && in.h==e.rh) pending.emplace_back(in.id,index);
            // A blending or partial draw keeps the earlier contents of its target
            // (p49436: #13960 is last written by blend pso 452): follow that version too.
            if (op.preserves && std::any_of(op.out.begin(),op.out.end(),[&](const TraceIo& o){
                    return o.id==next.first && o.binding=='r';}))
                pending.emplace_back(next.first,index);
        }
        return false;
    };

    // read_vfmt/reader: the view format and pipeline through which the nearest
    // resolved downstream shader op read this image (0 = presented itself).
    struct Edge { uint64_t id; size_t before; bool srgb; uint32_t read_vfmt=0; uint64_t reader=0; uint32_t written_vfmt=0; uint64_t reader_list=0, reader_recording=0; };
    std::vector<Edge> pending{{presented,ops.size(),false}};
    std::vector<std::pair<uint64_t,size_t>> visited;
    NativeCrossing candidate;
    bool ambiguous=false, unresolved=false;
    uint32_t partial_lookpast=0;
    uint32_t overlays=0;
    while (!pending.empty() && visited.size()<4096) {
        const Edge edge=pending.back();
        pending.pop_back();
        const size_t index=writer(edge.id,edge.before);
        const auto version=std::make_pair(edge.id,index);
        if (index>=ops.size() && edge.id==presented && edge.before==ops.size()) {
            unresolved=true;
            add(" presented_writer=none");
            continue;
        }
        if (index>=ops.size() || std::find(visited.begin(),visited.end(),version)!=visited.end()) continue;
        visited.push_back(version);
        const auto& op=ops[index];
        const auto output=std::find_if(op.out.begin(),op.out.end(),[&](const TraceIo& v){return v.id==edge.id;});
        if (output==op.out.end() || !output->whole || output->w!=e.ow || output->h!=e.oh) continue;
        if (output->binding=='r' && op.preserves) {
            ++overlays;
            pending.push_back({edge.id,index,edge.srgb,edge.read_vfmt,edge.reader,edge.written_vfmt,
                               edge.reader_list,edge.reader_recording});
            continue;
        }
        // Exactly one whole render-size input; any other input must be smaller than
        // the render size on both axes (p49436 frame 13888: pso 556 also reads
        // #13990 1146x480/10 on some frames). Its contribution is overwritten by
        // the DLSS image on those frames; counted as aux so a run can judge it.
        const auto pick=pick_scene_input(op.in,e.rw,e.rh,e.ow,e.oh);
        const size_t aux_inputs=pick.aux;
        // Render-size -> output-size step: a dispatch (one UAV), or a draw whose single
        // output is an output-size UAV, or a render target it overwrites (no blend).
        // f1d0594 run: SE5's canvas base is written by draws (pso 660/799, UAV).
        const bool crossing_shape=op.direct && op.reflected && op.out.size()==1 &&
            (op.compute ? (op.uavs==1 && op.gx && op.gy && op.gz==1) : (output->binding=='u' || (output->binding=='r' && !op.blend)));
        if (crossing_shape && !pick.ok && pick.found) add(" crossing_rejected=\"%s\"",pick.why);
        if (crossing_shape && pick.ok) {
            const auto& in=op.in[pick.at];
            {
                char detail[380]{};
                trace_describe(detail,sizeof detail,op);
                add(" crossing=%s",detail);
                if (aux_inputs) { ++g_trace.crossing_aux; add(" crossing_aux=%zu",aux_inputs); }
                // Handoff typing (the team 6a48746: equal UNORM views alone only give the
                // storage format). Accepted for an 8-bit UNORM resample only when the
                // traced shader op that consumes this output reads it as 8-bit UNORM
                // (or _SRGB) and itself writes a non-8-bit image (the conversion to
                // the FP16 swap chain): the 8-bit image is then the game's display
                // picture, decoded by that op. The transfer function is proven only
                // for an _SRGB read; otherwise it is shader-defined, logged as such,
                // and settled by the run's presented-pixel check.
                const bool unorm_handoff=in.vfmt==DXGI_FORMAT_R8G8B8A8_UNORM && output->vfmt==DXGI_FORMAT_R8G8B8A8_UNORM &&
                    edge.reader && (edge.read_vfmt==DXGI_FORMAT_R8G8B8A8_UNORM || edge.read_vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) &&
                    edge.written_vfmt && edge.written_vfmt!=DXGI_FORMAT_R8G8B8A8_UNORM && edge.written_vfmt!=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                if (edge.reader)
                    add(" handoff=[reader=%llu read=%u writes=%u transfer=%s]",(unsigned long long)edge.reader,edge.read_vfmt,edge.written_vfmt,
                        edge.read_vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB?"srgb_view":"shader_defined");
                const bool encoded=output->vfmt==DXGI_FORMAT_R16G16B16A16_FLOAT ||
                    in.vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || edge.srgb || sdr_present || unorm_handoff;
                if (encoded && trace_same_color(in.vfmt,output->vfmt) && traces_scene(in.id,index)) {
                    NativeCrossing next{op.pso,in.id,output->id,scene,e.rw,e.rh,e.ow,e.oh,
                                              in.vfmt,output->vfmt,op.gx,op.gy,op.gz,
                                              edge.reader_list && edge.reader_recording &&
                                              (edge.reader_list!=op.list || edge.reader_recording!=op.recording),
                                              op.compute && op.last_draw_rt==in.id};
                    next.input_param=in.param;next.input_offset=in.offset;
                    add(" input_binding=%u/%u",next.input_param,next.input_offset);
                    add(" input_last_draw=%u reader_separate=%u",unsigned(next.input_is_last_draw),unsigned(next.separate_reader));
                    if (candidate.pso && !(candidate==next)) ambiguous=true;
                    else candidate=next;
                } else add(" rejected=colour_or_scene_lineage");
                continue;
            }
        }
        // A writer whose inputs could not be resolved (6a48746): never walk
        // through it, nor past it to an earlier writer (it overwrote that one).
        // Name it with its unresolved binding and its leads, and stop this branch.
        if (op.inferred) {
            ++g_trace.via_inferred;
            unresolved=true;
            add(" unresolved_writer=[list=%llu rec=%llu pso=%llu out#%llu why=\"%s\" leads=",
                (unsigned long long)op.list,(unsigned long long)op.recording,(unsigned long long)op.pso,
                (unsigned long long)edge.id,op.why?op.why:"unknown");
            for (size_t k=0;k<op.in.size()&&k<4;++k) add("%s#%llu",k?",":"",(unsigned long long)op.in[k].id);
            add("]");
            continue;
        }
        // A composite can read the scene and a separate full-size HUD. Follow
        // both branches and require one unambiguous crossing from the scene.
        // A no-blend draw onto an output-size image that reads no output-size image.
        // f1d0594/de8f0b3 runs: SE5's pso 785 draws many full-viewport, no-blend quads onto
        // the back buffer per frame (1x1, 128x128 ... inputs); only one of them reads the
        // 3440x1440 canvas. Its geometry may not cover the image, so it is looked past to
        // the earlier writer. A shader that indexes the descriptor heap directly (SM 6.6)
        // can read anything: its input is unseen and the frame is unresolved.
        if (!op.transfer && op.pso && op.reflected && !op.compute && !op.preserves && output->binding=='r' &&
            (op.heap_indexing || std::none_of(op.in.begin(),op.in.end(),[&](const TraceIo& v){return v.whole && v.w==e.ow && v.h==e.oh;}))) {
            if (op.heap_indexing) {
                unresolved=true;
                add(" presented_input_unseen=[list=%llu rec=%llu pso=%llu why=\"descriptor-heap indexing\"]",(unsigned long long)op.list,
                    (unsigned long long)op.recording,(unsigned long long)op.pso);
                continue;
            }
            ++partial_lookpast;
            pending.push_back({edge.id,index,edge.srgb,edge.read_vfmt,edge.reader,edge.written_vfmt,edge.reader_list,edge.reader_recording});
            continue;
        }
        // A full clear: a known overwrite with no inputs, so this branch ends here.
        if (!op.transfer && !op.pso && !op.compute && op.in.empty()) continue;
        if (!op.transfer && (!op.pso || !op.reflected)) {
            // Its used inputs are not known (no complete reflection): name it.
            unresolved=true;
            add(" unresolved_writer=[list=%llu rec=%llu pso=%llu out#%llu why=\"shader reflection incomplete\"]",
                (unsigned long long)op.list,(unsigned long long)op.recording,(unsigned long long)op.pso,(unsigned long long)edge.id);
            continue;
        }
        for (const auto& in:op.in)
            if (in.whole && in.w==e.ow && in.h==e.oh)
                pending.push_back({in.id,index,edge.srgb || in.vfmt==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                   op.transfer?edge.read_vfmt:in.vfmt,op.transfer?edge.reader:op.pso,
                                   op.transfer?edge.written_vfmt:output->vfmt,op.list,op.recording});
    }
    if (partial_lookpast) add(" partial_lookpast=%u",partial_lookpast);
    if (!candidate.pso && !ambiguous && partial_lookpast) {
        // Only quads that read no full-size picture were found on the presented image:
        // its real picture input is unseen, so the screen-marker fallback runs.
        unresolved=true;
        add(" presented_input_unseen=[why=\"the screen draws read no full-size picture\"]");
    }
    if (ambiguous || unresolved || !pending.empty()) {
        // An unresolved writer on any branch means the crossing may not reach the
        // screen: no candidate from this trace (a learned crossing is kept until
        // a complete trace contradicts it).
        if (ambiguous || !pending.empty()) g_trace.learned={};
        candidate={};
        add(" rejected=%s",ambiguous?"ambiguous":unresolved?"unresolved_writer":"incomplete");
        if (unresolved && !ambiguous && !g_trace.learned.pso) {
            // The presenting pass cannot be read. Name the unreadable dispatches,
            // then offer this frame's render->full crossings (each the last
            // version of its output) one at a time as PROVISIONAL: the screen
            // probe confirms or refutes them before any DLSS goes there.
            unsigned named=0;
            for (const auto& op:ops) if (op.inferred && op.compute && op.queue==queue && named<3) {
                ++named;
                add(" unreadable_dispatch=[list=%llu rec=%llu pso=%llu g=%u,%u,%u why=\"%s\"]",(unsigned long long)op.list,(unsigned long long)op.recording,
                    (unsigned long long)op.pso,op.gx,op.gy,op.gz,op.why?op.why:"unknown");
            }
            std::vector<NativeCrossing> cands;
            for (size_t i=0;i<ops.size();++i) {
                const auto& op=ops[i];
                if (op.queue!=queue || !op.direct || !op.reflected || op.inferred || op.out.size()!=1) continue;
                const auto& o=op.out[0];
                if (op.compute ? (op.uavs!=1 || !op.gx || !op.gy || op.gz!=1) : !(o.binding=='u' || (o.binding=='r' && !op.blend))) continue;
                if (!o.whole || o.w!=e.ow || o.h!=e.oh) continue;
                const auto pk=pick_scene_input(op.in,e.rw,e.rh,e.ow,e.oh);
                if (!pk.ok) continue;
                const auto& in=op.in[pk.at];
                if (!trace_same_color(in.vfmt,o.vfmt)) continue;
                // Last version of its output: no later full overwrite in this frame
                // (preserving draws, such as HUD blends, are looked past).
                size_t w=writer(o.id,ops.size());
                while (w<ops.size() && w!=i) {
                    const auto& wo=ops[w];
                    const bool keeps=wo.preserves && std::any_of(wo.out.begin(),wo.out.end(),[&](const TraceIo& x){return x.id==o.id && x.binding=='r';});
                    if (!keeps) break;
                    w=writer(o.id,w);
                }
                if (w!=i || !traces_scene(in.id,i)) continue;
                const NativeCrossing c{op.pso,in.id,o.id,scene,e.rw,e.rh,e.ow,e.oh,in.vfmt,o.vfmt,op.gx,op.gy,op.gz,true}; // reader unreadable: treated as a separate list (the splice checks the tail)
                if (g_trace.CoolingDown(c, GetTickCount64())) continue;
                if (std::find(cands.begin(),cands.end(),c)!=cands.end()) continue;
                cands.push_back(c);
            }
            add(" provisional_candidates=%zu refuted=%zu",cands.size(),g_trace.refuted.size());
            for (size_t k=0;k<cands.size()&&k<4;++k)
                add(" cand=[%s pso=%llu in#%llu out#%llu]",cands[k].gx?"cs":"draw",(unsigned long long)cands[k].pso,(unsigned long long)cands[k].input,(unsigned long long)cands[k].output);
            if (cands.empty()) { g_trace.provisional={}; }
            else if (std::find(cands.begin(),cands.end(),g_trace.provisional)==cands.end()) { g_trace.provisional=cands[0]; ++g_trace.provisionals; }
            if (g_trace.provisional.pso)
                add(" provisional=[pso=%llu in#%llu out#%llu views %u/%u]",(unsigned long long)g_trace.provisional.pso,(unsigned long long)g_trace.provisional.input,
                    (unsigned long long)g_trace.provisional.output,g_trace.provisional.in_view,g_trace.provisional.out_view);
            g_trace.provisional_pso.store(g_trace.provisional.pso,std::memory_order_release);
        }
    } else if (candidate.pso) {
        // The team 480af25: learning needs two successive traces with the exact same
        // crossing; report when they differ (and in what), so a route with
        // alternating variants is visible instead of silently never learned.
        if (g_trace.previous.pso && !(candidate==g_trace.previous)) {
            ++g_trace.variant_changes;
            const auto& p=g_trace.previous;
            add(" variant_change=[pso %llu->%llu in %llu->%llu out %llu->%llu groups %u,%u->%u,%u views %u/%u->%u/%u]",
                (unsigned long long)p.pso,(unsigned long long)candidate.pso,(unsigned long long)p.input,(unsigned long long)candidate.input,
                (unsigned long long)p.output,(unsigned long long)candidate.output,p.gx,p.gy,candidate.gx,candidate.gy,
                p.in_view,p.out_view,candidate.in_view,candidate.out_view);
        }
        // Learned when two successive traces show the same step; an input-only variant of
        // the learned step keeps it and is remembered as another input (p27252: dropping the
        // route on 556's alternating input left learned=0 between traces).
        if (candidate.same_step(g_trace.previous)) {
            g_trace.learned=candidate;
            g_trace.learned.input_is_last_draw=candidate.input_is_last_draw&&g_trace.previous.input_is_last_draw;
            g_trace.note_input(g_trace.previous.input);g_trace.note_input(candidate.input);
        }
        else if (!candidate.same_step(g_trace.learned)) { g_trace.learned={}; g_trace.learned_inputs.clear(); }
        else g_trace.note_input(candidate.input);
    } else if (g_trace.learned.pso && !g_trace.untraced) {
        // A complete trace (no ambiguity, no unresolved writer, every list traced)
        // with no crossing is a definitive negative for the learned route
        // (overwritten, or the picture no longer comes from it): stop delivering into it.
        ++g_trace.invalidated;
        add(" invalidated_learned=%llu",(unsigned long long)g_trace.learned.pso);
        g_trace.learned={};g_trace.learned_inputs.clear();
    }
    g_trace.previous=candidate;    g_trace.learned_pso.store(g_trace.learned.pso,std::memory_order_release);
    add(" overlays=%u learned=%llu",overlays,static_cast<unsigned long long>(g_trace.learned.pso));
    add(" inferred=%llu inferred_present=%llu cached=%llu unresolved_stops=%llu aux=%llu other_queue=%llu invalidations=%llu variant_changes=%llu provisionals=%llu verified=%llu refutations=%llu inferred_reason=\"%s\"",
        (unsigned long long)g_trace.inferred,(unsigned long long)g_trace.inferred_present,(unsigned long long)g_trace.cached_used,
        (unsigned long long)g_trace.via_inferred,(unsigned long long)g_trace.crossing_aux,(unsigned long long)g_trace.other_queue,
        (unsigned long long)g_trace.invalidated,(unsigned long long)g_trace.variant_changes,
        (unsigned long long)g_trace.provisionals,(unsigned long long)g_trace.verified,(unsigned long long)g_trace.refutations,g_trace.inferred_reason);
    if (!candidate.pso) {
        add(" waiting_for_presented_scene_chain");
        // Preserve the downstream diagnostic, with compute candidates first
        // so a long run of HUD draws cannot crowd out the relevant evidence.
        unsigned listed=0;
        for (size_t i=0;i<ops.size()&&listed<4;++i) {
            const auto& op=ops[i];
            if (!op.compute || op.queue!=queue) continue;
            const auto source=std::find_if(op.in.begin(),op.in.end(),[&](const TraceIo& v){
                return v.whole&&v.w==e.rw&&v.h==e.rh;
            });
            const auto target=std::find_if(op.out.begin(),op.out.end(),[&](const TraceIo& v){
                return v.whole&&v.w==e.ow&&v.h==e.oh;
            });
            if (source==op.in.end()||target==op.out.end()||!trace_same_color(source->vfmt,target->vfmt)) continue;
            ++listed;
            char text[380]{};
            trace_describe(text,sizeof text,op);
            add(" candidate@%zu=%s",i,text);
            const size_t upstream=writer(source->id,i);
            if (upstream<ops.size()) {
                trace_describe(text,sizeof text,ops[upstream]);
                add(" input_from=%s",text);
            }
            for (size_t j=i+1;j<ops.size();++j) {
                const auto& next=ops[j];
                if (next.queue!=queue) continue;
                const auto matches=[&](const TraceIo& v){return v.id==target->id;};
                const bool read=std::any_of(next.in.begin(),next.in.end(),matches);
                const bool write=std::any_of(next.out.begin(),next.out.end(),matches);
                if (!read&&!write) continue;
                trace_describe(text,sizeof text,next);
                add(" %s@%zu=%s",read?"read_by":"written_by",j,text);
                break;
            }
        }
    }
}

// Writes this frame's marker texels into `dest` (UNORDERED_ACCESS) in `l`.
// verifying: the mark pairs once its recording was submitted (lease); a delivery
// mark pairs only when J2 confirmed that delivery at submission (probe_submitted).
bool probe_write_locked(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame,bool verifying=false,bool render_target=false){
    auto& p=g_probe;
    if(!p.remaining||!dest||!g.device)return false;
    if (verifying && p.target.native_depth && std::any_of(p.marks.begin(), p.marks.end(),
        [frame](const auto& mark) { return mark.frame == frame; })) return false;
    const auto desc=dest->GetDesc();
    // A render-target output (a draw writing the full-size image as RT) is marked
    // with a rect clear of an RTV while it is in RENDER_TARGET state.
    if(!view_format)return false;
    if(render_target?!(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET):!(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))return false;
    if(render_target&&!p.rtv){
        D3D12_DESCRIPTOR_HEAP_DESC hr{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,16,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
        if(FAILED(g.device->CreateDescriptorHeap(&hr,IID_PPV_ARGS(&p.rtv))))return false;
    }
    if(!render_target && !p.gpu){
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,16,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        if(FAILED(g.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&p.gpu))))return false;
        hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if(FAILED(g.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&p.cpu)))){p.gpu.Reset();return false;}
    }
    na::nr::native::RecordingLease lease;
    if(verifying){auto owner=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();owner->push_back(dest);lease=na::nr::native::RetainRecording(l,owner);}
    // A ring of 16 descriptors: a slot is rewritten only 16 marks later.
    const UINT at = p.next_desc % 16;
    if (p.descriptor_uses[at] && !p.descriptor_uses[at].Retired()) return false;
    if (p.target.native_depth && verifying && !lease) return false;
    p.descriptor_uses[at] = lease;
    ++p.next_desc;
    const uint32_t value=na::screen_marker::kPatterns[na::screen_marker::kSession - p.remaining];
    D3D12_RECT rects[2][3]{};
    UINT counts[2]{};
    for (UINT i = 0; i < 3; ++i) {
        const UINT level = (value >> i) & 1u;
        const LONG x = LONG(na::screen_marker::kAt[i][0] * float(desc.Width));
        const LONG y = LONG(na::screen_marker::kAt[i][1] * float(desc.Height));
        rects[level][counts[level]++] = {x,y,x+1,y+1};
    }
    constexpr float low = na::screen_marker::kLow, high = na::screen_marker::kHigh;
    constexpr float colors[2][4]{{low, low, low, 1.f}, {high, high, high, 1.f}};
    const na::observe::HostWorkScope own;
    if(render_target){
        D3D12_CPU_DESCRIPTOR_HANDLE rh=p.rtv->GetCPUDescriptorHandleForHeapStart();
        rh.ptr+=SIZE_T(at)*g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC rd{};rd.Format=DXGI_FORMAT(view_format);rd.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2D;
        g.device->CreateRenderTargetView(dest,&rd,rh);
        for (UINT level = 0; level < 2; ++level)
            if (counts[level]) l->ClearRenderTargetView(rh, colors[level], counts[level], rects[level]);
    }else{
        const UINT inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto gc = p.gpu->GetCPUDescriptorHandleForHeapStart(); gc.ptr += SIZE_T(at) * inc;
        auto gg = p.gpu->GetGPUDescriptorHandleForHeapStart(); gg.ptr += UINT64(at) * inc;
        auto cc = p.cpu->GetCPUDescriptorHandleForHeapStart(); cc.ptr += SIZE_T(at) * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = DXGI_FORMAT(view_format);
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g.device->CreateUnorderedAccessView(dest, nullptr, &view, gc);
        g.device->CreateUnorderedAccessView(dest, nullptr, &view, cc);
        ID3D12DescriptorHeap* heaps[]{p.gpu.Get()};l->SetDescriptorHeaps(1,heaps);
        D3D12_RESOURCE_BARRIER uav{};uav.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;uav.UAV.pResource=dest;l->ResourceBarrier(1,&uav);
        for (UINT level = 0; level < 2; ++level)
            if (counts[level]) l->ClearUnorderedAccessViewFloat(gg, cc, dest, colors[level], counts[level], rects[level]);
        l->ResourceBarrier(1,&uav);
    }
    if(p.marks.size()>=16)p.marks.pop_front();
    p.marks.push_back({frame,value,false,lease});
    p.expect_w=uint32_t(desc.Width);p.expect_h=desc.Height;
    ++p.marked;--p.remaining;
    return true;
}

void probe_judge_locked(){
    auto& p=g_probe;
    // Steps between consecutive paired presents: luma moves with the marker?
    for(size_t i=1;i<p.seq.size();++i){
        const auto& a=p.seq[i-1];const auto& b=p.seq[i];
        for (UINT layout = 0; layout < (std::min)(a.layouts, b.layouts); ++layout)
            p.votes[layout].Add(a.value, a.luma[layout], b.value, b.luma[layout]);
    }
    p.seq.erase(p.seq.begin(),p.seq.end()-(p.seq.empty()?0:1));
    using Result = na::screen_marker::Vote::Result;
    bool reached = false, discarded = true;
    const UINT layouts = p.seq.empty() ? 0 : p.seq.front().layouts;
    for (UINT layout = 0; layout < layouts; ++layout) {
        const auto result = p.votes[layout].ResultOf();
        if (result == Result::Reached && !reached) {
            p.proved_layout = layout;
            reached = true;
        }
        discarded &= result == Result::Discarded;
    }
    std::snprintf(p.verdict, sizeof p.verdict, "%s", reached ? "confirmed_in_presented" :
                  (layouts && discarded) ? "replaced_before_present" : "unresolved_mixed");
}

// Collect finished readbacks (never waits on the GPU).
void probe_collect_locked(){
    auto& p=g_probe;
    if(!p.fence)return;
    const uint64_t done=p.fence->GetCompletedValue();
    if (done == UINT64_MAX) return;
    for(auto& s:p.slots){
        if(!s.busy||s.fence>done||s.await_source)continue;
        s.busy=false;
        if (s.session != p.sessions || s.rejected) continue;
        uint8_t* data=nullptr;
        D3D12_RANGE r{0, SIZE_T(s.layouts * DeliveryProbe::kPoints * DeliveryProbe::kStride)};
        if(FAILED(s.rb->Map(0,&r,reinterpret_cast<void**>(&data)))||!data)continue;
        DeliveryProbe::Sample x;
        x.value=s.value;x.frame=s.frame;x.layouts=s.layouts;
        bool ok=true;
        for (UINT layout = 0; layout < s.layouts; ++layout) {
            for (UINT k = 0; k < DeliveryProbe::kPoints; ++k) {
                auto& luma = x.luma[layout][k];
                luma = na::screen_marker::Luma(data + (layout * DeliveryProbe::kPoints + k) * DeliveryProbe::kStride, s.format);
                ok &= std::isfinite(luma); // signed scRGB is valid
            }
        }
        D3D12_RANGE none{0,0};s.rb->Unmap(0,&none);
        if(ok){p.seq.push_back(x);++p.paired;}
    }
    std::sort(p.seq.begin(),p.seq.end(),[](const auto& a,const auto& b){return a.frame<b.frame;});
    if(p.seq.size()>=2)probe_judge_locked();
}

// A verify session that has written all its marks and read all its pairs ends:
// confirmed -> learn the crossing; otherwise refute it (unresolved: retried twice).
void probe_finish_verify_locked(){
    auto& p=g_probe;
    if(!p.verify||p.remaining||p.outcome)return;
    if(std::any_of(std::begin(p.slots),std::end(p.slots),[](const auto& s){return s.busy;}))return;
    if(!p.marks.empty())return;
    const bool confirmed=std::strcmp(p.verdict,"confirmed_in_presented")==0;
    const bool unresolved=std::strncmp(p.verdict,"unresolved",10)==0||std::strcmp(p.verdict,"running")==0;
    if(confirmed){p.outcome=1;++p.verified;p.verify_attempts=0;}
    else if(unresolved&&++p.verify_attempts<3){p.outcome=2;} // try the same candidate again
    else{p.outcome=unresolved?-2:-1;if(!unresolved)++p.refuted;p.verify_attempts=0;}
    p.outcome_target=p.target;p.verify=false;
}

void apply_probe_outcome(int outcome,const NativeCrossing& c);

// The screen probe's result for a provisional crossing (called without g_probe.m).
void apply_probe_outcome(int outcome,const NativeCrossing& c)
{
    std::lock_guard<std::mutex> lock(g_trace.m);
    if(!(g_trace.provisional==c))return; // the trace moved on meanwhile
    if(outcome==1){
        if (c.screen_region() && !na::observe::SetScreenSelectionProven(c.native_depth, c.scene, true))
            return;
        if (c.light_peer) {
            if (g_trace.lighting[0].lighting_pair(c)) {
                g_trace.lighting[1] = c;
                g_trace.lighting_pso.store(c.pso, std::memory_order_release);
            } else g_trace.lighting[0] = c;
        } else {
            g_trace.learned=c;g_trace.previous=c;g_trace.note_input(c.input);
        }
        ++g_trace.verified;
        g_trace.provisional={};
        na::eventlog::Emit("native_trace","provisional crossing confirmed on screen: learned pso=%llu in#%llu out#%llu",
            (unsigned long long)c.pso,(unsigned long long)c.input,(unsigned long long)c.output);
    }else if(outcome<0){
        const auto existing = std::find_if(g_trace.refuted.begin(), g_trace.refuted.end(),
            [&](const auto& entry) { return entry.crossing == c; });
        if (existing != g_trace.refuted.end()) g_trace.refuted.erase(existing);
        if(g_trace.refuted.size()>=16)g_trace.refuted.erase(g_trace.refuted.begin());
        g_trace.refuted.push_back({c, GetTickCount64() + (outcome == -1 ? 15000 : 3000)});
        if (outcome == -1) ++g_trace.refutations;
        g_trace.provisional={};
        na::eventlog::Emit("native_trace","provisional crossing %s; cooling down: pso=%llu in#%llu out#%llu",
            outcome == -1 ? "refuted (screen did not follow marker)" : "unresolved (no repeatable screen evidence)",
            (unsigned long long)c.pso,(unsigned long long)c.input,(unsigned long long)c.output);
    }
    g_trace.provisional_pso.store(g_trace.provisional.pso,std::memory_order_release);
    g_trace.learned_pso.store(g_trace.learned.pso,std::memory_order_release);
}

// g_trace.m held: one present that reached the native trace. Closes a finished window with its verdict and
// returns this present's number for the observer.
uint64_t taa12_present()
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    const uint64_t now = ++g_taa12.frames;
    if (taa12_off()) { g_taa12.schedule.Rest(now); return now; }
    if (g_taa12.schedule.WindowEnded(now)) {
        if (!g_taa12.passes.EndWindow()) { g_taa12.schedule.Cut(now); return now; }
        taa12_choose(now, true);
        if (g_taa12.ledger.AnyInWindow()) {
            // Since the last window: what ran, why it did not, and the real frame interval with DLAA beside the one with
            // the game's own TAA alone.
            auto c = g_taa12.ledger.counts();
            c.blend_refused = g_taa12_hook_refused.exchange(0, std::memory_order_relaxed);
            c.blend_why = g_taa12_hook_why.load(std::memory_order_relaxed);
            char rl[1100];
            if (na::taa::RouteWindowText(rl, sizeof rl, c, g_taa12.ledger.Limit(), int(g_taa12.cam_check.holds())) > 0)
                na::eventlog::Emit("taa_route", "api=dx12 frame=%llu %s", static_cast<unsigned long long>(now), rl);
        }
        g_taa12.ledger.ClearWindow();
    }
    return now;
}

// g_trace.m held: whether `frame` falls in a window (the trace is armed two presents ahead: the first armed
// frame holds lists recorded before arming and is dropped).
bool taa12_due(uint64_t frame)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    return g_taa12.schedule.Trace(frame);
}

// g_trace.m held: the traced frame `now` into the observer, in submission order. Draws of the scene count only by
// their targets; those that can be a pass over the screen, dispatches and copies with their pictures.
// Returns whether the next frame is in the window too.
bool taa12_feed(uint64_t now, uint64_t presented, uint64_t color, uint64_t depth, uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    auto& rec = g_taa12.rec;
    rec.Clear();
    const auto surface = [](const TraceIo& t, char fallback) {
        na::taa::Surface s;
        s.id = t.id;
        s.w = t.w;
        s.h = t.h;
        s.format = t.vfmt ? t.vfmt : t.fmt;
        s.binding = t.binding ? t.binding : fallback;
        return s;
    };
    for (const auto& op : g_trace.frame) {
        if (op.inferred || op.heap_indexing) ++rec.unseen;
        if (op.inferred || op.scene) {
            for (const auto& o : op.out) rec.TargetWritten(surface(o, 'r'));
            continue;
        }
        const auto kind = op.transfer ? na::taa::OpKind::Copy : op.compute ? na::taa::OpKind::Dispatch : na::taa::OpKind::Draw;
        if (!rec.Begin(kind, op.transfer ? 0 : op.pso, false)) continue;
        if (kind == na::taa::OpKind::Draw) rec.Vertices(op.vertices);
        for (const auto& i : op.in) rec.Read(surface(i, op.transfer ? 'c' : 's'));
        // The order taa12_writes numbers them in (RouteOne::slots).
        uint32_t picture_uavs = 0;
        for (const auto& o : op.out) {
            rec.Write(surface(o, op.transfer ? 'c' : op.compute ? 'u' : 'r'));
            if (o.binding == 'u') ++picture_uavs;
        }
        // An operation whose written pictures the game bound only after recording it (its table, read again at
        // submission, named other pictures than at the operation itself).
        if (op.late) {
            bool same = op.out.size() == op.out_rec.size();
            for (size_t k = 0; same && k < op.out.size(); ++k) same = op.out[k].id == op.out_rec[k].id;
            if (!same) rec.LateBound();
        }
        // Unordered writes the trace keeps no picture for (buffers): counted, so a pass writing them is not left out.
        if (op.uavs + op.root_uavs > picture_uavs) rec.OtherWrites(op.uavs + op.root_uavs - picture_uavs);
    }
    rec.unseen += g_trace.untraced;
    na::taa::FrameFacts f;
    f.frame = now;
    f.scene_color = color;
    f.scene_depth = depth;
    f.presented = presented;
    f.scene_w = w;
    f.scene_h = h;
    g_taa12.passes.Frame(f, rec);
    rec.Clear();
    return g_taa12.schedule.Trace(now + 1);
}

// One present's bookkeeping of the HUD-free picture: shown pictures, frames without HUD or final draw, relearning, and textures
// whose lists have long finished. Called at every present, with or without the screen discovery. True while a learned variant stays in use.
bool live_hud_frame(ID3D12Resource* frame)
{
    bool live_keep=frame&&live_fg_on()&&live_variant_active();
    if(live_keep){ // live Frame Generation: shown pictures, frames without HUD or final draw, relearning
        uint64_t copies=0;
        if(g_live_snapshot_k.load(std::memory_order_acquire)>=0){std::lock_guard<std::mutex> hud_lock(g_live_hud.m);copies=g_live_hud.snapshots;}
        else{std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);copies=g_hud_sheet.grabs;}
        if(live_hud_present(frame?uint64_t(na::observe::IdOf(frame)):0,copies)){
            live_keep=false; // the stage-3 clean-up below forgets the sheet; the next present traces a frame again
            std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
            if(g_hud_sheet.refused&&g_hud_sheet.copy){ // a changed sheet: the old copy may still be read by lists in flight
                uint64_t now=0;{std::lock_guard<std::mutex> hud_lock(g_live_hud.m);now=g_live_hud.presents;}
                g_hud_sheet.retired.push_back({g_hud_sheet.copy,now+16});g_hud_sheet.copy.Reset();
            }
            g_hud_sheet.refused=false;g_hud_sheet.list_id=g_hud_sheet.recording=0;
        }
    }else{
        std::lock_guard<std::mutex> hud_lock(g_live_hud.m);++g_live_hud.presents;
        g_live_hud.retry.Observe(na::present::HudGameplayRequested(),g_live_hud.learn_after); // play begins: look at once
    }
    {   // replaced sheet copies whose lists have long finished
        uint64_t now=0;{std::lock_guard<std::mutex> hud_lock(g_live_hud.m);now=g_live_hud.presents;}
        std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
        for(size_t i=0;i<g_hud_sheet.retired.size();)if(g_hud_sheet.retired[i].second<=now)g_hud_sheet.retired.erase(g_hud_sheet.retired.begin()+std::ptrdiff_t(i));else ++i;
    }
    return live_keep;
}

// Finds the interface in the frame just traced (g_trace.frame, complete; caller holds g_trace.m) and takes a variant, or
// says why none fits and when it looks again. True when a sheet variant was taken; the caller then sets the sheet's id.
bool live_hud_learn(uint64_t shown, const NativeExtent& shown_size)
{
    bool live_found=false;
    na::fglive::Sheet learned;na::fglive::Snapshot snap;
    bool allow_sheet;
    { std::lock_guard<std::mutex> hud_lock(g_live_hud.m); allow_sheet = g_live_hud.cover_barred_until.Over(g_live_hud.presents, GetTickCount64()); }
    const auto variant=na::fglive::ChooseHudVariant(g_trace.frame,shown,shown_size.ow,shown_size.oh,&learned,&snap,allow_sheet);
    bool late=variant==na::fglive::HudVariant::SheetAfterScene; // the sheet also carries the scene
    const char* late_why=nullptr;
    if(late&&!learned.edge_visible){late=false;late_why="a copy or compute pass fills the picture right before its interface draws, after earlier interface-like draws in the same command list";}
    if(!allow_sheet)late_why="the sheet did not separate the interface on screen; looked for again later";
    live_found=variant==na::fglive::HudVariant::SheetRedraw||late;
    // The proof of the sheet's state at the final draw needs the HUD run and the final draw in
    // one recording (core/live_frame_gen.hpp ResolveSheetState): the shape must show it.
    const char* same_list_why=nullptr;
    if(live_found){
        const auto& fin=g_trace.frame[learned.final_op];
        for(size_t i=learned.final_op;i-->0;){
            const auto& op=g_trace.frame[i];
            if(op.out.empty()||op.out[0].id!=learned.sheet)continue;
            if(op.list!=fin.list||op.recording!=fin.recording)same_list_why="the HUD is drawn in another command list than the final draw (not supported: its state there cannot be proven)";
            break;
        }
        if(same_list_why){if(late)late_why=same_list_why;live_found=false;late=false;}
    }
    // hudfree/snapshot-before-interface when the frame has no separate sheet (or its sheet's state cannot be proven) but
    // draws its interface straight onto the shown picture.
    if(!live_found&&snap.verdict!=na::fglive::SnapshotVerdict::Found&&variant!=na::fglive::HudVariant::Snapshot)
        snap=na::fglive::LearnSnapshot(g_trace.frame,shown);
    const bool snapshot=!live_found&&snap.verdict==na::fglive::SnapshotVerdict::Found;
    std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
    ++g_live_hud.learn_attempts;
    if(!live_found&&!snapshot&&(g_live_hud.learn_attempts<=3||g_live_hud.learn_attempts%10==0)){ // the shape that fitted no variant, in full (as native11/hud_free.cpp)
        char shape[300];
        na::fglive::ShapeSheet(g_trace.frame,learned,shown,shape,sizeof shape);
        char* order=std::strstr(shape," order{"); // two lines: the event log cuts long ones
        if(order)*order++=0;
        na::eventlog::Emit("hud_shape","attempt=%llu sheet_verdict=%d snapshot_verdict=%d %s",(unsigned long long)g_live_hud.learn_attempts,int(learned.verdict),int(snap.verdict),shape);
        if(order)na::eventlog::Emit("hud_shape","attempt=%llu %s",(unsigned long long)g_live_hud.learn_attempts,order);
        na::fglive::ShapeTail(g_trace.frame,shown,learned.sheet,9,shape,sizeof shape);
        na::eventlog::Emit("hud_shape","attempt=%llu shown=%ux%u last_writes: %s",(unsigned long long)g_live_hud.learn_attempts,shown_size.ow,shown_size.oh,shape);
    }
    g_live_hud.variant=static_cast<uint32_t>(live_found?(late?na::fglive::HudVariant::SheetAfterScene:na::fglive::HudVariant::SheetRedraw):snapshot?na::fglive::HudVariant::Snapshot:na::fglive::HudVariant::None);
    g_live_snapshot_k.store(snapshot?int64_t(snap.draws_before):-1,std::memory_order_release);
    if(snapshot){
        for(auto& c:g_live_hud.counts)c={};
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        g_live_hud.learned=1u;g_live_hud.sheet=0;g_live_hud.run=snap.run;
        g_live_hud.shown[0]=shown;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s (sheet: %s)",na::fglive::SnapshotWhy(snap.verdict),
                 same_list_why?same_list_why:na::fglive::SheetWhy(learned.verdict));
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(na::fglive::HudVariant::Snapshot));
        na::eventlog::Emit("fg_hud","learn attempt %llu: variant hudfree/snapshot-before-interface, run=%u first_interface_op=%zu copy at draw %u into the shown picture of its recording; why not T2: %s",
            (unsigned long long)g_live_hud.learn_attempts,snap.run,snap.first_hud_op,snap.draws_before,
            same_list_why?same_list_why:na::fglive::SheetWhy(learned.verdict));
    }else{
    g_live_hud.learned=live_found?1u:0u;g_live_hud.sheet=learned.sheet;g_live_hud.run=learned.run;
    snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s%s",live_found?"":"No generated pictures: the HUD could not be separated (",same_list_why?same_list_why:
             na::fglive::SheetWhy(learned.verdict));
    if(!live_found){
        const size_t n=strlen(g_live_hud.verdict);
        if(n+1<sizeof g_live_hud.verdict){g_live_hud.verdict[n]=')';g_live_hud.verdict[n+1]=0;}
        if (!g_live_hud.cover_barred_until.Over(g_live_hud.presents, GetTickCount64())) {
            g_live_hud.retry.Reset();
            g_live_hud.learn_after.Set(g_live_hud.presents, 600, GetTickCount64());
        } else g_live_hud.learn_after.Set(g_live_hud.presents, g_live_hud.retry.Next(), GetTickCount64());
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"none: HUD not separable, real frames only");
    }else{
        g_live_hud.shown[0]=shown;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(late?na::fglive::HudVariant::SheetAfterScene:na::fglive::HudVariant::SheetRedraw));
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        const bool same=g_live_hud.known_run&&learned.run+4>=g_live_hud.known_run&&learned.run<=g_live_hud.known_run+4;
        na::referee_ledger::EndHudSearch(g_live_hud.split, true);
        g_live_hud.split.Start(learned.run,same?g_live_hud.known_skip:0,na::fglive::CoverLimit(.25f,na::referee::belief::InterfaceShare()));
        g_live_hud.researches=0;
        g_live_hud.cover.Reset();
        g_hud_sheet_skip.store(g_live_hud.split.skip,std::memory_order_release);
        if(late)snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s (%u interface draws)",na::fglive::SheetAfterSceneWhy(learned),learned.run);
    }
    if(!live_found){ // every variant's reason in the verdict
        const size_t n=strlen(g_live_hud.verdict);
        snprintf(g_live_hud.verdict+n,sizeof g_live_hud.verdict-n,"; interface on the shown picture: %s; over the scene: %s",na::fglive::SnapshotWhy(snap.verdict),
                 late_why?late_why:na::fglive::SheetAfterSceneWhy(learned));
    }
    na::eventlog::Emit("fg_hud","learn attempt %llu: %s sheet=#%llu run=%u other=%u other_in_run=%u run_start=%zu final_op=%zu -> %s",
        (unsigned long long)g_live_hud.learn_attempts,live_found?(late?"variant hudfree/sheet-after-scene":"variant hudfree/sheet-redraw"):"no variant",(unsigned long long)learned.sheet,learned.run,learned.other,
        learned.other_after,learned.run_start,learned.final_op,g_live_hud.verdict);
    }
    return live_found;
}
} // namespace

namespace dlaa12 {
void trace_texture(ID3D12GraphicsCommandList* l, const na::observe::TextureCall& call) noexcept
{
    if (!g_trace.armed.load(std::memory_order_relaxed)) return;
    t_trace_run.End();
    try {
        using na::observe::TextureKind;
        TraceOp op;
        if (call.kind == TextureKind::ClearColor) {
            na::observe::OperationDescriptor target;
            if (!na::observe::NativeDescriptor(call.target, target) || !target.resource) return;
            op.out.push_back(trace_view(target.resource.Get(), target.view.resource, uint32_t(target.view.rtv.Format),
                !target.view.explicit_view || (target.view.rtv.ViewDimension==D3D12_RTV_DIMENSION_TEXTURE2D && target.view.rtv.Texture2D.MipSlice==0),'r'));
            op.preserves = call.rect_count != 0;
        } else {
            if (!call.source || !call.destination) return;
            const auto source = trace_view(call.source, na::observe::IdOf(call.source), 0, true);
            const auto dest = trace_view(call.destination, na::observe::IdOf(call.destination), 0, true);
            if (!dest.id || !dest.whole) return;
            const bool whole_region = call.kind == TextureKind::CopyRegion &&
                call.source_location.Type==D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                call.destination_location.Type==D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                !call.source_location.SubresourceIndex && !call.destination_location.SubresourceIndex &&
                !call.x && !call.y && !call.z &&
                (!call.box || (!call.box->left && !call.box->top && !call.box->front &&
                    call.box->right==source.w && call.box->bottom==source.h && call.box->back==1));
            op.transfer = source.whole && source.id && source.w==dest.w && source.h==dest.h &&
                (call.kind==TextureKind::Copy || whole_region);
            if (op.transfer) op.in.push_back(source);
            op.out.push_back(dest);
        }
        if (op.out.size() == 1 && call.kind == TextureKind::ClearColor) {
            na_object_id color = 0, depth = 0;
            na::observe::ListCurrentTargets(l, &color, &depth);
            if (op.out[0].id == color) op.paired_depth = depth;
        }
        trace_append(l, std::move(op));
    } catch (...) {}
}

// cache=true: outside a trace window, an op that writes a presented buffer is kept
// by list recording, so a list recorded once and executed every frame is still known.
// The op's inputs/outputs from a snapshot's used table descriptors and bound render targets.
void trace_fill_io(const na::observe::NativeOperation& op, TraceOp& t){
    t.in.clear();t.out.clear();t.uavs=0;t.root_uavs=op.root_uavs;
    for (const auto& d : op.descriptors) {
        if (!d.used || !d.resource) continue;
        const auto desc = d.resource->GetDesc();
        if (d.view.kind==NA_DESC_UAV) ++t.uavs;
        if (desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
        if (d.view.kind==NA_DESC_SRV) {
            const auto& srv = d.view.srv;
            const bool whole = !d.view.explicit_view || (srv.ViewDimension==D3D12_SRV_DIMENSION_TEXTURE2D &&
                !srv.Texture2D.MostDetailedMip && !srv.Texture2D.PlaneSlice);
            t.in.push_back(trace_view(d.resource.Get(), d.view.resource,
                d.view.explicit_view ? uint32_t(srv.Format) : uint32_t(desc.Format), whole,'s'));
            const auto index=static_cast<uint32_t>(&d-op.descriptors.data());
            for(const auto& table:op.tables) if(index>=table.first && index-table.first<table.count){
                t.in.back().param=table.param;t.in.back().offset=index-table.first;break;
            }
        } else if (d.view.kind==NA_DESC_UAV) {
            const auto& uav = d.view.uav;
            const bool whole = !d.view.explicit_view || (uav.ViewDimension==D3D12_UAV_DIMENSION_TEXTURE2D &&
                !uav.Texture2D.MipSlice && !uav.Texture2D.PlaneSlice);
            t.out.push_back(trace_view(d.resource.Get(), d.view.resource,
                d.view.explicit_view ? uint32_t(uav.Format) : uint32_t(desc.Format), whole,'u'));
        }
    }
    for (const auto& d : op.colors) if (d.resource) {
        const auto& rtv = d.view.rtv;
        t.out.push_back(trace_view(d.resource.Get(), d.view.resource,
            d.view.explicit_view ? uint32_t(rtv.Format) : uint32_t(d.resource->GetDesc().Format),
            !d.view.explicit_view || (rtv.ViewDimension==D3D12_RTV_DIMENSION_TEXTURE2D &&
                !rtv.Texture2D.MipSlice && !rtv.Texture2D.PlaneSlice),'r'));
    }
}

void trace_op(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall& call,bool cache){
    const bool compute=call.kind==na::observe::ShaderKind::Dispatch;
    const uint64_t vertices=compute||call.indirect?0:uint64_t(call.args[0])*uint64_t((std::max)(call.args[1],int64_t(1)));
    bool scene=false,placed=false;
    // A window of the game's-own-TAA observer looks closely only at the draws that can be a pass over the screen, and
    // tells a run of all others by its first one (core DrawRun): most of a frame's draws cost one short look-up here.
    const bool window=!cache&&g_trace.taa_only.load(std::memory_order_relaxed);
    if(window){
        na::observe::DrawPlace d;
        if(!compute&&na::observe::ListDrawPlace(l,d)&&d.list&&d.rt){
            const auto take=t_trace_run.Draw({g_trace.taa_window.load(std::memory_order_relaxed),uint64_t(d.list),d.recording,uint64_t(d.rt),uint64_t(d.ds),d.rt_count},
                                             na::taa::MayBePass(vertices,d.depth_test&&d.ds));
            if(take==na::taa::DrawRun::Take::Skip)return;
            placed=true;
            scene=take==na::taa::DrawRun::Take::Target;
        }else t_trace_run.End();
    }
    const auto key=std::make_pair(uint64_t(na::observe::IdOf(l)),na::observe::ListRecording(l));
    const auto keep=[&](TraceOp&& t){
        t.list=key.first;t.recording=key.second;t.vertices=vertices;t.scene=scene;
        if(!cache){trace_append(l,std::move(t));return;}
        if(!key.first||!key.second)return;
        std::lock_guard<std::mutex> lock(g_trace.m);
        // Every write to a presented buffer, in recording order (a later write to
        // the same target must not be dropped: it is the one that reaches the screen).
        auto& c=g_trace.present_cache;
        if(c.size()>=64)c.pop_front();
        c.emplace_back(key,std::move(t));
    };
    na::observe::NativeOperation op;const char* why=nullptr;
    if(!na::observe::ListNativeOperation(l,compute,op,&why,true)){
        TraceOp t;t.why=why;
        if(compute){
            // Its targets are unknown (bindless): kept with no outputs, so a frame
            // whose presented image has no traced writer can name these dispatches.
            if(cache)return;
            t.compute=true;t.inferred=true;t.direct=l->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT;
            t.pso=na::observe::ListPipelineId(l);
            t.gx=uint32_t(call.args[0]);t.gy=uint32_t(call.args[1]);t.gz=uint32_t(call.args[2]);
            trace_note_inferred(why,false);
            keep(std::move(t));
            return;
        }
        if(!trace_inferred(l,t))return;
        const bool present=trace_is_presented(t.out[0].id);
        if(cache&&!present)return;
        trace_note_inferred(why,present);
        keep(std::move(t));
        return;
    }
    TraceOp t;t.compute=compute;t.pso=op.pipeline_id;t.reflected=op.reflection_complete;t.heap_indexing=op.heap_indexing;
    if(compute)t.last_draw_rt=na::observe::ListLastDrawTarget(l);
    t.direct=l->GetType()==D3D12_COMMAND_LIST_TYPE_DIRECT;
    t.descriptor_slots=static_cast<uint32_t>(op.descriptors.size());
    if(compute){t.gx=uint32_t(call.args[0]);t.gy=uint32_t(call.args[1]);t.gz=uint32_t(call.args[2]);}
    else{
        if(!op.viewports.empty()){t.vw=uint32_t(op.viewports[0].Width);t.vh=uint32_t(op.viewports[0].Height);}
        na::observe::DrawInfo d;if(na::observe::ListDrawState(l,d)){t.blend=d.blend_mask!=0&&d.blend_mask!=NA_UNKNOWN_U32;t.depth=d.depth_enable==1;}
        t.preserves=t.blend || t.depth || op.viewports.size()!=1 || op.scissors.size()!=1 ||
            op.viewports[0].TopLeftX!=0.f || op.viewports[0].TopLeftY!=0.f ||
            op.scissors[0].left!=0 || op.scissors[0].top!=0 ||
            op.scissors[0].right<LONG(t.vw) || op.scissors[0].bottom<LONG(t.vh);
    }
    trace_fill_io(op,t);
    if (t.depth) t.paired_depth = op.depth.view.resource;
    if (!compute&&!placed) scene=!na::taa::MayBePass(vertices,t.paired_depth!=0);
    // Kept only inside the trace window (released at submission): a cached presenting op
    // lives for the whole run and must not retain the game's images (swap-chain resizes).
    if(!cache&&!op.tables.empty())t.snap=std::make_shared<na::observe::NativeOperation>(std::move(op));
    if(cache&&!std::any_of(t.out.begin(),t.out.end(),[](const TraceIo& o){return trace_is_presented(o.id);}))return;
    keep(std::move(t));
}

void trace_submit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    if (!g_trace.armed.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_trace.m);
    if (!g_trace.armed.load(std::memory_order_relaxed)) return;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        const auto key=std::make_pair(uint64_t(na::observe::IdOf(lists[i])), na::observe::ListRecording(lists[i]));
        const auto it=g_trace.recs.find(key);
        if (it==g_trace.recs.end()) {
            // A recording made outside this window that writes a presented buffer.
            bool cached=false;
            for (const auto& c : g_trace.present_cache) {
                if (c.first!=key || g_trace.frame.size()>=kTraceOps) continue;
                g_trace.frame.push_back(c.second);
                g_trace.frame.back().queue=queue;
                trace_refresh(g_trace.frame.back());
                cached=true;
            }
            if (cached) { ++g_trace.cached_used; ++g_trace.traced_lists; continue; }
            ++g_trace.untraced;
            if (g_trace.untraced_lists.size()<6) {
                NativeTrace::Untraced u;u.id=key.first;u.recording=key.second;u.at=g_trace.frame.size();
                u.type=int(lists[i]->GetType());
                u.queue_type=queue?int(queue->GetDesc().Type):-1;
                g_trace.untraced_lists.push_back(u);
            }
            continue;
        }
        ++g_trace.traced_lists;
        for (auto& t : it->second) {
            if (g_trace.frame.size() >= kTraceOps) return;
            trace_refresh(t); // in place: the snapshot is released here, a second submission reuses the result
            g_trace.frame.push_back(t);
            g_trace.frame.back().queue=queue;
        }
    }
}

SceneInputPick pick_scene_input(const std::vector<TraceIo>& in, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh)
{
    SceneInputPick r;
    for (size_t k=0;k<in.size();++k) {
        const auto& v=in[k];
        if (v.w==rw && v.h==rh) {
            if (!v.whole) { r.found=true; r.why="a partial render-size view"; return r; }
            if (r.found) {
                const auto& f=in[r.at];
                if (f.id!=v.id) { r.why="two render-size inputs"; return r; }
                if (f.vfmt!=v.vfmt) { r.why="one render-size input through two view formats"; return r; }
                continue;
            }
            r.found=true; r.at=k;
        } else if (v.w==ow && v.h==oh) { r.why="an output-size input (a second picture)"; return r; }
        else ++r.aux;
    }
    if (!r.found) { r.why="no render-size input"; return r; }
    r.ok=true; r.why="";
    return r;
}

// A native delivery reached the game's submission (the team bafa40a 5c/5d).
void native_delivery_submitted(bool producer_order,const char* refusal,uint32_t later_writes,uint64_t frame){
    std::lock_guard<std::mutex> lock(g_nb.m);
    if(!producer_order){++g_nb.order_refused;native_refusal_locked(refusal);g_nb.streak=0;return;}
    if(later_writes)++g_nb.later_written; // HUD overlays or an overwrite: the run's pixel check decides
    ++g_nb.delivered;
    if(!g_nb.first_delivery_frame)g_nb.first_delivery_frame=frame;
    g_nb.streak=g_nb.last_delivery_frame+1==frame?g_nb.streak+1:1;
    g_nb.best_streak=(std::max)(g_nb.best_streak,g_nb.streak);
    g_nb.last_delivery_frame=frame;
}

// In the delivery recording, after J2's write-back (dest in UNORDERED_ACCESS).
// Returns true when a marker was written (the caller restores the game's state).
bool probe_mark(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame){
    uint64_t streak=0;{std::lock_guard<std::mutex> nb(g_nb.m);streak=g_nb.streak;} // lock order: g_nb.m before g_probe.m
    std::lock_guard<std::mutex> lock(g_probe.m);
    if(g_probe.verify&&g_probe.remaining)return false;
    if(!g_probe.remaining){
        const bool armed=na::capture::j2::Armed();
        (void)streak; // marker only as a fallback (coordinator 11:39): no automatic delivery session
        const bool start=false;
        if(start)g_probe.auto_done=true;
        if(start||armed)g_probe.start(false);
    }
    return probe_write_locked(l,dest,view_format,frame);
}

// Provisional crossing: mark the game's own image (no DLSS) right after the
// game's upscale step wrote it. Starts a verify session for `c` when none runs.
bool probe_verify_mark(ID3D12GraphicsCommandList* l,ID3D12Resource* dest,uint32_t view_format,uint64_t frame,const NativeCrossing& c,bool render_target){
    std::lock_guard<std::mutex> lock(g_probe.m);
    auto& p=g_probe;
    if(p.outcome)return false; // last session's result not applied yet
    if(p.verify&&p.target==c&&!p.remaining)return false; // all marks written: waiting for its readbacks and verdict
    if (!(p.target == c)) {
        // Different branches may appear on alternating frames. Let the
        // current candidate finish before lending the probe to another.
        if (p.verify && (!p.remaining || (frame >= p.last_verify_visit && frame - p.last_verify_visit < 32))) return false;
        p.verify_attempts = 0;
        p.last_verify_visit = 0;
    }
    if(!p.remaining||!p.verify||!(p.target==c)){
        if(p.remaining&&!p.verify)return false; // a delivery session is running
        p.start(true);p.target=c;
    }
    const bool marked = probe_write_locked(l,dest,view_format,frame,true,render_target);
    if (marked || p.last_verify_visit == 0) p.last_verify_visit = frame;
    return marked;
}

void probe_stats(char* out,size_t n){
    std::lock_guard<std::mutex> lock(g_probe.m);auto& p=g_probe;
    const auto& vote = p.votes[p.proved_layout];
    // Said explicitly when there is nothing to judge (the team 6a48746: no verdict from absence).
    if(!p.paired)std::snprintf(p.verdict,sizeof p.verdict,"%s",p.marked?"unresolved_no_paired_present":"unresolved_no_marked_delivery");
    std::snprintf(out,n,"sessions=%llu marked=%llu paired=%llu unpaired=%llu size_mismatch=%llu verified=%llu refuted=%llu steps=%u/%u/%u follow=%u/%u/%u invert=%u/%u/%u flat=%u/%u/%u verdict=%s",
        (unsigned long long)p.sessions,(unsigned long long)p.marked,(unsigned long long)p.paired,(unsigned long long)p.unpaired,(unsigned long long)p.size_mismatch,
        (unsigned long long)p.verified,(unsigned long long)p.refuted,
        vote.steps[0],vote.steps[1],vote.steps[2],vote.follow[0],vote.follow[1],vote.follow[2],
        vote.invert[0],vote.invert[1],vote.invert[2],vote.flat[0],vote.flat[1],vote.flat[2],p.verdict);
}

void reason(const char* r)
{
    std::snprintf(g.stats.reason, sizeof(g.stats.reason), "%s", r);
    auto& rc = g.stats.reason_counts;
    for (uint32_t i = 0; i < g.stats.reason_kinds; ++i)
        if (std::strncmp(rc[i].text, r, sizeof rc[i].text - 1) == 0) { ++rc[i].n; return; }
    if (g.stats.reason_kinds < sizeof rc / sizeof rc[0]) {
        auto& n = rc[g.stats.reason_kinds++];
        std::snprintf(n.text, sizeof n.text, "%s", r);
        n.n = 1;
    }
}
} // namespace dlaa12

void NativeProbePresent(ID3D12CommandQueue* queue, ID3D12Resource* frame, void(__stdcall* exec)(ID3D12CommandQueue*,UINT,ID3D12CommandList* const*), uint64_t ordinal, const void* source, bool await_result)
{
    int outcome=0;NativeCrossing target;
    bool native_present = false;
    if (g_native_discovery.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> trace_lock(g_trace.m);
        native_present = ordinal && source && g_trace.discovery_source == source && g_trace.discovery_queue == queue;
    }
    try{
        std::lock_guard<std::mutex> lock(g_probe.m);
        auto& p=g_probe;
        const bool native = p.target.native_depth != 0 && p.verify;
        if (native && !native_present) return;
        const auto matches = [&](const auto& mark) {
            return mark.submitted && (native ? mark.frame == ordinal : mark.frame == g.frame || mark.frame + 1 == g.frame);
        };
        probe_collect_locked();
        if(queue&&frame&&g.device&&!p.marks.empty()){
            for(auto& x:p.marks)if(!x.submitted&&x.lease&&x.lease.Ready(queue))x.submitted=true;
            // The submitted mark of this frame or the frame before it (Present ordinal vs record ordinal).
            auto mark=p.marks.rend();
            // Marks too old to pair are dropped (counted), so a session can end.
            for(auto it=p.marks.begin();it!=p.marks.end();)
                if(it->frame < (native ? ordinal : (g.frame > 2 ? g.frame-2 : 0))){++p.unpaired;it=p.marks.erase(it);}else ++it;
            mark=std::find_if(p.marks.rbegin(),p.marks.rend(),matches);
            const auto desc=frame->GetDesc();
            UINT layouts = desc.Width == p.expect_w && desc.Height == p.expect_h ? 1u : 0u;
            if (native && p.target.screen_region()) {
                if (desc.Width != p.target.ow || desc.Height != p.target.oh) layouts = 0;
                else if (!layouts) layouts = referee::PaddedLayouts(p.expect_w, p.expect_h, p.target.ow, p.target.oh);
            }
            if (mark != p.marks.rend() && !layouts) {
                ++p.size_mismatch;
                p.marks.clear();
                mark = p.marks.rend();
            }
            if(mark!=p.marks.rend()&&(p.fence||SUCCEEDED(g.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&p.fence))))){
                auto* slot=std::find_if(std::begin(p.slots),std::end(p.slots),[](const auto& s){return !s.busy;});
                bool ready=slot!=std::end(p.slots);
                if(ready&&!slot->alloc){
                    ready=SUCCEEDED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&slot->alloc)))&&
                          SUCCEEDED(g.device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,slot->alloc.Get(),nullptr,IID_PPV_ARGS(&slot->list)));
                    if(ready){
                        slot->list->Close();
                        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_READBACK;
                        D3D12_RESOURCE_DESC rd{};rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;rd.Width=DeliveryProbe::kLayouts*DeliveryProbe::kPoints*DeliveryProbe::kStride;rd.Height=1;rd.DepthOrArraySize=1;rd.MipLevels=1;rd.SampleDesc.Count=1;rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        ready=SUCCEEDED(g.device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&slot->rb)));
                    }
                    if(!ready){slot->alloc.Reset();slot->list.Reset();}
                }
                if(ready&&SUCCEEDED(slot->alloc->Reset())&&SUCCEEDED(slot->list->Reset(slot->alloc.Get(),nullptr))){
                    auto* l=slot->list.Get();
                    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=frame;b.Transition.Subresource=0;
                    b.Transition.StateBefore=D3D12_RESOURCE_STATE_PRESENT;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;l->ResourceBarrier(1,&b);
                    const UINT dx = UINT(desc.Width) - p.expect_w, dy = desc.Height - p.expect_h;
                    for (UINT layout = 0; layout < layouts; ++layout) {
                        const UINT ox = dx / 2 + layout % (1 + (dx & 1u));
                        const UINT oy = dy / 2 + layout / (1 + (dx & 1u));
                        for (UINT k = 0; k < DeliveryProbe::kPoints; ++k) {
                            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                            src.pResource = frame; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst.pResource = slot->rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                            dst.PlacedFootprint.Offset = (layout * DeliveryProbe::kPoints + k) * DeliveryProbe::kStride;
                            dst.PlacedFootprint.Footprint = {desc.Format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
                            const UINT x = ox + UINT(na::screen_marker::kAt[k][0] * float(p.expect_w));
                            const UINT y = oy + UINT(na::screen_marker::kAt[k][1] * float(p.expect_h));
                            const D3D12_BOX box{x, y, 0, x + 1, y + 1, 1};
                            l->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                        }
                    }
                    std::swap(b.Transition.StateBefore,b.Transition.StateAfter);l->ResourceBarrier(1,&b);
                    if(SUCCEEDED(l->Close())){
                        ID3D12CommandList* one[]{l};
                        if(exec)exec(queue,1,one);else queue->ExecuteCommandLists(1,one);
                        slot->fence=p.fence_next++;queue->Signal(p.fence.Get(),slot->fence);
                        slot->busy=true;slot->session=p.sessions;slot->value=mark->value;slot->frame=mark->frame;slot->format=desc.Format;
                        slot->await_source=await_result?source:nullptr;slot->await_ordinal=ordinal;slot->rejected=false;
                        slot->layouts = layouts;
                        if (slot->await_source) p.pending_result.store(true, std::memory_order_release);
                        p.marks.erase(std::next(mark).base());
                    }
                }
            }
        }
        probe_finish_verify_locked();
        if(p.outcome){outcome=p.outcome;target=p.outcome_target;p.outcome=0;}
    }catch(...){}
    if(outcome)apply_probe_outcome(outcome,target);
}

void NativeProbeResult(const void* source, uint64_t ordinal, bool accepted)
{
    if (!source || !g_probe.pending_result.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(g_probe.m);
    for (auto& slot : g_probe.slots) {
        if (!slot.busy || slot.await_source != source || slot.await_ordinal != ordinal) continue;
        slot.await_source = nullptr;
        slot.rejected = !accepted;
        if (!accepted) ++g_probe.unpaired;
    }
    g_probe.pending_result.store(std::any_of(std::begin(g_probe.slots), std::end(g_probe.slots),
        [](const auto& slot) { return slot.await_source != nullptr; }), std::memory_order_release);
}

void SetNativeTraceIntervalForTests(uint32_t presents, bool inspect_lighting)
{
    std::lock_guard<std::mutex> lock(g_trace.m);
    g_trace.learned_interval=presents?presents:900u;
    if (inspect_lighting && g_trace.native_resolution) {
        g_trace.find_lighting = true;
        g_trace.lighting_search_at = g_trace.presents;
        g_trace.refresh_requested.store(true, std::memory_order_relaxed);
    }
}

bool StartVerifiedLightingArmForTests()
{
    // The GPU fixture tests the placement adapter independently of the
    // decision tests. Give it an already measured baseline on its own scene.
    std::lock_guard<std::mutex> lock(g.m);
    std::lock_guard<std::mutex> trace_lock(g_trace.m);
    const auto& first = g_trace.lighting[0];
    if (!first.lighting_pair(g_trace.lighting[1]) || g.frame <= 64) return false;
    const auto now = GetTickCount64();
    const referee::PlacementTrial::Scope scope{first.scene, first.native_depth,
        g.router.Current().history_generation, na::observe::LiveSelectionVersion(), first.pso};
    referee::PlacementTrial trial;
    const uint64_t start = g.frame - 64;
    if (!trial.BeginVerified(scope, start, now)) return false;
    referee::TrialSample sample;
    sample.delivered = true;
    sample.observed_at = now;
    sample.width = first.ow;
    sample.height = first.oh;
    sample.configuration = 1;
    for (unsigned i = 0; i < referee::RouteTrial::samples; ++i) {
        sample.ordinal = start + referee::RouteTrial::warmup_frames + 2 + i;
        sample.change[13].fill(i % 2 ? -.25f : .25f);
        trial.Add(scope, trial.Ticket(sample.ordinal), sample, sample.ordinal, now);
    }
    if (!trial.UsesCandidate()) return false;
    g.placement_trial = std::move(trial);
    g.placement_lighting = first.pso;
    g_trace.active_lighting.store(first.pso, std::memory_order_release);
    g.resume_reset = true;
    return true;
}

void RequestDeliveryProbe()
{
    std::lock_guard<std::mutex> lock(g_probe.m);
    g_probe.auto_done=true; // an explicit session replaces the automatic one
    if(!g_probe.verify)g_probe.start(false);
}

void NativeTracePresent(ID3D12CommandQueue* queue, ID3D12Resource* frame, bool sdr_present, uint64_t ordinal, const void* source) {
    try{
        const bool reduced = g_native_reduced.load(std::memory_order_relaxed);
        bool native = false, submitted = false;
        uint64_t depth = 0, color = 0;
        NativeExtent picture{};
        if (!reduced && frame && ordinal && source && native_discovery_enabled()) {
            {
                std::lock_guard<std::mutex> state_lock(g.m);
                if (queue != g.queue.Get() || ordinal + 1 != g.frame) return;
                native = !g.latched && g.router.Current().route != na::j2::Route::Interceptor;
                submitted = g.submitted_frame == ordinal;
            }
            if (native) {
                bool requires_screen = false;
                na::observe::GetScreenSelection(&depth, &color, &requires_screen);
                const auto d = frame->GetDesc();
                picture = {uint32_t(d.Width), d.Height, uint32_t(d.Width), d.Height};
                native = color && depth && picture.ow && picture.oh;
                if (native && requires_screen) {
                    ComPtr<ID3D12Resource> input;
                    input.Attach(na::observe::AcquireResource(color));
                    const auto view = input ? input->GetDesc() : D3D12_RESOURCE_DESC{};
                    native = view.Width <= picture.ow &&
                        presentation::CenteredNativeRegion(uint32_t(view.Width), view.Height, picture.ow, picture.oh);
                    picture.rw = uint32_t(view.Width);
                    picture.rh = view.Height;
                }
            }
        }
        // Install before the first discovery window. A persisted setting also
        // starts observation at boot, before the game's early descriptors exist.
        if (native && !g_screen_discovery_installed.load(std::memory_order_acquire)) InstallScreenDiscovery();
        // A capture's frame record needs the same hooks for its few frames (below); installed here, outside the trace lock.
        // Live Frame Generation learns the HUD sheet the same way, from one traced frame, and keeps
        // copying it (and running the final draw again) every frame while it is on.
        bool live_learn = false;
        if (!reduced && frame && live_fg_on() && !live_variant_active()) {
            std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
            live_learn = g_live_hud.learn_after.Over(g_live_hud.presents, GetTickCount64());
        }
        if (!reduced && !native && frame && !g_record_stage && ((!g_record_done && na::capture::j2::Armed()) || live_learn) &&
            !g_screen_discovery_installed.load(std::memory_order_acquire)) InstallScreenDiscovery();
        std::lock_guard<std::mutex> lock(g_trace.m);
        if (g_trace.native_resolution != native || (native &&
            (g_trace.discovery_color != color || g_trace.discovery_depth != depth ||
             g_trace.discovery_extent.ow != picture.ow || g_trace.discovery_extent.oh != picture.oh ||
             g_trace.discovery_extent.rw != picture.rw || g_trace.discovery_extent.rh != picture.rh ||
             g_trace.discovery_queue != queue || g_trace.discovery_source != source))) {
            if (g_trace.learned.screen_region())
                na::observe::SetScreenSelectionProven(g_trace.learned.native_depth, g_trace.learned.scene, false);
            g_trace.native_resolution = native;
            g_trace.discovery_color = color;
            g_trace.discovery_depth = depth;
            g_trace.discovery_extent = picture;
            g_trace.discovery_queue = native ? queue : nullptr;
            g_trace.discovery_source = native ? source : nullptr;
            g_trace.previous = {}; g_trace.learned = {}; g_trace.learned_inputs.clear(); g_trace.learned_pso.store(0);
            g_trace.ClearLighting();
            g_trace.provisional = {}; g_trace.provisional_pso.store(0); g_trace.refuted.clear();
            g_trace.armed.store(false);
            g_trace.presents = g_trace.armed_at = 0;
            g_trace.empty_searches = 0;
            g_trace.discovery_misses = 0;
            std::lock_guard<std::mutex> probe_lock(g_probe.m);
            if (g_probe.target.native_depth) {
                ++g_probe.sessions; // prior readbacks may still retire, but cannot vote here
                g_probe.verify = false;
                g_probe.remaining = 0;
                g_probe.outcome = 0;
                g_probe.target = {};
                g_probe.marks.clear();
                g_probe.seq.clear();
            }
        }
        if (native && g_trace.learned.pso) {
            g_trace.discovery_misses = submitted ? 0 : g_trace.discovery_misses + 1;
            if (g_trace.discovery_misses >= 16) {
                if (g_trace.learned.screen_region())
                    na::observe::SetScreenSelectionProven(g_trace.learned.native_depth, g_trace.learned.scene, false);
                g_trace.learned = {};
                g_trace.learned_pso.store(0, std::memory_order_release);
                g_trace.refuted.clear();
                g_trace.discovery_misses = 0;
            }
        }
        g_native_discovery.store(native, std::memory_order_relaxed);
        if(!reduced && !native){
            // One traced frame per armed capture (F8), written and never analysed: every op in
            // submission order with its targets, so the record shows what the game draws after
            // our point (its finishing passes, its HUD, the last copy to the screen). The hooks
            // it needs are on for those frames only.
            const bool capture_armed=frame&&na::capture::j2::Armed();
            const bool live_keep=live_hud_frame(frame);
            if(!capture_armed&&!g_record_stage&&!live_learn)g_record_done=false;
            if(g_record_stage==3){ // the record is written; the sheet is copied each frame until the capture ends
                g_hud_sheet_taken.store(false,std::memory_order_release);
                if(capture_armed||live_keep)return;
                g_hud_sheet_id.store(0,std::memory_order_release);
                g_live_snapshot_k.store(-1,std::memory_order_release);
                g_record_stage=0;
                return;
            }
            if(g_record_stage||(capture_armed&&!g_record_done)||live_learn){
                const uint64_t shown=frame?uint64_t(na::observe::IdOf(frame)):0;
                if(shown&&!trace_is_presented(shown)){
                    g_trace.presented_ids[2].store(g_trace.presented_ids[1].load());
                    g_trace.presented_ids[1].store(g_trace.presented_ids[0].load());
                    g_trace.presented_ids[0].store(shown);
                }
                if(!g_record_stage){
                    g_trace.recs.clear();g_trace.frame.clear();g_trace.frames=0;g_trace.untraced=g_trace.traced_lists=0;g_trace.ops=0;g_trace.untraced_lists.clear();
                    g_trace.late_ops=g_trace.late_tabled=0;
                    g_capture_frame_record.store(true,std::memory_order_release);g_trace.armed.store(true);
                    g_record_stage=1;g_record_done=true;
                    return;
                }
                if(g_record_stage==1){ // this frame holds lists recorded before the hooks were on: start over
                    g_trace.frame.clear();g_trace.untraced=g_trace.traced_lists=0;g_trace.untraced_lists.clear();g_trace.late_ops=g_trace.late_tabled=0;
                    g_record_stage=2;return;
                }
                NativeExtent shown_size{};
                if(frame){const auto d=frame->GetDesc();shown_size={uint32_t(d.Width),d.Height,uint32_t(d.Width),d.Height};}
                trace_dump_frame(queue,shown,shown_size,ordinal);
                // The HUD sheet: walking back from the one write to the shown buffer, the output-size
                // target of the blended, depth-less draws right before it, when it is not the shown
                // buffer itself and nothing but that run wrote it in the frame.
                uint64_t sheet=0;uint32_t run=0,other=0;
                {
                    const auto& ops=g_trace.frame;size_t last=ops.size();
                    for(size_t i=ops.size();i-->0;){
                        bool hit=false;for(const auto& o:ops[i].out)if(o.id==shown)hit=true;
                        if(hit){last=i;break;}
                    }
                    for(size_t i=last;i<ops.size()&&i-->0;){
                        const auto& op=ops[i];
                        if(op.compute||op.transfer||op.out.empty())continue;
                        const auto& o=op.out[0];
                        if(!sheet){
                            if(!op.blend||op.depth||o.id==shown||o.w!=shown_size.ow||o.h!=shown_size.oh)break;
                            sheet=o.id;run=1;continue;
                        }
                        if(o.id==sheet&&op.blend&&!op.depth){++run;continue;}
                        break;
                    }
                    if(sheet)for(const auto& op:ops)for(const auto& o:op.out)if(o.id==sheet&&!(op.blend&&!op.depth))++other;
                }
                na::eventlog::Emit("hud_sheet","frame=%llu sheet=#%llu run=%u other_writes=%u -> %s",(unsigned long long)ordinal,(unsigned long long)sheet,run,other,
                    !sheet?"no sheet: the write to the shown buffer is not preceded by blended draws into another output-size target":
                    run<4?"not taken: fewer than 4 draws in the run":"copied at its first draw of each frame while the capture runs (hud_sheet_before_prev)");
                // Live Frame Generation: the same frame, judged by the shape rule (core/live_frame_gen.hpp),
                // which also needs the write to the shown picture to be a draw that can be run again.
                bool live_found=false;
                if(live_fg_on())live_found=live_hud_learn(shown,shown_size);
                g_trace.armed.store(false);g_capture_frame_record.store(false,std::memory_order_release);
                g_trace.recs.clear();g_trace.frame.clear();
                g_hud_sheet_taken.store(false,std::memory_order_release);
                g_hud_sheet_search.store(live_found,std::memory_order_release);
                g_hud_sheet_id.store(live_found||(capture_armed&&sheet&&run>=4)?sheet:0,std::memory_order_release);
                g_record_stage=3;
                return;
            }
            if(g_trace.armed.load()){g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();}
            g_trace.previous={};g_trace.learned={};g_trace.learned_inputs.clear();g_trace.learned_pso.store(0);
            if (g_trace.find_lighting || g_trace.lighting_pso.load(std::memory_order_relaxed)) g_trace.ClearLighting();
            g_trace.presents=g_trace.armed_at=0;g_trace.empty_searches=0;
            g_trace.refresh_at=0;g_trace.refresh_requested.store(false,std::memory_order_relaxed);
            return;
        }
        if (native) {
            // The screen discovery traces frames of its own, so the interface search shares its hooks and its traced
            // frame. (It used to stop here: a game whose picture the discovery keeps looking for all through play
            // could never have its interface found, and Frame Generation never made a picture.)
            if (g_record_stage == 1 || g_record_stage == 2) { // begun before the discovery came on; that trace is gone
                g_record_stage = 0;
                g_capture_frame_record.store(false, std::memory_order_release);
            }
            g_hud_sheet_taken.store(false, std::memory_order_release);
            if (!live_hud_frame(frame)) {
                g_hud_sheet_id.store(0, std::memory_order_release);
                g_live_snapshot_k.store(-1, std::memory_order_release);
                g_record_stage = 0;
            }
        }
        ++g_trace.presents;
        if (g_trace.find_lighting && g_trace.presents - g_trace.lighting_search_at > 480) {
            g_trace.find_lighting = false;
            if (g_trace.provisional.light_peer) {
                g_trace.provisional = {};
                g_trace.provisional_pso.store(0, std::memory_order_release);
            }
        }
        NativeExtent extent;
        { std::lock_guard<std::mutex> size_lock(g_up_m); extent=g_native_extent; }
        if (native) extent = picture;
        if (g_trace.learned.pso && (g_trace.learned.rw!=extent.rw || g_trace.learned.rh!=extent.rh ||
                                   g_trace.learned.ow!=extent.ow || g_trace.learned.oh!=extent.oh)) {
            // A live mode change invalidates image identities immediately. Do
            // not wait the 900-present maintenance interval with the old size.
            g_trace.previous={};g_trace.learned={};g_trace.learned_inputs.clear();g_trace.learned_pso.store(0);
            g_trace.ClearLighting();
            g_trace.provisional={};g_trace.provisional_pso.store(0);g_trace.refuted.clear();
            g_trace.armed.store(false);g_trace.armed_at=g_trace.presents>30?g_trace.presents-30:0;
            g_trace.empty_searches=0;
        }
        if(const uint64_t id=frame?uint64_t(na::observe::IdOf(frame)):0;id&&!trace_is_presented(id)){
            g_trace.presented_ids[2].store(g_trace.presented_ids[1].load());
            g_trace.presented_ids[1].store(g_trace.presented_ids[0].load());
            g_trace.presented_ids[0].store(id);
        }
        const uint64_t taa_now = taa12_present();
        if (g_trace.taa_only && taa12_off()) { // DLAA was switched off in the middle of one
            g_trace.taa_only=false;g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();
        }
        // A window of the TAA observer: armed like any trace, kept armed for its consecutive frames.
        const auto taa_arm = [&] {
            g_trace.taa_only=true;g_trace.hud_only=false;
            g_trace.taa_window.fetch_add(1,std::memory_order_relaxed);
            g_trace.recs.clear();g_trace.frame.clear();g_trace.frames=0;g_trace.untraced=g_trace.traced_lists=0;g_trace.ops=0;g_trace.untraced_lists.clear();
            g_trace.late_ops=g_trace.late_tabled=0;
            g_trace.armed.store(true); // armed_at is left: the discovery's own interval is not moved
        };
        if(!g_trace.armed.load()){
            g_trace.taa_only=false;
            const bool lighting_needed = g_trace.find_lighting && !g_trace.lighting_pso.load(std::memory_order_relaxed);
            const bool settled = native && g_trace.learned.pso && !lighting_needed;
            const bool taa_due = native && !live_learn && taa12_due(taa_now + 2);
            if (settled && !live_learn) {
                if (taa_due) taa_arm();
                return;
            }
            // First trace ~2 s after the scene is reduced, then every ~15 s.
            // Actual layout failures request one immediate observation. A
            // persistent unsupported layout gets at most one retry per120
            // presents, rather than tracing every failed frame.
            const bool refresh=g_trace.refresh_requested.load(std::memory_order_relaxed) &&
                (!g_trace.refresh_at || g_trace.presents-g_trace.refresh_at>=120u);
            const auto interval = lighting_needed ? 30u + (g_trace.traces & 1u) :
                g_trace.learned_pso.load() ? g_trace.learned_interval : g_trace.SearchInterval(GetTickCount64());
            if(live_learn || refresh || g_trace.presents-g_trace.armed_at>=interval){
                g_trace.taa_only=false;
                g_trace.hud_only=settled; // the picture is found: this frame is read for the interface alone
            if(refresh)g_trace.refresh_at=g_trace.presents;
                g_trace.refresh_requested.store(false,std::memory_order_relaxed);
                g_trace.recs.clear();g_trace.frame.clear();g_trace.frames=0;g_trace.untraced=g_trace.traced_lists=0;g_trace.ops=0;g_trace.untraced_lists.clear();
                g_trace.late_ops=g_trace.late_tabled=0;
                g_trace.armed_at=g_trace.presents;g_trace.armed.store(true);
            } else if (taa_due) {
                taa_arm();
            }
            return;
        }
        // The first frame after arming holds lists recorded before it: start over.
        if(++g_trace.frames==1){g_trace.frame.clear();g_trace.untraced=g_trace.traced_lists=0;g_trace.untraced_lists.clear();g_trace.late_ops=g_trace.late_tabled=0;return;}
        if(g_trace.taa_only){
            // A TAA observer frame: fed in submission order, then the next frame of the window (lists recorded
            // earlier and submitted again stay known: their records are kept until the window ends).
            const bool keep=taa12_feed(taa_now,frame?uint64_t(na::observe::IdOf(frame)):0,color,depth,picture.rw,picture.rh);
            g_trace.frame.clear();g_trace.untraced=g_trace.traced_lists=0;g_trace.untraced_lists.clear();g_trace.late_ops=g_trace.late_tabled=0;
            g_trace.ops=0; // the op cap is per frame
            if(!keep){g_trace.taa_only=false;g_trace.armed.store(false);g_trace.recs.clear();}
            return;
        }
        if(live_learn){
            const auto d=frame->GetDesc();
            uint64_t sheet=0;
            const uint64_t shown=uint64_t(na::observe::IdOf(frame));
            if(live_hud_learn(shown,{uint32_t(d.Width),d.Height,uint32_t(d.Width),d.Height})){
                std::lock_guard<std::mutex> hud_lock(g_live_hud.m);sheet=g_live_hud.sheet;
            }
            g_hud_sheet_search.store(sheet!=0,std::memory_order_release);
            g_hud_sheet_id.store(sheet,std::memory_order_release);
            g_record_stage=3; // kept if the discovery goes off again
        }
        if(g_trace.hud_only){g_trace.hud_only=false;g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();return;}
        g_trace.result[0]=0;
        trace_analyze(queue,frame?uint64_t(na::observe::IdOf(frame)):0,sdr_present);
        g_trace.refresh_requested.store(false,std::memory_order_relaxed);
        ++g_trace.traces;g_trace.armed.store(false);g_trace.recs.clear();g_trace.frame.clear();
        g_trace.NoteSearch(GetTickCount64());
        na::eventlog::Emit("native_trace","%s empty_searches=%u",g_trace.result,g_trace.empty_searches);
    }catch(...){g_trace.armed.store(false);}
}

} // namespace na::j2
