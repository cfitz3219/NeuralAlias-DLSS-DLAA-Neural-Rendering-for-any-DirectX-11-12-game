#include "host_dx12/j2/live_dlaa_parts.hpp"

namespace na::j2 {

namespace dlaa12 {
// Quality stability gate: consecutive deliverable frames required before DLSS is written.
// 0: DLSS is written whenever the route can; the gate then
// only counts misses (gate{drops}) so a drop-out is visible in the log.
uint32_t g_quality_warmup = 0;

LateInputCopy g_late_input_copy;

// Never destroyed: at process exit the observation hooks' own state may already
// be gone, and releasing D3D12 objects then would call into them.
State& g = *new State;

std::atomic<bool> g_render_small{false};

// I1.4: clears of the selected scene depth recorded since the last present (record time, any thread).
std::atomic<uint64_t> g_clear_watch{0};

std::atomic<uint32_t> g_depth_clears{0};

// Render-small: presents in a row shown stretched (no DLSS). A stretched frame shows the
// jittered picture as it is, so jitter stops after a few of them and resumes with DLSS.
std::atomic<uint32_t> g_small_stretch_streak{0};

std::atomic<ExecuteFn> g_forward{nullptr}; // the host's original ExecuteCommandLists (for PresentUpscale)

// P4-4 upscale target: set by Stage P / tests from any thread, read at recording.
std::mutex g_up_m;

UpscaleTarget g_up;
std::atomic<bool> g_native_bridge{false},g_native_reduced{false},g_native_discovery{false};
std::atomic<bool> g_screen_discovery_installed{false};

// A capture's frame record in a route without screen discovery (the inline route, a folded level):
// while set, the operation hook records the armed frame's ops and nothing else changes.
std::atomic<bool> g_capture_frame_record{false};

std::atomic<uint64_t> g_taa12_pass{0};      // the temporal pass's pipeline while there is something to do at it (0: nothing)
std::atomic<bool> g_taa12_met{false};       // there has been such a pass in this run: until then no draw asks about one (the marks
std::atomic<bool> g_taa12_early{false};     // DLAA may be asked for in a list recorded after the scene's: the scene's own recording is kept at its close
std::atomic<uint32_t> g_taa12_share{0};     // what taa12_ask answers from: the way | the game's shift is known << 8 | the picture is the pass's own << 9 | its cycle << 16
std::atomic<bool> g_taa12_foretold{false};  // the game's shift on the coming frame is known (core ShiftForecast)
std::atomic<bool> g_taa12_quiet{false};     // our own sample stays out of this frame: the game's is being measured
std::atomic<uint64_t> g_taa12_frame{0};     // g.frame, for the recording threads
HudSheetGrab g_hud_sheet;
std::atomic<uint32_t> g_hud_sheet_skip{0};
std::atomic<uint64_t> g_hud_sheet_id{0};
std::atomic<bool> g_hud_sheet_taken{false};
std::atomic<bool> g_hud_sheet_search{false}; // a live sheet needs a qualified copy point

// ---- Route B live Frame Generation: the HUD-free picture (see live_dlaa.hpp) ----------------
std::atomic<bool> g_live_fg{false};

LiveHud g_live_hud;

// hudfree/snapshot-before-interface active: the k-th draw into the shown picture in a recording is the first interface draw (-1 = off).
std::atomic<int64_t> g_live_snapshot_k{-1};

NativeExtent g_native_extent; // under g_up_m
NativeBridgeCounters& g_nb=*new NativeBridgeCounters;
uint64_t g_full_scan_frame = ~uint64_t{0}; // under g.m: the frame whose camera needed a full search (find_camera_scan)
uint64_t g_camera_ticks = 0;                 // under g.m: time spent looking for the camera so far (QueryPerformanceCounter)

// ---- Debug view (the motion-vector audit) ---------------------------------
// Replaces the DLAA result with a picture of what DLAA was given, so it can be
// judged in the game: 1 motion (hue = direction, brightness = speed, 4 px = full;
// black = no motion), 2 fine motion (0.2 px = full: reveals sub-pixel false
// motion on a still camera), 3 depth (banded). White = non-finite motion (no direction
// hue is ever white; magenta is the right-and-up hue, which misled the first Anno read).
std::atomic<int> g_debug_view{0};

// Both DX12 routes keep disjoint descriptor slots on their shared device.
sharpen::Pass g_sharpen;

sharpen::Picture g_sharpen_stretched; // the finished picture of a frame DLSS did not upscale
FoldPass g_fold;
SceneBallot g_ballot;

// A failure that can pass by itself (motion vectors that could not be built once, a list that was
// rejected once) used to stop DLAA or upscaling until the game was restarted. Those stops are tried
// again after a wait that grows (core/retry_ladder.hpp); three in a row and it stays stopped. Stops
// where the game's own drawing state could not be put back are NOT tried again: staying off is the
// safe answer there.
std::mutex g_latch_retry_m;

na::retry::Ladder g_latch_retry;
bool g_latch_retryable = false;
std::atomic<uint64_t> g_ic_ticks[kIcCount]{}, g_ic_calls{0}, g_ic_deep{0}, g_ic_max{0};
} // namespace dlaa12

namespace {
// Projection window, read by the scissor hook on game recording threads (no g.m there).
std::atomic<bool> g_window_enabled{false};

std::atomic<bool> g_window_scissor{false};
std::atomic<bool> g_window_scissor_wanted{true}; // [j2] window_scissor (default on)
std::atomic<uint64_t> g_window_depth{0};
std::atomic<uint32_t> g_window_ew{0}, g_window_eh{0};

void hud_sheet_grab(ID3D12GraphicsCommandList* l,uint64_t sheet) noexcept
{
    try{
        std::lock_guard<std::mutex> lock(g_hud_sheet.m);
        const uint64_t list_id=uint64_t(na::observe::IdOf(l)),recording=na::observe::ListRecording(l);
        if(g_hud_sheet.refused)return;
        if(g_hud_sheet_search.load(std::memory_order_relaxed)){
            if(list_id!=g_hud_sheet.edge_list||recording!=g_hud_sheet.edge_recording){
                g_hud_sheet.edge.Reset();g_hud_sheet.edge_list=list_id;g_hud_sheet.edge_recording=recording;g_hud_sheet.edge_copies=0;
            }
            // Interface-like exactly as the traced frame was read (trace_op): blended, no depth test.
            na::observe::DrawInfo di{};
            const bool known=na::observe::ListDrawState(l,di);
            const bool interface_like=known&&di.blend_mask!=0&&di.blend_mask!=NA_UNKNOWN_U32&&di.depth_enable!=1;
            if(g_hud_sheet.edge.Draw(interface_like)){ // a new run: an older copy of this recording is not this run's
                g_hud_sheet.streak.Begin();
                if(g_hud_sheet.list_id==list_id&&g_hud_sheet.recording==recording){
                    g_hud_sheet.list_id=g_hud_sheet.recording=0;
                    g_hud_sheet.last_refusal="the interface run was shorter than its learned copy point this frame";
                }
            }
            if(!interface_like||!g_hud_sheet.streak.Draw(g_hud_sheet_skip.load(std::memory_order_relaxed)))return;
            if(g_hud_sheet.edge_copies>=na::fglive::kMaxRunCopies){ // not an interface layout: this recording gives no picture
                if(g_hud_sheet.list_id==list_id&&g_hud_sheet.recording==recording)g_hud_sheet.list_id=g_hud_sheet.recording=0;
                g_hud_sheet.last_refusal="the picture switches between scene and interface draws too often in one command list to copy it each time";
                return;
            }
            ++g_hud_sheet.edge_copies;
        }else if(list_id&&list_id==g_hud_sheet.list_id&&recording==g_hud_sheet.recording)return; // once per recording
        if(na::observe::ListInRenderPass(l)){g_hud_sheet.last_refusal="the HUD is drawn inside a render pass, where no copy may be recorded";return;}
        ComPtr<ID3D12Resource> r;r.Attach(na::observe::AcquireResource(static_cast<na_object_id>(sheet)));
        if(!r)return;
        const auto d=r->GetDesc();
        if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||d.SampleDesc.Count!=1||d.DepthOrArraySize!=1){g_hud_sheet.refused=true;return;}
        if(!g_hud_sheet.copy){
            ComPtr<ID3D12Device> dev;if(FAILED(l->GetDevice(IID_PPV_ARGS(&dev))))return;
            D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC cd=d;cd.Flags=D3D12_RESOURCE_FLAG_NONE;cd.MipLevels=1;cd.Alignment=0;
            if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&cd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&g_hud_sheet.copy)))){g_hud_sheet.refused=true;return;}
        }else{
            const auto c=g_hud_sheet.copy->GetDesc();
            if(c.Width!=d.Width||c.Height!=d.Height||c.Format!=d.Format){g_hud_sheet.refused=true;return;} // a changed sheet ends the grab; the copy is never replaced under a recorded list
        }
        // The sheet is the bound render target of the draw about to be recorded.
        na::gputime::Begin(l,1); // live Frame Generation: part of the HUD work's cost
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=r.Get();b.Transition.Subresource=0;
        b.Transition.StateBefore=D3D12_RESOURCE_STATE_RENDER_TARGET;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
        l->ResourceBarrier(1,&b);
        D3D12_TEXTURE_COPY_LOCATION dst{},src{};dst.pResource=g_hud_sheet.copy.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource=r.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        l->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        std::swap(b.Transition.StateBefore,b.Transition.StateAfter);
        l->ResourceBarrier(1,&b);
        na::gputime::End(l,1);
        g_hud_sheet.has=true;++g_hud_sheet.grabs;g_hud_sheet.list_id=list_id;g_hud_sheet.recording=recording;
        g_hud_sheet_taken.store(true,std::memory_order_release);
    }catch(...){}
}

D3D12_RESOURCE_BARRIER live_barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b, UINT sub = 0)
{
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition = {r, sub, a, b};
    return t;
}

void live_copy0(ID3D12GraphicsCommandList* l, ID3D12Resource* dst, ID3D12Resource* src)
{
    D3D12_TEXTURE_COPY_LOCATION d{}, s{};
    d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}

const char* lookup_name(na::fglive::Lookup l) { return l == na::fglive::Lookup::Known ? "known" : l == na::fglive::Lookup::Absent ? "none" : "unavailable"; }

// The sheet's state at the final draw, from the records of THIS recording only (core/live_frame_gen.hpp
// ResolveSheetState has the proof). `diag` gets every lookup's answer for the log.
na::fglive::SheetState live_sheet_state(ID3D12GraphicsCommandList* l, uint64_t sheet_id, ID3D12Resource* sheet, bool same_recording, char* diag, size_t n)
{
    using na::fglive::Lookup;
    na::fglive::SheetStateInputs in;
    in.same_recording_as_copy = same_recording;
    uint32_t st = 0;
    in.whole.lookup = na::observe::ListLastState(l, static_cast<na_object_id>(sheet_id), &st) ? Lookup::Known : Lookup::Unavailable;
    in.whole.state = st;
    st = 0;
    switch (na::observe::ListStateSub(l, static_cast<na_object_id>(sheet_id), 0, &st)) {
    case na::observe::StateLookup::Known: in.sub0 = {Lookup::Known, st}; break;
    case na::observe::StateLookup::Absent: in.sub0 = {Lookup::Absent, 0}; break;
    default: in.sub0 = {Lookup::Unavailable, 0}; break;
    }
    if (in.whole.lookup != Lookup::Known && in.sub0.lookup == Lookup::Absent) in.whole.lookup = Lookup::Absent; // nothing named it at all
    D3D12_RESOURCE_STATES ts{};
    const auto ev = na::nr::states::Inspect(l, sheet, ts);
    if (ev == na::nr::states::Evidence::Known) in.tracker = {Lookup::Known, static_cast<uint32_t>(ts)};
    else if (ev == na::nr::states::Evidence::NoTransition) in.tracker = {Lookup::Absent, 0};
    else in.tracker = {Lookup::Unavailable, 0};
    bool observed = false, coverage = false, evidence = false;
    const bool flags = na::observe::ListStateFlags(l, &observed, &coverage, &evidence);
    snprintf(diag, n, "whole=%s(0x%X) sub0=%s(0x%X) tracker=%s(0x%X,%s) list{known=%d observed=%d coverage=%d evidence=%d} same_recording=%d",
             lookup_name(in.whole.lookup), in.whole.state, lookup_name(in.sub0.lookup), in.sub0.state, lookup_name(in.tracker.lookup),
             in.tracker.state, na::nr::states::Name(ev), flags ? 1 : 0, observed ? 1 : 0, coverage ? 1 : 0, evidence ? 1 : 0, same_recording ? 1 : 0);
    return na::fglive::ResolveSheetState(in);
}

// At the game's final draw into the shown picture (called before it is recorded): run it once
// more into our own target with the sheet's contents swapped for this recording's pre-HUD copy,
// then put the sheet back. Every refusal happens before anything is recorded, so the game's draw
// always sees its own sheet. The hook runs in HostWorkScope (our commands are host work).
void live_hud_redraw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t sheet_id, uint64_t shown_id) noexcept
{
    try {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        if (list_id && list_id == g_live_hud.tried_list && recording == g_live_hud.tried_recording) return; // one attempt per recording
        g_live_hud.tried_list = list_id;
        g_live_hud.tried_recording = recording;
        ++g_live_hud.attempts_at_present;
        if (g_live_hud.restore_failed) { live_hud_skip("the game's render target could not be put back once; the HUD-free picture is off for this session"); return; }
        if (g_live_hud.refused) { live_hud_skip("the HUD-free picture's textures could not be made on the graphics card"); return; }
        if (call.indirect) { live_hud_skip("the game's final draw takes its arguments from the graphics card (indirect), so it cannot be run again"); return; }
        na::observe::DrawInfo di{};
        if (!na::observe::ListDrawState(l, di)) { live_hud_skip("the final draw's state is not known"); return; }
        if (!di.restorable) { live_hud_skip("the game's render target could not be restored after a second draw (not tracked)"); return; }
        if (di.rt_count != 1 || di.pso_rt_count > 1) { live_hud_skip("the final draw writes more than one picture"); return; }
        if (di.ds || (di.dsv_format && di.depth_enable != 0)) { live_hud_skip("the final draw uses a depth buffer"); return; }
        std::lock_guard<std::mutex> sheet_lock(g_hud_sheet.m);
        const bool same_recording = g_hud_sheet.copy && list_id && g_hud_sheet.list_id == list_id && g_hud_sheet.recording == recording;
        if (!g_hud_sheet.copy || (!same_recording && g_hud_sheet.list_id == 0)) { live_hud_skip(g_hud_sheet.last_refusal); return; }
        ComPtr<ID3D12Resource> sheet, shown;
        sheet.Attach(na::observe::AcquireResource(static_cast<na_object_id>(sheet_id)));
        shown.Attach(na::observe::AcquireResource(static_cast<na_object_id>(shown_id)));
        if (!sheet || !shown) { live_hud_skip("the HUD sheet or the shown picture has gone"); return; }
        char diag[256];
        const auto resolved = live_sheet_state(l, sheet_id, sheet.Get(), same_recording, diag, sizeof diag);
        if (!g_live_hud.barrier_logged) { // once: what the records say about the sheet at the first final draw
            g_live_hud.barrier_logged = true;
            na::eventlog::Emit("fg_hud", "sheet #%llu at the first final draw: %s -> %s%s", static_cast<unsigned long long>(sheet_id), diag,
                               resolved.known ? "state 0x" : "refused: ", resolved.known ? "" : resolved.why);
            if (resolved.known) na::eventlog::Emit("fg_hud", "sheet state 0x%X from the %s", resolved.state, resolved.source);
        }
        if (!resolved.known) {
            char why[112];
            snprintf(why, sizeof why, "HUD sheet state not proven: %.90s", resolved.why);
            live_hud_skip(why);
            static uint64_t logged_at = 0; // the full record now and then (the reason line above appears once per change)
            if (g_live_hud.skipped - logged_at >= 600 || !logged_at) { logged_at = g_live_hud.skipped; na::eventlog::Emit("fg_hud", "state lookups: %s", diag); }
            return;
        }
        const uint32_t shown_state = D3D12_RESOURCE_STATE_RENDER_TARGET; // it is the bound render target of this draw
        const auto sd = sheet->GetDesc(), bd = shown->GetDesc();
        ComPtr<ID3D12Device> dev;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) { live_hud_skip("no device"); return; }
        const DXGI_FORMAT view = di.rtv_format ? static_cast<DXGI_FORMAT>(di.rtv_format) : bd.Format;
        const auto pd = g_hud_sheet.copy->GetDesc();
        if (pd.Width != sd.Width || pd.Height != sd.Height || pd.Format != sd.Format) { live_hud_skip("the HUD sheet changed size or format since it was learned"); return; }
        // A size or format change (resize, mode switch) replaces our textures; the old ones may still
        // be read by lists in flight, so they live on for a while.
        if (g_live_hud.save) {
            const auto c = g_live_hud.save->GetDesc();
            if (c.Width != sd.Width || c.Height != sd.Height || c.Format != sd.Format) { g_live_hud.retired.push_back({g_live_hud.save, g_live_hud.presents + 16}); g_live_hud.save.Reset(); }
        }
        if (g_live_hud.target) {
            const auto c = g_live_hud.target->GetDesc();
            if (c.Width != bd.Width || c.Height != bd.Height || c.Format != bd.Format) {
                g_live_hud.retired.push_back({g_live_hud.target, g_live_hud.presents + 16}); g_live_hud.target.Reset();
                g_live_hud.rtv_format = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!g_live_hud.save || !g_live_hud.target || !g_live_hud.rtv || g_live_hud.rtv_format != view) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (!g_live_hud.save) {
                D3D12_RESOURCE_DESC cd = sd; cd.Flags = D3D12_RESOURCE_FLAG_NONE; cd.MipLevels = 1; cd.Alignment = 0;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_live_hud.save)))) {
                    g_live_hud.refused = true; live_hud_skip("the HUD sheet's spare copy could not be made"); return;
                }
            }
            if (!g_live_hud.target) {
                D3D12_RESOURCE_DESC td = bd; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; td.MipLevels = 1; td.Alignment = 0;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_live_hud.target)))) {
                    g_live_hud.refused = true; live_hud_skip("the HUD-free picture could not be made"); return;
                }
                g_live_hud.target->SetName(L"NeuralAlias HUD-free picture");
            }
            if (!g_live_hud.rtv) {
                D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_live_hud.rtv)))) { g_live_hud.refused = true; live_hud_skip("no render-target view"); return; }
            }
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = view;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            dev->CreateRenderTargetView(g_live_hud.target.Get(), &rv, g_live_hud.rtv->GetCPUDescriptorHandleForHeapStart());
            g_live_hud.rtv_format = view;
        }
        const auto S = static_cast<D3D12_RESOURCE_STATES>(resolved.state);
        constexpr auto CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12Resource* pre = g_hud_sheet.copy.Get();
        ID3D12Resource* save = g_live_hud.save.Get();
        ID3D12Resource* target = g_live_hud.target.Get();
        na::gputime::Begin(l, 2);
        // 1. keep the sheet as the HUD left it; 2. put the pre-HUD copy in its place.
        { D3D12_RESOURCE_BARRIER b = live_barrier(sheet.Get(), S, CS); if (S != CS) l->ResourceBarrier(1, &b); }
        live_copy0(l, save, sheet.Get());
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), CS, CD), live_barrier(pre, CD, CS)}; l->ResourceBarrier(2, b); }
        live_copy0(l, sheet.Get(), pre);
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), CD, S), live_barrier(pre, CS, CD)}; l->ResourceBarrier(S != CD ? 2 : 1, S != CD ? b : b + 1); }
        // 3. a draw that blends onto the shown picture needs the same background under it.
        const bool blended = di.blend_class != 1;
        if (blended) {
            ++g_live_hud.blended;
            D3D12_RESOURCE_BARRIER b[2] = {live_barrier(shown.Get(), static_cast<D3D12_RESOURCE_STATES>(shown_state), CS), live_barrier(target, RT, CD)};
            l->ResourceBarrier(2, b);
            live_copy0(l, target, shown.Get());
            D3D12_RESOURCE_BARRIER a[2] = {live_barrier(shown.Get(), CS, static_cast<D3D12_RESOURCE_STATES>(shown_state)), live_barrier(target, CD, RT)};
            l->ResourceBarrier(2, a);
        }
        // 4. the same draw into our picture, then the game's own target back.
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_live_hud.rtv->GetCPUDescriptorHandleForHeapStart();
        l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        if (call.kind == na::observe::ShaderKind::DrawIndexed)
            l->DrawIndexedInstanced(UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), INT(call.args[3]), UINT(call.args[4]));
        else
            l->DrawInstanced(UINT(call.args[0]), UINT(call.args[1]), UINT(call.args[2]), UINT(call.args[3]));
        const bool restored = na::observe::RestoreBindingState(l, false, false, 0, true, false, false);
        // 5. the sheet as the HUD left it, before the game's own draw reads it.
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), S, CD), live_barrier(save, CD, CS)}; l->ResourceBarrier(S != CD ? 2 : 1, S != CD ? b : b + 1); }
        live_copy0(l, sheet.Get(), save);
        { D3D12_RESOURCE_BARRIER b[2] = {live_barrier(sheet.Get(), CD, S), live_barrier(save, CS, CD)}; l->ResourceBarrier(S != CD ? 2 : 1, S != CD ? b : b + 1); }
        na::gputime::End(l, 2);
        if (!restored) {
            // The game's draw would land in our picture: never again this session (and say so).
            g_live_hud.restore_failed = true;
            live_hud_skip("the game's render target could not be put back after the second draw; the HUD-free picture is switched off");
            na::eventlog::Emit("fg_hud", "FIRST FAILURE render target restore after the HUD-free draw (frame's final draw may be lost once)");
            return;
        }
        ++g_live_hud.redraws;
        g_live_hud.done_list = list_id;
        g_live_hud.done_recording = recording;
        if (!g_live_hud.first_ok_logged) {
            g_live_hud.first_ok_logged = true;
            na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free draw recorded (sheet state 0x%X from the %s; %s background; render target restored)",
                               resolved.state, resolved.source, blended ? "copied" : "no");
        }
        if (g_live_hud.variant == static_cast<uint32_t>(na::fglive::HudVariant::SheetAfterScene))
            snprintf(g_live_hud.method, sizeof g_live_hud.method, "%s", na::fglive::HudVariantName(na::fglive::HudVariant::SheetAfterScene));
        else
            snprintf(g_live_hud.method, sizeof g_live_hud.method, "hudfree/sheet-redraw: the HUD-free picture by running the game's final draw again%s",
                     blended ? " (over its background)" : "");
    } catch (...) {}
}

// hudfree/snapshot-before-interface: just before the first interface draw on the shown picture (its bound render target, so in
// RENDER_TARGET state there), copy it into our HUD-free picture. Everything happens in the game's own
// recording, in order; the game's render target binding is not touched.
void live_hud_snapshot(ID3D12GraphicsCommandList* l, uint64_t shown_id) noexcept // caller holds g_live_hud.m
{
    try {
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        if (list_id && list_id == g_live_hud.tried_list && recording == g_live_hud.tried_recording) return; // one attempt per recording
        g_live_hud.tried_list = list_id;
        g_live_hud.tried_recording = recording;
        ++g_live_hud.attempts_at_present;
        if (g_live_hud.refused) { live_hud_skip("the HUD-free picture's textures could not be made on the graphics card"); return; }
        ComPtr<ID3D12Resource> shown;
        shown.Attach(na::observe::AcquireResource(static_cast<na_object_id>(shown_id)));
        if (!shown) { live_hud_skip("the shown picture has gone"); return; }
        const auto bd = shown->GetDesc();
        if (bd.SampleDesc.Count != 1) { live_hud_skip("the shown picture is multisampled"); return; }
        ComPtr<ID3D12Device> dev;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) { live_hud_skip("no device"); return; }
        if (g_live_hud.target) {
            const auto c = g_live_hud.target->GetDesc();
            if (c.Width != bd.Width || c.Height != bd.Height || c.Format != bd.Format) {
                g_live_hud.retired.push_back({g_live_hud.target, g_live_hud.presents + 16}); g_live_hud.target.Reset();
                g_live_hud.rtv_format = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!g_live_hud.target) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = bd; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; td.MipLevels = 1; td.Alignment = 0;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&g_live_hud.target)))) {
                g_live_hud.refused = true; live_hud_skip("the HUD-free picture could not be made"); return;
            }
            g_live_hud.target->SetName(L"NeuralAlias HUD-free picture");
        }
        constexpr auto RT = D3D12_RESOURCE_STATE_RENDER_TARGET, CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12Resource* target = g_live_hud.target.Get();
        na::gputime::Begin(l, 2);
        D3D12_RESOURCE_BARRIER b[2] = {live_barrier(shown.Get(), RT, CS, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES), live_barrier(target, RT, CD)};
        l->ResourceBarrier(2, b);
        live_copy0(l, target, shown.Get());
        D3D12_RESOURCE_BARRIER a[2] = {live_barrier(shown.Get(), CS, RT, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES), live_barrier(target, CD, RT)};
        l->ResourceBarrier(2, a);
        na::gputime::End(l, 2);
        ++g_live_hud.redraws;
        ++g_live_hud.snapshots;
        g_live_hud.done_list = list_id;
        g_live_hud.done_recording = recording;
        if (!g_live_hud.first_ok_logged) {
            g_live_hud.first_ok_logged = true;
            na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free picture copied just before the first interface draw (hudfree/snapshot-before-interface)");
        }
    } catch (...) {}
}

// The k-th draw into a shown picture in this recording (counted per list and recording).
void live_hud_count_draw(ID3D12GraphicsCommandList* l, uint64_t rt, int64_t k) noexcept
{
    try {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        if (!g_live_hud.learned || !live_hud_is_shown(rt)) return;
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        LiveHud::Count* c = nullptr;
        for (auto& e : g_live_hud.counts) if (e.list == list_id) { c = &e; break; }
        if (!c) { c = &g_live_hud.counts[list_id % 16]; *c = {list_id, recording, 0}; }
        if (c->recording != recording) { c->recording = recording; c->draws = 0; }
        if (c->draws == uint32_t(k)) live_hud_snapshot(l, rt);
        ++c->draws;
    } catch (...) {}
}

// From J2's ExecuteCommandLists: the HUD-free picture becomes usable once the recording that drew
// it is submitted (queue order is certain there).
void live_hud_submitted(UINT count, ID3D12CommandList* const* lists)
{
    if (!g_live_fg.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    if (!g_live_hud.done_list) return;
    for (UINT i = 0; i < count; ++i) {
        if (!lists[i] || uint64_t(na::observe::IdOf(lists[i])) != g_live_hud.done_list) continue;
        if (na::observe::ListRecording(lists[i]) != g_live_hud.done_recording) continue;
        g_live_hud.fresh = true;
        g_live_hud.fresh_present = g_live_hud.presents;
        ++g_live_hud.submitted;
        g_live_hud.done_list = g_live_hud.done_recording = 0;
        if (!g_live_hud.first_submit_logged) { g_live_hud.first_submit_logged = true; na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free picture submitted"); }
        return;
    }
}

thread_local ID3D12GraphicsCommandList* t_native_hint=nullptr;
thread_local uint64_t t_native_color=0,t_native_depth=0;

// Audit 2026-11-06: the hint survives non-qualifying operations (bloom,
// luminance, SSR reading the same colour) for a bounded number of operations
// in the SAME recording, instead of being spent on the first draw after the
// bind. Each examined operation must itself read the scene colour.
thread_local uint64_t t_native_recording=0;

thread_local uint32_t t_native_budget=0;
constexpr uint32_t kNativeHintOps=24;
void depth_feed_locked(UINT upto); // below, with the rest of the depth direction evidence

struct DebugPass {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT inc = 0;
    bool tried = false, ok = false;
} g_dbg;

constexpr char kDebugHlsl[] = R"(
Texture2D<float2> t_mv : register(t0);
Texture2D<float> t_depth : register(t1);
RWTexture2D<float4> u_out : register(u0);
cbuffer C : register(b0) { uint mode; float scale; uint w; uint h; uint iw; uint ih; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    uint2 p = id.xy * uint2(iw, ih) / uint2(w, h); // output pixel -> render pixel (P4-4)
    float3 c;
    if (mode == 3) {
        float d = t_depth[p];
        c = frac(d * float3(1.0, 16.0, 256.0));
    } else {
        float2 v = t_mv[p];
        if (any(isnan(v)) || any(isinf(v))) { c = float3(1, 1, 1); }
        else {
            float a = atan2(v.y, v.x) / 6.2831853;
            float3 hue = saturate(abs(frac(a + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
            c = hue * saturate(length(v) * scale);
        }
    }
    u_out[id.xy] = float4(c, 1.0);
})";

bool debug_init()
{
    if (g_dbg.tried) return g_dbg.ok;
    g_dbg.tried = true;
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 2;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 1;
    r[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable.NumDescriptorRanges = 2;
    p[0].DescriptorTable.pDescriptorRanges = r;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = 6;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(g.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dbg.root))))
        return false;
    if (FAILED(::na::shader_cache::Compile(kDebugHlsl, sizeof(kDebugHlsl) - 1, "j2_debug.hlsl", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_dbg.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_dbg.pso)))) return false;
    // Slots 0..kRing-1: the in-frame DLAA evaluation; kRing..2*kRing-1: render-small's DLSS at Present.
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 2 * 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dbg.heap)))) return false;
    g_dbg.inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dbg.ok = true;
    return true;
}

// ---- Jitter shift ----------
// DLSS is told a jitter the game's colour does not carry (our raster write never reaches the
// picture), so it moves the picture by the declared offset every frame: the shake. The colour
// DLSS gets is therefore resampled by that offset first (Catmull-Rom, 16 taps, render size), so
// the declared jitter and the colour agree and the output stands still. Depth and motion are
// unchanged (a sub-pixel shift of depth would invent values at silhouettes). [j2] jitter_shift:
// 1 on, -1 the opposite sign (if a run shows the sign is wrong), 0 off.
struct JitterShift {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap; // kRing * 2 slots x (t0, u0)
    UINT inc = 0;
    bool tried = false, ok = false;
} g_jshift;

constexpr char kJitterShiftHlsl[] = R"(
Texture2D<float4> t_in : register(t0);
RWTexture2D<float4> u_out : register(u0);
SamplerState s_lin : register(s0);
cbuffer C : register(b0) { uint w; uint h; float jx; float jy; };
float4 tap(float2 uv) { return t_in.SampleLevel(s_lin, uv, 0); }
// Catmull-Rom with 9 bilinear fetches (the usual 16-tap reduction).
float4 catmull(float2 pos) {
    float2 c = floor(pos - 0.5) + 0.5, f = pos - c;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2, off12 = w2 / w12;
    float2 t0 = c - 1.0, t3 = c + 2.0, t12 = c + off12;
    float2 sz = float2(w, h);
    float4 r = 0;
    r += tap(float2(t0.x, t0.y) / sz) * w0.x * w0.y;  r += tap(float2(t12.x, t0.y) / sz) * w12.x * w0.y;  r += tap(float2(t3.x, t0.y) / sz) * w3.x * w0.y;
    r += tap(float2(t0.x, t12.y) / sz) * w0.x * w12.y; r += tap(float2(t12.x, t12.y) / sz) * w12.x * w12.y; r += tap(float2(t3.x, t12.y) / sz) * w3.x * w12.y;
    r += tap(float2(t0.x, t3.y) / sz) * w0.x * w3.y;  r += tap(float2(t12.x, t3.y) / sz) * w12.x * w3.y;  r += tap(float2(t3.x, t3.y) / sz) * w3.x * w3.y;
    return r;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= w || id.y >= h) return;
    const float2 pos = float2(id.xy) + 0.5 - float2(jx, jy); // DLSS: sample taken at centre - jitter
    float4 v = catmull(pos);
    const float4 n = t_in[id.xy];
    // Catmull-Rom can ring slightly: keep each channel inside the 3x3 range of the source.
    float4 mn = n, mx = n;
    [unroll] for (int j = -1; j <= 1; ++j) [unroll] for (int i = -1; i <= 1; ++i) {
        const float4 s = t_in[clamp(int2(id.xy) + int2(i, j), int2(0, 0), int2(w - 1, h - 1))];
        mn = min(mn, s); mx = max(mx, s);
    }
    u_out[id.xy] = clamp(v, mn, mx);
})";

bool jshift_init()
{
    if (g_jshift.tried) return g_jshift.ok;
    g_jshift.tried = true;
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 1;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 1;
    r[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable.NumDescriptorRanges = 2;
    p[0].DescriptorTable.pDescriptorRanges = r;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = 4;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err, code;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(g.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_jshift.root))))
        return false;
    if (FAILED(::na::shader_cache::Compile(kJitterShiftHlsl, sizeof(kJitterShiftHlsl) - 1, "j2_jitter_shift.hlsl", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_jshift.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_jshift.pso)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 2 * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_jshift.heap)))) return false;
    g_jshift.inc = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_jshift.ok = true;
    return true;
}

// Frame start: the mode this frame's scene draws are drawn for. Coarse shading, the larger jitter
// and the sharper texture bias are asked for only while folded frames are really being delivered,
// so a stopped or switched-off DLAA never leaves the game's own picture drawn in blocks.
void fold_advance(bool running)
{
    if (!g_fold.vrs_checked && g.device) {
        g_fold.vrs_checked = true;
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6{};
        g_fold.vrs_ok = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof o6)) &&
                        o6.VariableShadingRateTier != D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
        g_fold.st.shading.store(g_fold.vrs_ok ? 1u : 0u);
        na::eventlog::Emit("fold", "coarse shading %s on this graphics card (tier %d)", g_fold.vrs_ok ? "is available" : "is NOT available: Quality and Performance are refused (not faster than DLAA without it)",
                           static_cast<int>(o6.VariableShadingRateTier));
    }
    // Going back to DLAA is immediate at the evaluate (Handover::Begin), so the frame that carries it is
    // already drawn as a DLAA frame: build fb0d69cd drew it with the folded jitter and told DLAA 0.875.
    const bool back_to_dlaa = na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed) == 0;
    const na::fold::Mode m = running && !Paused() && !back_to_dlaa ? g_fold.pass.hand.shown : na::fold::Mode::Off;
    g_fold.frame_mode = m;
    g_fold.spacing = na::fold::JitterSpacing(m, na::fold::ModeFrom(na::settings::Get().j2_fold_mode.load(std::memory_order_relaxed)));
    const uint32_t rate = g_fold.vrs_ok ? na::fold::ShadingRateFor(m) : 0u;
    if (rate != g_fold.rate_set) {
        na::observe::SetSceneCoarseShading(rate);
        g_fold.rate_set = rate;
        g_fold.rate_frame = g.frame;
        na::eventlog::Emit("fold", "block shading asked: rate=%u (0 none, 4 = 2x1, 5 = 2x2) from frame %llu", rate, static_cast<unsigned long long>(g.frame));
    }
    {   // The tester's jitter changes were not in the f98ae48c log: say every change here.
        static int last_on = -1; static int last_pattern = -1;
        const int on = g.jitter_on ? 1 : 0;
        const int pattern = static_cast<int>(na::settings::Get().j2_jitter_r2.load(std::memory_order_relaxed));
        if (on != last_on || pattern != last_pattern) {
            last_on = on; last_pattern = pattern;
            na::eventlog::Emit("fold", "jitter setting: on=%d pattern=%s level=%s", on, pattern ? "R2" : "Halton", na::fold::Name(m));
        }
    }
    // The LOD bias follows the level that is on screen (settings::LodBias: Quality -1.58, Performance -2.25
    // as totals, DLAA -1.00).
    const uint32_t small_level = SmallWindowLevel(); // DLSS runs at Present there: `running` says nothing about it
    const int extra = small_level ? int(small_level)
        : m == na::fold::Mode::Quality ? 1 : m == na::fold::Mode::Performance ? 2 : 0; // the level's number
    if (extra != g_fold.mip_extra) {
        g_fold.mip_extra = extra;
        na::settings::Get().j2_level_shown.store(static_cast<uint32_t>(extra), std::memory_order_relaxed);
        if (!Paused() && na::observe::GetMipLiveStats().enabled)
            na::observe::SetSamplerMipBiasLive(na::settings::LodBias(na::settings::Get()));
    }
}

bool ensure_device(ID3D12CommandQueue* q)
{
    if (g.device && g.queue.Get() == q) return true;
    if (g.device) { reason("Live DLAA follows one queue; another queue submitted the scene."); return false; }
    ComPtr<ID3D12Device> dev;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    g.device = dev;
    g.queue = q;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return false;
    const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
    for (auto& s : g.slots) {
        if (FAILED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&s.alloc))) ||
            FAILED(dev->CreateCommandList(0, type, s.alloc.Get(), nullptr, IID_PPV_ARGS(&s.list))))
            return false;
        s.list->Close();
    }
    return true; // the motion passes are made together with DLSS: dlss_on
}

// The motion, game-motion and replay passes: shader compiles, 563 ms in the same first start.
struct MotionPasses {
    na::motion::gpu::Arbiter arbiter;
    na::j2::game_motion::Feed game_motion;
    na::j2::replay_motion::Pass replay;
    bool arbiter_ok = false, game_motion_ok = false, replay_ok = false;
    void Make(ID3D12Device* device, const char* where)
    {
        const uint64_t began = GetTickCount64();
        arbiter_ok = arbiter.Init(device, kRing);
        game_motion_ok = game_motion.Init(device, kRing);
        replay_ok = replay.Init(device);
        na::eventlog::Emit("first_setup", "api=dx12 the motion, game-motion and replay passes were made on %s in %llu ms (arbiter=%d game_motion=%d replay=%d)",
                           where, static_cast<unsigned long long>(GetTickCount64() - began), arbiter_ok ? 1 : 0, game_motion_ok ? 1 : 0, replay_ok ? 1 : 0);
    }
};

// NVIDIA's runtime takes over two seconds to start (2234 ms in a DirectX 12 game, Dec 22). As on DX11 (native_d3d11's
// first set-up) that happens on a thread of its own: the game goes on drawing, and until DLSS is there its frames are
// left as it drew them. `device` is only compared; everything but `state` is under g.m, except `passes`, which belongs
// to the start's own thread until `state` says Finished.
struct DlssStart {
    enum : int { Idle, Running, Finished, Abandoned }; // Abandoned: still running for a device the game let go of
    std::atomic<int> state{Idle};
    ID3D12Device* device = nullptr;
    bool retried = false; // this start is one the Referee still waits to hear about
    std::unique_ptr<MotionPasses> passes;
};

DlssStart& TheDlssStart() { static auto* s = new DlssStart; return *s; } // outlives a start still running at exit

// DLSS on J2's device (our own NGX instance, data in %TEMP%\NeuralAlias-ngx).
bool dlss_on()
{
    DlssStart& start = TheDlssStart();
    if (const int now = start.state.load(std::memory_order_acquire); now == DlssStart::Running || now == DlssStart::Abandoned) {
        reason("DLSS is starting beside the game; its frames are left as it drew them meanwhile.");
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, path);
    if (!n || n >= MAX_PATH - 20) { reason("No folder for DLSS data."); return false; }
    wcscat_s(path, L"NeuralAlias-ngx");
    CreateDirectoryW(path, nullptr);
    const uint64_t began = GetTickCount64();
    na::dlss::SetUpscalerWanted(na::upscaler::FromStored(na::settings::Get().j2_upscaler.load())); // DLSS | FSR 3.1, this game's stored choice
    // The same rule as on DX11 (core/retry_ladder.hpp): a start that failed is made again after 5, 15 and
    // 60 seconds, then it stays off. Before this the device was remembered as failed and never tried again.
    static na::retry::Ladder start_retry; // every caller holds g.m
    if (start.state.load(std::memory_order_acquire) == DlssStart::Finished && start.device != g.device.Get()) {
        start.passes.reset();
        start.state.store(DlssStart::Idle, std::memory_order_release); // it was for a device the game no longer uses
    }
    const uint64_t now_ms = GetTickCount64();
    bool retried = start.retried;
    if (start_retry.down && start.state.load(std::memory_order_acquire) == DlssStart::Idle) {
        auto retry = start_retry;
        if (!retry.MayRun(now_ms, &retried) ||
            !na::referee_ledger::BeginChange(na::referee::Control::StartRetry, 1, 1,
                "the failed start finished its wait and can be tried again")) return false;
        start_retry = retry;
        na::dlss::ForgetFailedStart();
        na::eventlog::Emit("first_setup", "api=dx12 DLSS did not start earlier; the start is made again (try %u)", start_retry.retries);
    }
    const bool inline_start = na::first_setup::InlineForTests().load(std::memory_order_relaxed) || na::dlss::InlineForTests();
    if (!g.dlss_ready && !inline_start && start.state.load(std::memory_order_acquire) == DlssStart::Idle) {
        start.device = g.device.Get();
        start.retried = retried;
        start.passes.reset();
        start.state.store(DlssStart::Running, std::memory_order_release);
        try {
            if (!g.passes_made) start.passes = std::make_unique<MotionPasses>();
            std::thread([device = g.device, folder = std::wstring(path), passes = start.passes.get(),
                         working = std::make_shared<na::first_setup::Working>()] {
                na::dlss::BackgroundThreadInit(); // our own D3D12 work, never the game's
                if (passes) passes->Make(device.Get(), "a thread of their own");
                auto& own = TheDlssStart();
                bool ok = false;
                if (own.state.load(std::memory_order_acquire) == DlssStart::Running) { // else the game let go of the device meanwhile
                    const uint64_t from = GetTickCount64();
                    ok = na::dlss::EnsureOn(device.Get(), folder.c_str());
                    na::eventlog::Emit("first_setup", "api=dx12 DLSS %s on its own thread in %llu ms; the game went on drawing", ok ? "started" : "did NOT start",
                                       static_cast<unsigned long long>(GetTickCount64() - from));
                }
                int running = DlssStart::Running;
                if (!own.state.compare_exchange_strong(running, DlssStart::Finished)) {
                    own.passes.reset(); // nothing of ours keeps a lost device alive, or stands in the way of the next one
                    if (ok) na::dlss::LetGoUnused(device.Get());
                    own.state.store(DlssStart::Idle, std::memory_order_release);
                }
            }).detach();
            reason("DLSS is starting beside the game; its frames are left as it drew them meanwhile.");
            return false;
        } catch (...) { /* no thread: started here, as before */ }
    }
    if (!g.passes_made) {
        // Not made beside the game (a test, or no thread to be had): made here.
        if (start.state.load(std::memory_order_acquire) != DlssStart::Finished || !start.passes) {
            start.passes = std::make_unique<MotionPasses>();
            start.passes->Make(g.device.Get(), "the game's thread");
        }
        g.arbiter = std::move(start.passes->arbiter); g.arbiter_ok = start.passes->arbiter_ok;
        g.game_motion = std::move(start.passes->game_motion); g.game_motion_ok = start.passes->game_motion_ok;
        g.replay = std::move(start.passes->replay); g.replay_ok = start.passes->replay_ok;
        g.passes_made = true;
    }
    start.passes.reset();
    // Started beside the game: this only takes the answer. Its device is already the bound one, or remembered as failed.
    const bool on = na::dlss::EnsureOn(g.device.Get(), path);
    start.state.store(DlssStart::Idle, std::memory_order_release);
    start.retried = false;
    if (on) start_retry.Reset();
    else if (!start_retry.down) start_retry.Fail(now_ms);
    {
        static int told = -1; // the Referee's ledger: DLSS start running or down
        if (retried || told != int(on)) {
            told = int(on);
            na::referee_ledger::Judge(na::referee::Control::StartRetry, true, on ? 0u : 1u, false, false);
        }
    }
    {
        static unsigned said = 0;
        const uint64_t ms = GetTickCount64() - began;
        if (said < 4 && (ms >= 20 || !on)) {
            ++said;
            na::eventlog::Emit("first_setup", "api=dx12 the game's thread waited %llu ms for DLSS to start (%s)", static_cast<unsigned long long>(ms), on ? "started" : "did NOT start");
        }
    }
    if (!on) { reason("DLSS did not start on this device (see DLSS details)."); return false; }
    g.dlss_ready = true;
    return true;
}

// Carry out the route selector's decision (under g.m): inline mode for the inline
// trigger, device + DLSS ready for it, and a history reset when the route changes.
void apply_route_locked(ID3D12CommandQueue* queue)
{
    const auto& d = g.router.Current();
    // Inline is armed only after at least one scene frame was observed under this
    // decision: the trigger matches the boundary learned from a completed frame, and
    // a list recorded before any frame closed has nothing to match (legacy timing).
    const bool native_recording = g.inl.valid && g.inl.history.native_delivery;
    g.inline_mode = native_recording || verified_native_reader() || g_native_reduced.load(std::memory_order_relaxed) ||
                    (d.route == na::j2::Route::Inline && d.scene_frames > 0);
    g.stats.inline_mode = g.inline_mode ? 1u : 0u;
    if (d.history_generation != g.route_gen_applied) {
        g.route_gen_applied = d.history_generation;
        if (d.history_generation > 1) ++g.stats.history_resets; // the first route is not a reset
        g.resume_reset = true;   // output of the old route must not feed the new one
        if (!native_recording && !g_native_reduced.load(std::memory_order_relaxed)) {
            if (g.inl.valid) na::capture::j2::Discard(g.inl.history.capture, true);
            g.inl.valid = false; g.inl_redirected = false; // an inline recording from the old route is not committed
        }
        g.waiting_scene = {};
        g.scene_batches_target = 0;
    }
    // Ready before the game RECORDS the next scene list (the inline trigger runs then).
    // Only from Execute (queue given): it runs inside a host-work scope, so NGX's own
    // submissions are not routed back into J2. From Present they would re-enter
    // Execute while g.m is held.
    if (queue && (d.route == na::j2::Route::Inline || g_native_discovery.load(std::memory_order_relaxed)) && !g.dlss_ready) {
        if (!g.device) ensure_device(queue);
        if (g.device) dlss_on();
    }
}

// Lists [fed, upto) of the batch being submitted become part of this frame's evidence. g.m held.
void depth_feed_locked(UINT upto)
{
    auto& b = g.depth_batch;
    if (upto > b.sums.size()) upto = static_cast<UINT>(b.sums.size());
    for (; b.fed < upto; ++b.fed) g.depth_dir.NoteSummed(b.sums[b.fed]);
}

// The batch has gone to the queue whole. What no hand-over cut off belongs to the frame as well,
// unless the frame's scene is already handed over. g.m held.
void depth_batch_close_locked()
{
    if (!g.depth_post_scene) depth_feed_locked(UINT_MAX);
    g.depth_batch = State::DepthBatch{};
}

// Execute, before anything is forwarded: read the depth facts of exactly the recordings in this
// batch. An inline hand-over recorded in one of them is being submitted with it: that list counts
// up to the hand-over only, and closes the frame's evidence. g.m held.
void depth_batch_open_locked(ID3D12CommandList* const* lists, UINT count, uint64_t selected_depth)
{
    depth_batch_close_locked();
    if (!g.depth_evidence || !selected_depth) return;
    if (g.depth_fed_id != selected_depth) { // another depth: what was gathered is not about it
        g.depth_dir.EndFrame();
        g.depth_fed_id = selected_depth;
    }
    auto& b = g.depth_batch;
    b.lists = lists;
    b.submission = g.stats.submissions;
    b.sums.reserve(count);
    UINT handed = 0; // one past the list that carries a submitted inline hand-over
    for (UINT i = 0; i < count; ++i) {
        na::native11::DepthEvidence e{};
        if (lists[i]) {
            if (!handed && g.inl.valid && g.inl.history.depth_inline && g.inl.history.depth_id == selected_depth &&
                lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec) {
                e = g.inl.history.depth_prefix;
                handed = i + 1;
            } else e = depth_facts(na::observe::ListDepthWriteEvidence(lists[i], selected_depth));
        }
        b.sums.push_back(e);
    }
    if (handed && !g.depth_post_scene) {
        depth_feed_locked(handed);
        g.depth_post_scene = true;
    }
}

// Present: the frame's submitted evidence is complete. The rule advances once, on that. g.m held.
void depth_frame_end_locked()
{
    if (g.depth_evidence) {
        depth_batch_close_locked();
        if (g.depth_fed_id) g.depth_dir.Decide(g.depth_fed_id);
        g.depth_dir.EndFrame();
        g.stats.depth_flips = g.depth_dir.Flips();
    }
    g.depth_post_scene = false;
}

struct ReplayUse final : na::observe::ReplayUse {
    na::nr::native::RecordingLease lease;
    bool Ready(ID3D12CommandQueue* queue) const override { return lease.Ready(queue); }
    bool Retired() const override { return lease.Retired(); }
    bool Completed() const override { return lease.Completed(); }
};

std::shared_ptr<na::observe::ReplayUse> retain_replay(ID3D12GraphicsCommandList* list)
{
    static const auto marker = std::make_shared<int>();
    auto lease = na::nr::native::RetainRecording(list, marker);
    if (!lease) return {};
    auto use = std::make_shared<ReplayUse>();
    use->lease = std::move(lease);
    return use;
}

// Depth reads ([j2] depth_reads): only while viewport jitter is supplying the samples (with the game's own
// jitter, or none, the game's depth is what its lighting expects). Raster tracking lets the game's targets,
// viewports and scissors be handed back after the twin's one draw.
void update_depth_reads()
{
    const bool running = g.submitted_frame && g.frame <= g.submitted_frame + 2;
    const bool want = running && vpj_mode() && g.jitter_on && taa12_ours();
    static bool on = false;
    if (want && !on) na::observe::SetRasterStateTracking(true);

    on = want;
    uint64_t depth = 0, color = 0;
    na::observe::GetLiveSelection(&depth, &color);
    na::observe::HostWorkScope own;
    na::j2::depth_reads::Tick(g.queue.Get(), depth, want,
        na::referee_ledger::Permission(na::referee::Control::DepthCopy, 1));
    static uint64_t next_log = 0, logs = 0;
    if (want && g.frame >= next_log) {
        next_log = g.frame + (logs ? 600 : 120);
        ++logs;
        char line[640];
        na::j2::depth_reads::Format(line, sizeof line);
        na::eventlog::Emit("depth_reads", "%s", line);
    }
}

void update_draw_replay()
{
    // Every route feeds it: DLAA inside the game's own list, and in our list put between the game's.
    // Matrix jitter would sit inside the clip positions (not removed yet), so it takes viewport jitter.
    const bool able = g.submitted_frame && g.frame <= g.submitted_frame + 2 && g.replay_ok && vpj_mode();
    // Replay decides for itself whether it runs (flow enough, nothing moving, frame rate at the floor).
    na::replay_auto::Frame(false, able, [] {
        na::observe::DrawReplayStats d{};
        na::observe::GetDrawReplayStats(&d);
        return na::replay_auto::Known{d.movers_on ? int64_t(d.movers) : -1, d.reports};
    });

    const bool replay = able && na::settings::Get().j2_draw_replay.load(std::memory_order_relaxed) != 0;
    static bool replay_on = false;
    if (replay_on != replay) {
        replay_on = replay;
        if (replay) na::observe::SetRasterStateTracking(true);
    }
    na::observe::SetDrawReplayBudget(na::settings::Get().j2_replay_budget.load(std::memory_order_relaxed));
    na::observe::SetDrawReplayMovers(na::settings::Get().j2_replay_movers.load(std::memory_order_relaxed) != 0);
    na::observe::SetDrawReplay(replay ? g.frame : 0, retain_replay);
    {   // Off for a few seconds: its buffers are given back (made again when replay is next on).
        static ULONGLONG off_since = 0;
        static bool released = true; // nothing is made before replay is first on
        if (replay) { off_since = 0; released = false; }
        else if (!released) {
            if (!off_since) off_since = GetTickCount64();
            else if (GetTickCount64() - off_since > 3000) released = na::observe::ReleaseDrawReplayBuffers();
        }
    }
    {
        static uint64_t next_log = 0, logs = 0;
        if (replay && g.frame >= next_log) {
            next_log = g.frame + (logs ? 600 : 120);
            ++logs;
            na::observe::DrawReplayStats d{};
            na::observe::GetDrawReplayStats(&d);
            const auto p = g.replay.GetStats();
            na::eventlog::Emit("draw_replay", "noted=%llu built=%llu build_failed=%llu replayed=%llu verts=%llu not_ready=%llu twin_queued=%llu building=%llu twin_failed=%llu no_recipe=%llu hash_mismatch=%llu untwinned=%llu topology=%llu stages=%llu overflow=%llu other_list=%llu taken=%llu take_unclaimed=%llu take_other_list=%llu take_sealed=%llu segments=%llu pending_segments=%llu pending_stamped=%llu stamps=%llu reuse_unretired=%llu slots=%llu gates{%s} | frames=%llu fed=%llu draws=%llu prev_draws=%llu exact=%llu unmatched=%llu raster_verts=%llu checked=%llu gpu_read=%llu gpu_nonzero=%llu gpu_samples=%llu gpu_last=%u last_draws=%u last_pairs=%u fed_now=%d",
                (unsigned long long)d.noted, (unsigned long long)d.built, (unsigned long long)d.build_failed, (unsigned long long)d.replayed,
                (unsigned long long)d.vertices, (unsigned long long)d.not_ready, (unsigned long long)d.twin_queued, (unsigned long long)d.twin_building,
                (unsigned long long)d.twin_failed, (unsigned long long)d.no_recipe, (unsigned long long)d.hash_mismatch, (unsigned long long)d.untwinned,
                (unsigned long long)d.topology, (unsigned long long)d.stages, (unsigned long long)d.overflow,
                (unsigned long long)d.other_list, (unsigned long long)d.taken, (unsigned long long)d.take_unclaimed,
                (unsigned long long)d.take_other_list, (unsigned long long)d.take_sealed,
                (unsigned long long)d.segments, (unsigned long long)d.pending_segments,
                (unsigned long long)d.pending_stamped, (unsigned long long)d.stamps, (unsigned long long)d.reuse_unretired, (unsigned long long)d.slots, d.gates,
                (unsigned long long)p.frames, (unsigned long long)p.fed, (unsigned long long)p.draws, (unsigned long long)p.prev_draws,
                (unsigned long long)p.matched_exact, (unsigned long long)p.unmatched, (unsigned long long)p.verts, (unsigned long long)p.checked,
                (unsigned long long)p.gpu_read, (unsigned long long)p.gpu_nonzero, (unsigned long long)p.gpu_samples, p.gpu_last,
                p.last_draws, p.last_pairs, g.replay_fed_frame && g.replay_fed_frame + 2 >= g.frame ? 1 : 0);
            g.replay.SayUnmatched("dx12");
            // The vertex budget: how many draws the sample left out, and why the rest were not replayed.
            na::eventlog::Emit("draw_replay_budget", "budget=%llu threshold=%u of 65536 not_sampled=%llu draw_too_large=%llu frame_full=%llu copies=%llu replayed=%llu verts=%llu",
                (unsigned long long)d.budget, d.budget_threshold, (unsigned long long)d.not_sampled, (unsigned long long)d.draw_too_large,
                (unsigned long long)d.frame_full, (unsigned long long)d.copies, (unsigned long long)d.replayed, (unsigned long long)d.vertices);
            // VARIANT: replay/movers-first (core/replay_movers.hpp). What a frame replays now (since the
            // last line), who it is spent on, and what the pass could compare its draws with.
            {
                static uint64_t last_frames = 0, last_verts = 0, last_mover = 0, last_probe = 0;
                const uint64_t frames = p.frames > last_frames ? p.frames - last_frames : 0;
                const auto per = [&](uint64_t now, uint64_t before) { return frames && now > before ? (now - before) / frames : 0ull; };
                na::eventlog::Emit("draw_replay_movers", "variant=replay/movers-first on=%d movers=%llu suspects=%llu promoted=%llu let_go=%llu "
                    "a_frame_now{verts=%llu mover_verts=%llu rotating_share_verts=%llu over %llu frames} mover_draws=%llu movers_left_out=%llu reports=%llu "
                    "compared_with{camera=%llu screen_fit=%llu nothing=%llu} read=%llu samples{seen=%llu apart=%llu}",
                    d.movers_on ? 1 : 0, (unsigned long long)d.movers, (unsigned long long)d.suspects, (unsigned long long)d.promoted, (unsigned long long)d.let_go,
                    (unsigned long long)per(d.vertices, last_verts), (unsigned long long)per(d.mover_verts, last_mover),
                    (unsigned long long)per(d.probe_verts, last_probe), (unsigned long long)frames,
                    (unsigned long long)d.mover_draws, (unsigned long long)d.movers_left_out, (unsigned long long)d.reports,
                    (unsigned long long)p.learn_camera, (unsigned long long)p.learn_screen, (unsigned long long)p.learn_none,
                    (unsigned long long)p.learn_read, (unsigned long long)p.learn_visible, (unsigned long long)p.learn_apart);
                last_frames = p.frames; last_verts = d.vertices; last_mover = d.mover_verts; last_probe = d.probe_verts;
            }
        }
    }
}

// Frame start: the sample this frame's scene draws get, only while DLAA (or upscaling) is
// producing frames, so a stopped DLAA never leaves the game's picture moving.
void vpj_advance()
{
    const bool running = !settings::ComparisonBaseline() && g.submitted_frame && g.frame <= g.submitted_frame + 2;
    fold_advance(running && g.w);
    if (!vpj_mode() || !g.jitter_on || !running || !g.w) {
        na::observe::SetStillMeshJitter(false);
        na::observe::SetSceneViewportJitter(0, 0.f, 0.f);
        return;
    }
    bool still_meshes = false;
    const neural_alias::JitterSample js = jitter_sample(++g.vpj_phase, jitter_phases());
    uint8_t amount = referee::normal_jitter;
    if (g.recovery_swapchain && !settings::Get().j2_debug_jitter.load(std::memory_order_relaxed) &&
        settings::Get().j2_viewport_jitter.load(std::memory_order_relaxed) >= 0 &&
        g.recovery.ToolInUse() == referee::RecoveryTool::None &&
        !g.placement_trial.Comparison().Active() && g.frame == g.submitted_frame + 1 &&
        taa12_ours()) { // no sample of ours: no amount of it to try
        const auto& route = g.router.Current();
        using Path = referee::shadow::Path;
        const auto path = route.route == Route::Inline ? Path::Inline :
                          route.route == Route::Between ? Path::Between : Path::None;
        uint64_t depth = 0, color = 0;
        na::observe::GetLiveSelection(&depth, &color);
        amount = referee::gpu::SceneJitterAmount(g.recovery_swapchain, path, color, depth,
                                                 route.history_generation, g.submitted_frame);
        // VARIANT: referee/sample-locked-dropout
        // The Referee's reaction to pixels that drop out on some samples: the meshes the fixed rule
        // left on the game's grid take the sample too, and the sample stays at full strength while
        // it tries or keeps that (a weaker sample would hide the dropouts it is checking for).
        still_meshes = referee::gpu::SceneStillMeshes(g.recovery_swapchain, path, color, depth,
            route.history_generation, g.submitted_frame);
        if (still_meshes) amount = referee::normal_jitter;
    }
    na::observe::SetStillMeshJitter(still_meshes);
    {   // VARIANT: jitter/scene-overlays | jitter/depth-tested-only: the Referee's overlay watch decides (on unless
        // dropouts followed the move); it reads the last frame's counts.
        static uint64_t moved_before = 0, left_before = 0;
        const auto vps = na::observe::GetViewportJitterStats();
        const uint64_t left = na::observe::UnjitteredSceneMeshes();
        referee::gpu::NoteSceneMeshes(referee::shadow::Path::Inline, vps.overlay_moved - moved_before, left - left_before);
        moved_before = vps.overlay_moved;
        left_before = left;
        const char* why = nullptr;
        const bool overlays = !g.recovery_swapchain || referee::gpu::SceneOverlays(g.recovery_swapchain, referee::shadow::Path::Inline, &why);
        na::observe::SetSceneOverlayJitter(overlays, why);
        // VARIANT: referee/coverage-trial: the draws left off the jitter since the last frame, by class, to the
        // Referee; its classes back to the producers.
        uint64_t left_by[na::referee::kLeftClasses];
        na::observe::LeftByClass(left_by);
        referee::gpu::NoteLeftByClass(referee::shadow::Path::Inline, left_by);
        const auto decision = referee::gpu::LastCoverageDecision(referee::shadow::Path::Inline);
        na::observe::SetCoverage(referee::gpu::CoverageMoveMask(referee::shadow::Path::Inline), decision.trial, decision.decisions,
                                 decision.cls, decision.kept);
    }
    auto& e = g.vpj[g.frame % 8];
    // A folded scene's sample covers a whole block, not one pixel (core/fold_shading.hpp).
    const auto fold_block = g_fold.spacing.block;
    const auto fold_pick = g_fold.spacing.pick;
    // VARIANT: jitter/ramp-after-restart: no offset on the first frame after a history restart, then back in steps.
    const float ramp = neural_alias::RestartJitterScale(g.since_restart + 1, settings::Get().j2_restart_ramp.load(std::memory_order_relaxed));
    if (ramp < 1.f) ++g.stats.restart_ramped;
    const float strength = (amount * .01f) * ramp;
    const auto own = taa12_own(g.frame, js.x_pixels * strength, js.y_pixels * strength); // beside the game's own
    e = {g.frame, static_cast<float>(own.px[0]) + na::fold::KeptPixelCentring(fold_block.x, fold_pick.x),
                  static_cast<float>(own.px[1]) + na::fold::KeptPixelCentring(fold_block.y, fold_pick.y), amount,
                  own.fills, {static_cast<float>(own.game[0]), static_cast<float>(own.game[1])}};
    // Exactly what the draws will carry, so the request and the drawn sample compare equal.
    e.x = std::round(e.x * na::observe::kSceneViewportJitterUnits) / na::observe::kSceneViewportJitterUnits;
    e.y = std::round(e.y * na::observe::kSceneViewportJitterUnits) / na::observe::kSceneViewportJitterUnits;
    // The viewport is widened by the largest offset this spacing can give (the first column and row stay drawn).
    na::observe::SetSceneViewportJitter(g.frame, e.x, e.y, na::fold::RasterBorder(g_fold.spacing) + static_cast<float>(na::taa::FillBorder(taa12_ask())));
    ++g.stats.vpj_frames;
}

// True when a retryable stop's wait is over (the caller clears the stop).
bool retryable_latch_due()
{
    std::lock_guard<std::mutex> lock(g_latch_retry_m);
    if (!g_latch_retryable) return false;
    bool retried = false;
    if (!g_latch_retry.MayRun(GetTickCount64(), &retried)) return false;
    g_latch_retryable = false;
    na::eventlog::Emit("j2_session", "trying again after a stop (try %u)", g_latch_retry.retries);
    return true;
}

void note_late_frame()
{
    static const char* const kMode[] = {"none", "class", "pair", "barrier", "boundary", "between", "between_entry", "known_ending"};
    static const char* const kWhere[] = {"?", "same_list", "later_list", "later_batch"};
    char one[200];
    const bool have = g.late_frame == g.frame;
    std::snprintf(one, sizeof one, "%llu:%s%s/op=%u/prod=%llu/ctx=%llu->late{%s pso=%llu depth=%u writes=%u} ",
        static_cast<unsigned long long>(GetTickCount64() / 100 % 100000000), kMode[g.fired_mode < 8 ? g.fired_mode : 0],
        g.fired_barrier_event ? "@barrier" : "", static_cast<unsigned>(g.fired_class.op),
        (unsigned long long)g.fired_producer, (unsigned long long)g.fired_context,
        have ? kWhere[g.late_where < 4 ? g.late_where : 0] : "?", have ? (unsigned long long)g.late_pso : 0ull,
        have && g.late_depth ? 1u : 0u, have ? g.late_writes : 0u);
    char merged[sizeof g.stats.late_detail];
    std::snprintf(merged, sizeof merged, "%s%s", one, g.stats.late_detail); // newest first, keep what fits
    std::memcpy(g.stats.late_detail, merged, sizeof merged);
    ++g.stats.late_frames;
}

struct InlineCostBind { InlineCost* prev; explicit InlineCostBind(InlineCost* c) : prev(t_ic) { t_ic = c; } ~InlineCostBind() { t_ic = prev; } };

// Inline insertion runs before the actual operation. Completed submitted frames
// teach a terminal post-entry PSO/root even when its colour SRV is unresolved.
// The original boundary matcher remains the warm-up path. Host commands restore
// the game's state before forwarding the real operation; nothing runs at Close.
void on_table_bind_impl(ID3D12GraphicsCommandList* l, const na_object_id* srvs, uint32_t n, bool compute,
                        const na::j2::InsertionEvent* entry=nullptr)
{
    InlineCost ic;
    const InlineCostBind bind_ic(&ic);
    if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused()) return;
    uint64_t depth_id = 0, color_id = 0;
    bool requires_screen = false;
    na::observe::GetLiveSelection(&depth_id, &color_id, &requires_screen);
    if (requires_screen || !color_id || !depth_id) return;
    bool hit = false;
    for (uint32_t i = 0; i < n && !hit; ++i) hit = srvs[i] == color_id;
    if (!hit) return;
    if(g_native_reduced.load(std::memory_order_relaxed)) {
        // The observer already proved this actual operation reads the selected
        // scene. The reconstruction lane will inspect its exact destination.
        t_native_hint=l;t_native_color=color_id;t_native_depth=depth_id;
        t_native_recording=na::observe::ListRecording(l);t_native_budget=kNativeHintOps;

        g_nb.hints.fetch_add(1,std::memory_order_relaxed);return;
    }
    const na::observe::HostWorkScope host; // our commands in the game's list are not the game's
    ic.mark(kIcLock);
    std::lock_guard<std::mutex> lock(g.m);
    ic.mark(kIcQuery);
    if (!g.inline_mode || g.latched || !g.device || verified_native_reader()) return;
    if (g.placement_trial.UsesCandidate() && g.router.Mode() == RouteMode::Auto &&
        !window_now() && !window_frame_now() &&
        settings::Get().referee_enabled.load(std::memory_order_relaxed) &&
        g.placement_trial.Matches({color_id, depth_id, g.router.Current().history_generation,
                                   na::observe::LiveSelectionVersion(), g.placement_lighting}))
        return; // the candidate records only an independent host command list
    // The existing MSAA-depth path changes raster state which this restore does
    // not replay. Keep it at its original boundary, as for resolved consumers.
    if(entry && g.depth_samples>1)return;

    const auto live = entry ? na::j2::LiveConsumer{} : na::observe::ListLiveConsumer(l, color_id);
    const bool entry_ready = !entry && g.depth_samples <= 1 && g.entries.Ready() && live.op != na::j2::Op::CopyRead;
    // Keep barriers and later reads on the cheap return path. Only a first
    // actual reader needs the boundary and qualification work below.
    if (entry_ready && (!live.valid || !live.after_write || live.since_write != 1)) return;
    if (!na::observe::ListRendersTo(l, color_id, depth_id)) return; // the scene was not drawn in this recording
    const uint64_t rec = na::observe::ListRecording(l);
    if (!rec) return;
    uint32_t csub = 0, dsub = 0, cst = 0;
    if (!na::observe::ListSceneSubresource(l, color_id, depth_id, &csub, &dsub)) return;
    na_object_id cur_rt = 0, cur_ds = 0;
    na::observe::ListCurrentTargets(l, &cur_rt, &cur_ds);
    const bool reading = compute || cur_rt != color_id ||
                         (na::observe::ListLastStateSub(l, color_id, csub, &cst) && !(cst & D3D12_RESOURCE_STATE_RENDER_TARGET));
    if (!reading) { if (entry) ft(" i%llu:notread", (unsigned long long)na::observe::IdOf(l)); return; }
    ++g.stats.inline_candidates;
    if (g.inl_frame == g.frame || g.submitted_frame == g.frame) { // either placement path already owns this frame
        if (entry && g.submitted_frame == g.frame) ++g.frame_owned_entries; // recorded after that DLSS reached the queue
        if (entry) ft(" i%llu:own%c", (unsigned long long)na::observe::IdOf(l), g.submitted_frame == g.frame ? 's' : 'i');
        bool known = false;
        for (const auto& r : g.refused_readers) known = known || (r.list == l && r.rec == rec);
        if (!known) g.refused_readers[g.refused_next++ % 4] = {l, rec, g.frame, g.submitted_frame == g.frame};
        return;
    }
    ic.mark(kIcMatch);
    const auto current = na::observe::ListInsertionDecision(l, color_id);
    const auto& learned = g.insertion_learned;
    const auto* selected_boundary = &learned;
    // Role-class trigger (placement design): at the ACTUAL consumer (draw/dispatch/copy),
    // fire when its class is accepted by the profile. A class known to be a temporary
    // reader blocks the boundary matcher too (a fact from earlier frames). Otherwise the
    // boundary matcher below decides exactly as before, so coverage never drops below it.
    enum : uint32_t { kByClass = 1, kByPair = 2, kByBarrier = 3, kByLegacy = 4, kByEntry=6 };
    uint32_t matched_mode = kByLegacy;
    bool by_class = false;
    na::j2::ClassKey live_class;
    uint64_t live_producer = 0, live_context = 0;
    bool fired_at_barrier = false; // the event being judged is a barrier (whichever trigger fires)
    if(entry) {
        using V=na::j2::PostEntryProfile::Verdict;
        const auto verdict=g.entries.Judge(*entry);
        ft(" i%llu:%c%u", (unsigned long long)na::observe::IdOf(l),
           verdict==V::Accepted?'A':verdict==V::Middle?'M':verdict==V::Learning?'L':'U', unsigned(entry->context));
        if(verdict==V::Accepted){by_class=true;matched_mode=kByEntry;if(g.entries.AcceptedByContext(*entry))++g.stats.entry_ctx_matched;}
        else {
            const char* why=verdict==V::Unknown?"new_or_unidentified":verdict==V::Learning?"learning":"seen_mid_scene";
            if(verdict==V::Unknown)++g.stats.entry_unknown;
            else if(verdict==V::Learning)++g.stats.entry_learning;
            else ++g.stats.entry_middle;
            // Prefer a new/learning key over ordinary intermediate entries in
            // the bounded last-miss packet. No change to admission or learning.
            if(!g.frame_rejects || verdict!=V::Middle)
                std::snprintf(g.frame_reject_text,sizeof g.frame_reject_text,
                    "entry=%s pso=%llu root=%llu dst=%llu kind=%u recording=%llu op=%llu barrier=%u",
                    why,(unsigned long long)entry->pipeline,(unsigned long long)entry->root,
                    (unsigned long long)entry->destination,static_cast<unsigned>(entry->op),
                    (unsigned long long)entry->recording,(unsigned long long)entry->operation,entry->barrier);
            ++g.frame_rejects;
            // A consumer may be intermediate in one recording and terminal
            // in another. Use the exact boundary that matched, including a
            // previously delivered shape when the preceding frame differed.
            const auto* matched = na::j2::FindBoundary(learned, g.delivered_shapes,
                g.delivered_shape_count, color_id, depth_id, current);
            if (!matched || g.inl.valid) {
                // Name the first failing check (same order as the boundary matcher below).
                uint32_t f=8;
                if(!learned.decision.final_candidate||!learned.color)f=0;
                else if(learned.color!=color_id||learned.depth!=depth_id)f=1;
                else if(learned.decision.final_transition&&learned.decision.boundary_writer){
                    if(current.boundary_writer!=learned.decision.boundary_writer)f=2;
                    else if(current.writer_occurrence!=learned.decision.writer_occurrence)f=3;}
                else if(learned.decision.final_transition){if(current.final_transition!=learned.decision.final_transition)f=4;}
                else if(current.candidates!=learned.decision.final_candidate)f=5;
                if(f==8&&current.destination!=learned.decision.destination)f=6;
                if(f==8&&current.pipeline!=learned.decision.pipeline)f=7;
                ++g.stats.rescue_fail[f];
                std::snprintf(g.stats.rescue_note,sizeof g.stats.rescue_note,
                    "fail=%u learned{writer=%llu occ=%u tr=%u cand=%u dst=%llu pso=%llu} actual{writer=%llu occ=%u tr=%u cand=%u writes=%u dst=%llu pso=%llu} entry{pso=%llu op=%u}",
                    f,(unsigned long long)learned.decision.boundary_writer,learned.decision.writer_occurrence,learned.decision.final_transition,
                    learned.decision.final_candidate,(unsigned long long)learned.decision.destination,(unsigned long long)learned.decision.pipeline,
                    (unsigned long long)current.boundary_writer,current.writer_occurrence,current.final_transition,current.candidates,current.writes,
                    (unsigned long long)current.destination,(unsigned long long)current.pipeline,(unsigned long long)entry->pipeline,static_cast<unsigned>(entry->op));
                return;
            }
            selected_boundary = matched;
            ++g.stats.entry_rescued;
            if (matched != &learned) {
                ++g.stats.entry_rescued_memory;
                if (matched->decision.boundary_writer != learned.decision.boundary_writer)
                    ++g.stats.entry_rescued_writer;
            }
        }
    } else {
        // Once the entry profile is ready, keep barriers out. A later real
        // shader read can still recover the frame when a preceding operation
        // claimed the entry, provided the actual reader was qualified.
        // An MSAA depth resolve draws (render target, viewport, topology), which the state
        // restore does not cover: graphics consumers with MSAA depth stay on the boundary matcher.
        const bool raster_safe = live.op != na::j2::Op::GraphicsRead || g.depth_samples <= 1;
        if (live.barrier && live.after_write) {
            // Qualified scene-ending pattern: the drawing pipeline of the last write before
            // this barrier, plus (when that pipeline also appears mid-scene) the class of
            // the latest consumer earlier in this recording. Accepted -> fire here (boundary
            // matcher timing); known mid-scene -> veto; seen in both roles and not separated
            // by the context -> the boundary matcher is NOT allowed to fire here either; a
            // qualified consumer later in this recording may still take the frame.
            live_class.op = na::j2::Op::Barrier;
            live_producer = live.producer_pso;
            live_context = live.has_prior && g.scene_w ? na::j2::ClassHash(na::j2::MakeClass(live.prior, g.scene_w, g.scene_h)) : 0;
            fired_at_barrier = true;
            using V = na::j2::ConsumerProfile::Verdict;
            const V v = g.profile.Judge(live_class, live_producer, live_context);
            if (v == V::Rejected) { ++g.stats.barrier_vetoes; return; }
            // Ambiguous (the pattern was seen both mid-scene and at completion, and the
            // context does not separate them): the boundary matcher below is the
            // distinguishing check: it fires only when the writer pipeline, its
            // occurrence, destination and pipeline all equal the learned boundary. A
            // wrong fire is still a contradiction that demotes this pattern
            // (fired_at_barrier). An ambiguous pattern is not completion proof;
            // the between-list consumer path can also recover a missed boundary.
            if (v == V::Ambiguous) ++g.stats.barrier_ambiguous_skips;
            if (v == V::AcceptedWithProducer || v == V::AcceptedQualified) { by_class = true; matched_mode = kByBarrier; }
        } else if (live.valid && live.after_write && raster_safe && g.scene_w) {
            live_class = na::j2::MakeClass(live.raw, g.scene_w, g.scene_h);
            live_producer = live.producer_pso;
            using V = na::j2::ConsumerProfile::Verdict;
            const V v = g.profile.Judge(live_class, live_producer);
            if (v == V::Rejected) { ++g.stats.class_rejected_skips; return; }
            if (entry_ready && v != V::Accepted && v != V::AcceptedWithProducer) return;
            if (v == V::Accepted || v == V::AcceptedWithProducer) {
                by_class = true;
                matched_mode = v == V::Accepted ? kByClass : kByPair;
            } else {
                std::snprintf(g.stats.class_note, sizeof g.stats.class_note,
                    "%s class{op=%u root=%llu size=%u/%u fmt=%u srvs=%u/%u} producer=%llu",
                    v == V::Ambiguous ? "ambiguous" : "unknown", static_cast<unsigned>(live_class.op),
                    (unsigned long long)live_class.root, live_class.w_class, live_class.h_class, live_class.fmt,
                    live_class.color_srvs, live_class.view_srvs, (unsigned long long)live_producer);
            }
        }
    }
    if (by_class) {
        if (g.inl.valid) {
            ++g.stats.inline_waited;
            ++g.stats.inline_rejects[Stats::kRejPending];
            if (!g.frame_rejects++)
                std::snprintf(g.frame_reject_text, sizeof g.frame_reject_text, "class trigger: previous recording not submitted");
            return;
        }
        g.stats.inline_target = learned.decision.final_candidate;
    } else {
    const auto& boundary = *selected_boundary;
    // Optional passes change the absolute transition ordinal. Match the producer
    // of the learned final scene boundary, retaining an occurrence only among
    // boundaries from that same producer (not unrelated intermediate reads).
    // Same predicates as before, evaluated one by one so a rejection names its cause.
    using S = Stats;
    uint32_t rej = S::kRejCount;
    if (!boundary.decision.final_candidate || !boundary.color) rej = S::kRejNoLearned;
    else if (boundary.color != color_id || boundary.depth != depth_id) rej = S::kRejResource;
    else if (boundary.decision.final_transition && boundary.decision.boundary_writer) {
        if (current.boundary_writer != boundary.decision.boundary_writer) rej = S::kRejWriter;
        else if (current.writer_occurrence != boundary.decision.writer_occurrence) rej = S::kRejOccurrence;
    } else if (boundary.decision.final_transition) {
        if (current.final_transition != boundary.decision.final_transition) rej = S::kRejTransition;
    } else if (current.candidates != boundary.decision.final_candidate) rej = S::kRejCandidate;
    if (rej == S::kRejCount && current.destination != boundary.decision.destination) rej = S::kRejDestination;
    if (rej == S::kRejCount && current.pipeline != boundary.decision.pipeline) rej = S::kRejPipeline;
    if (rej == S::kRejCount) g.stats.inline_target = boundary.decision.final_candidate;
    if (rej == S::kRejCount && (g.inl_frame == g.frame || g.inl.valid)) {
        // Already inserted this frame (normal for later candidates) or the previous
        // recording was never submitted (a real stall): only the latter is a rejection.
        if (g.inl.valid && g.inl_frame != g.frame) rej = S::kRejPending;
        else return;
    }
    if (rej != S::kRejCount) {
        ++g.stats.inline_waited;
        ++g.stats.inline_rejects[rej];
        if (!g.frame_rejects++) {
            static const char* kWhy[] = {"no learned boundary", "different scene colour/depth", "different boundary writer",
                                         "different writer occurrence", "different transition ordinal", "different candidate ordinal",
                                         "different consumer destination", "different consumer pipeline", "previous recording not submitted"};
            std::snprintf(g.frame_reject_text, sizeof g.frame_reject_text,
                "reject=%s learned{writer=%llu occ=%u tr=%u cand=%u dst=%llu pso=%llu} actual{writer=%llu occ=%u tr=%u cand=%u dst=%llu pso=%llu}",
                kWhy[rej], (unsigned long long)boundary.decision.boundary_writer, boundary.decision.writer_occurrence,
                boundary.decision.final_transition, boundary.decision.final_candidate, (unsigned long long)boundary.decision.destination,
                (unsigned long long)boundary.decision.pipeline, (unsigned long long)current.boundary_writer, current.writer_occurrence,
                current.final_transition, current.candidates, (unsigned long long)current.destination, (unsigned long long)current.pipeline);
        }
        return;
    }
    } // legacy boundary matcher
    ic.mark(kIcRecord);
    if (!na::observe::ListStateRestorable(l)) {
        // The reader is inside a render pass (no copies or dispatches there): from the next frame, the scene goes to DLAA
        // right before that pass begins (handover_before_pass), while the pass keeps reading the scene first.
        na_object_id pass_rt = 0, pass_ds = 0;
        if (!na::observe::ListHostCopyAllowed(l) && na::observe::ListCurrentTargets(l, &pass_rt, &pass_ds) && pass_rt) {
            auto& pr = g.pass_readers;
            if (pr.color != color_id || pr.depth != depth_id) pr = {color_id, depth_id, {}, 0};
            bool known = false;
            for (uint32_t i = 0; i < pr.n; ++i) known = known || pr.rt[i] == uint64_t(pass_rt);
            if (!known) {
                pr.rt[pr.n < 4 ? pr.n : 0] = uint64_t(pass_rt);
                if (pr.n < 4) ++pr.n;
                na::eventlog::Emit("j2_pass_handover", "frame=%llu learned pass_rt=%llu: the scene's first reader is inside a render pass",
                                   static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(pass_rt));
            }
        }
        ++g.stats.inline_refused;
        reason("The scene list's state cannot be restored after DLAA here (a bundle ran, or inside a render pass); left untouched.");
        return;
    }
    ID3D12CommandList* one[1] = {l};
    // The depth/earlier scene batches must already have established this frame's
    // raster sample. Apply that SAME sample to camera copies in this recording
    // before reading its camera and recording motion/NGX parameters.
    // Recording can precede ALL camera submissions. In that order establish the
    // sample here; Execute patches the earlier recorded pre-pass to this same
    // sample before forwarding it. Do not start late after an unpatched camera
    // batch has already been forwarded to the GPU.
    if ((g.jit.valid && g.jit.applied) || !g.inline_camera_submitted) jitter_batch(one, 1);
    else g.jit.valid = false;
    g.inline_sample_locked = true;
    PendingHistory pending;
    ID3D12GraphicsCommandList* out = nullptr;
    bool touched = false;
    const uint32_t slot = g.slot;
    g.capture_entry=entry?*entry:na::j2::InsertionEvent{};
    pending.referee_boundary = na::j2::BoundarySignature(current);
    bool ok = record(one, 0, depth_id, color_id, &out, pending, l, &touched);
    if (!ok && window_frame_now()) { // projection window: never leave the clipped corner on screen
        na::capture::j2::Discard(pending.capture, true);
        pending = PendingHistory{};
        ok = record(one, 0, depth_id, color_id, &out, pending, l, &touched, nullptr, 0, nullptr, false, true);
        if (ok) ++g.stats.window_repeat_fallbacks;
    }
    g.capture_entry={};
    ic.mark(kIcAfter);
    if (touched && !na::observe::RestoreListState(l)) {
        // Checked as restorable above; this cannot normally happen. Stop for the session.
        g.latched = true;
        na::capture::j2::Discard(pending.capture, true);
        reason("Stopped: the game's list state could not be restored after inline DLAA.");
        return;
    }
    if (!ok) { ++g.stats.inline_record_failed; na::capture::j2::Discard(pending.capture, true); return; } // the game's list still runs our copies
    g.slot = (g.slot + 1) % kRing;
    g.inl.list = l;
    g.inl.rec = rec;
    g.inl.frame = g.frame;
    g.inl.slot = slot;
    g.inl.writes = current.writes;
    g.inl.color = color_id;
    g.inl.history = pending;
    g.inl.boundary = {color_id, depth_id, current};
    g.inl.valid = true;
    g.inl_frame = g.frame;
    ++g.stats.inline_recorded;
    ft("+REC");
    if(matched_mode==kByEntry)++g.stats.entry_matched;
    else if (matched_mode == kByClass) ++g.stats.class_matched;
    else if (matched_mode == kByPair) ++g.stats.class_pair_matched;
    else if (matched_mode == kByBarrier) ++g.stats.barrier_matched;
    else ++g.stats.legacy_matched;
    // Remember what placed this frame's DLAA, so a later scene write demotes exactly that
    // pattern/class - including a boundary-matcher placement at a barrier.
    g.class_fired = matched_mode!=kByEntry && (by_class || fired_at_barrier);
    g.fired_mode = matched_mode;
    g.fired_barrier_event = fired_at_barrier;
    g.fired_class = live_class;
    g.fired_producer = live_producer;
    g.fired_context = live_context;
}

void on_table_bind(ID3D12GraphicsCommandList* l,const na_object_id* srvs,uint32_t n,bool compute) {
    on_table_bind_impl(l,srvs,n,compute);
}

void on_entry(ID3D12GraphicsCommandList* l,const na::j2::InsertionEvent& entry) {
    const bool compute=entry.op==na::j2::Op::ComputeEntry || entry.op==na::j2::Op::IndirectComputeEntry;
    on_table_bind_impl(l,&entry.resource,1,compute,&entry);
}

// Native engine control owns sizing; J2 only supplies reconstruction at the
// observed source->native-destination pass. Reuse record(), its state restore,
// history commit, capture and per-recording lifetime machinery in both engines.
class NativeScaleHook final:public na::observe::ShaderOperationHook {
    struct DepthSnapshot {
        ComPtr<ID3D12Resource> texture;
        na::nr::native::RecordingLease writer, reader;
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
        struct Use { na::nr::native::RecordingLease lease; UINT start=0,count=0; };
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
        auto lease=na::nr::native::RetainRecording(l,owned);if(!lease){*why="The recording could not be retained.";return false;}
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
            if(na::observe::ListCurrentTargets(l,&rt,&ds)&&rt)live_hud_count_draw(l,uint64_t(rt),k);
        }
        if(const uint64_t sheet=g_hud_sheet_id.load(std::memory_order_relaxed);sheet && call.kind!=na::observe::ShaderKind::Dispatch){
            // The sheet's first HUD draw in a recording takes the pre-HUD copy; with live Frame
            // Generation, the draw into a shown picture is the final draw, run once more per recording.
            na_object_id rt=0,ds=0;
            if(na::observe::ListCurrentTargets(l,&rt,&ds)&&rt){
                if(uint64_t(rt)==sheet)hud_sheet_grab(l,sheet);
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
        auto scope = before_native(l, call);
        // After everything above (an inline DLAA for this operation is recorded first): the game's temporal pass, left
        // out when DLAA's picture stands in for it.
        if (scope.action == na::observe::ShaderAction::Forward && !scope.state && taa12_before_pass(l, call))
            scope.action = na::observe::ShaderAction::Replaced;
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
    bool IdleForDraw(uint64_t pipeline) noexcept override {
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
    }    void After(ID3D12GraphicsCommandList* l,const na::observe::ShaderCall&,na::observe::ShaderScope& scope) noexcept override {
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
                    staged.has_camera=find_camera(one,0,depth,&staged.vp,&staged.reversed,&staged.interlopers);staged.judged=staged.has_camera;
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
            auto lease=na::nr::native::RetainRecording(l,owned);if(!lease)return false;
            if(c->late_input && !na::nr::native::RetainRecording(l,c->late_input))return false;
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
        }catch(...){na::observe::RestoreListState(l);std::lock_guard<std::mutex> lock(g.m);g.latched=true;reason("Stopped: native-scale recording failed.");}
        return false;
    }
    void BeforeRenderPass(ID3D12GraphicsCommandList* l, RenderPassStart& p) noexcept override { handover_before_pass(l, p); }
    void AfterRenderPass(ID3D12GraphicsCommandList* l) noexcept override { taa12_after_pass(l); }
    void Closing(ID3D12GraphicsCommandList* l) noexcept override {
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
            saved.judged=saved.has_camera;
            saved.injected=g_injected;saved.jitter[0]=g_injected?g.jit.px[0]:0;saved.jitter[1]=g_injected?g.jit.px[1]:0;
            auto owner=std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();
            ComPtr<ID3D12Resource> image,guide;image.Attach(na::observe::AcquireResource(color));guide.Attach(na::observe::AcquireResource(depth));
            if(!image||!guide)return;*owner={image,guide};
            saved.native_origin=na::nr::native::RetainRecording(l,owner);if(!saved.native_origin)return;
            g_nb.snap_closes.fetch_add(1,std::memory_order_relaxed);
            if (depth_known) snapshot_depth(l,guide.Get(),saved,saved.depth_state,*owner);
            else g_nb.snap_depth_unknown.fetch_add(1,std::memory_order_relaxed);
            saved.native_serial=++g.next_native_source;

            if (incumbent) g.native_scene=saved;
            g.native_producers.push_back(std::move(saved));
            while(g.native_producers.size()>8)g.native_producers.pop_front();
    }
};

const char* handoff_words(uint32_t bits, char* out, size_t cap)
{
    static const char* const kWord[] = {"untraced_list_dropped_scene", "scene_saved", "reader_in_writer_list", "unlearned_entry_read_first",
                                        "accepted_reader_without_scene", "record_failed", "recorded", "reader_class_not_accepted",
                                        "stale_scene_discarded", "blocked_inline_pending", "blocked_frame_already_has_dlss", "blocked_other",
                                        "unlearned_entry_after_final_write", "recorded_before_previous_present_that_frame_had_dlss",
                                        "recorded_before_previous_present_inline_was_pending"};
    size_t used = 0;
    if (cap) out[0] = 0;
    for (uint32_t i = 0; i < sizeof kWord / sizeof kWord[0]; ++i) {
        if (!(bits & (1u << i))) continue;
        const int n = std::snprintf(out + used, cap - used, "%s%s", used ? "+" : "", kWord[i]);
        if (n <= 0 || static_cast<size_t>(n) >= cap - used) break;
        used += static_cast<size_t>(n);
    }
    if (!used && cap) std::snprintf(out, cap, "none");
    return out;
}

static std::atomic<ComparisonPhase> comparison_phase{ComparisonPhase::Idle};

struct GameSharpening {
    ComPtr<ID3D12Device> device;
    D3D12_RESOURCE_DESC desc{};
    sharpen::Pass pass;
    struct Slot {
        ComPtr<ID3D12Resource> scratch;
        na::nr::native::RecordingLease use;
    };
    std::array<Slot, 3> slots;
    enum class Status { Preparing, Ready, Unavailable };
    std::atomic<Status> status{Status::Preparing};
};

// Projection window engagement, once per present under g.m. Game command lists are
// recorded before the frame they belong to is submitted, so the two switches are ordered:
// a windowed frame without the scissor only costs more GPU time, while a scissored frame
// without the window would lose its picture outside the corner. So the scissor starts
// three frames after windowing starts, and stops three frames before windowing stops.
void update_window(bool executed)
{
    auto& w = g.win;
    constexpr uint64_t kLag = 3;
    const auto stop = [&](const char* why, uint64_t hold) {
        if (!w.engaged || w.drain_until) return;
        std::snprintf(g.stats.window_note, sizeof g.stats.window_note, "%s", why);
        w.drain_until = g.frame + kLag; // windowing continues while scissored recordings drain
        w.hold_until = g.frame + kLag + hold;
        w.scissor_from = UINT64_MAX;
    };
    w.streak = executed ? w.streak + 1 : 0;
    const int mode = static_cast<int>(na::settings::Get().j2_scale_mode.load());
    const double f = mode > 0 && mode <= 4 ? na::scale::FractionForMode(mode) : 1.0;
    const bool wanted = g_window_enabled.load() && f < 1.0 && !Paused() && !g.latched && g.w && g.h && g.jitter_on;
    if (w.engaged && w.last_frame == g.frame) { // a windowed frame is presenting now
        ++w.recent_frames;
        if (!executed) { ++w.recent_missed; ++g.stats.window_missed; }
        if (w.recent_frames >= 300) w.recent_frames = w.recent_missed = w.recent_repeated = 0;
        // No automatic drop to DLAA: an on/off cycle (cf65722: 8 engagements in
        // two minutes) is worse than a repeated frame. A miss repeats the last result and is
        // counted; the counters say what to fix. The note records a bad stretch for the log.
        if (w.recent_missed > 10 || w.recent_repeated > 45) {
            ++w.breaker_stops;
            std::snprintf(g.stats.window_note, sizeof g.stats.window_note, "bad stretch #%u: %u missed, %u full-size of %u frames (kept on)",
                          w.breaker_stops, w.recent_missed, w.recent_repeated, w.recent_frames);
            w.recent_frames = w.recent_missed = w.recent_repeated = 0;
        }
    }
    if (w.engaged && w.drain_until && g.frame >= w.drain_until) { w.engaged = false; w.drain_until = 0; }
    if (!wanted) stop(mode == 0 ? "Render mode DLAA." : "Projection window switched off.", 0);
    else if (w.engaged && (g.w != w.w || g.h != w.h)) stop("The scene size changed.", 30);
    else if (w.engaged && !w.drain_until && mode != w.mode) { // live mode change: new corner
        w.mode = mode;
        w.ew = (std::max)(1u, static_cast<uint32_t>(std::lround(g.w * f)));
        w.eh = (std::max)(1u, static_cast<uint32_t>(std::lround(g.h * f)));
        w.scissor_from = g.frame + kLag; // no scissor until recordings use the new corner
    } else if (!w.engaged && g.frame >= w.hold_until && w.streak >= 30) {
        w.engaged = true;
        w.engage_frame = g.frame + 1;
        w.scissor_from = w.engage_frame + kLag;
        w.drain_until = 0;
        w.mode = mode;
        w.w = g.w; w.h = g.h;
        w.ew = (std::max)(1u, static_cast<uint32_t>(std::lround(g.w * f)));
        w.eh = (std::max)(1u, static_cast<uint32_t>(std::lround(g.h * f)));
        w.recent_frames = w.recent_missed = w.recent_repeated = 0;
        ++g.stats.window_engagements;
        g.stats.window_note[0] = 0;
    }
    const bool scissor = w.engaged && !w.drain_until && g.frame + 1 >= w.scissor_from && g_window_scissor_wanted.load();
    if (scissor) {
        uint64_t depth = 0, color = 0;
        na::observe::GetLiveSelection(&depth, &color);
        g_window_depth.store(depth);
        g_window_ew.store(w.ew);
        g_window_eh.store(w.eh);
        g_window_scissor.store(depth != 0, std::memory_order_release);
    } else g_window_scissor.store(false, std::memory_order_release);
    g.stats.window_engaged = w.engaged;
    g.stats.window_w = w.engaged ? w.ew : 0;
    g.stats.window_h = w.engaged ? w.eh : 0;
}
} // namespace

namespace dlaa12 {
// Append to the frame's placement trace (diagnostic only). Dropped silently when full.
// Recording side (inline): " i<list>:<A accepted|M mid-scene|L learning|U unknown><context>" then
// "+REC" when DLSS was recorded there, ":own<s|i>" frame number already had DLSS, ":notread".
// Submission side (hand-off): " |" starts a submitted batch, "x<I|O|q|d|s|m>" hand-off not tried
// (inline pending, frame owned, other queue, DLSS not ready, no selection, route mode), "T" a saved
// scene from an earlier frame number was dropped, " L<list>:" then per event W write(s), e/E entry
// not accepted/accepted, c<v> consumer with its class verdict number, b other, X no trace,
// S scene saved at the list's end, R DLSS recorded before this reader, F record failed.
void ft(const char* fmt, ...)
{
    if (g.frame_trace_used >= sizeof g.frame_trace - 1) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(g.frame_trace + g.frame_trace_used, sizeof g.frame_trace - g.frame_trace_used, fmt, ap);
    va_end(ap);
    if (n > 0) g.frame_trace_used = (std::min)(g.frame_trace_used + static_cast<uint32_t>(n), static_cast<uint32_t>(sizeof g.frame_trace - 1));
}

void live_hud_skip(const char* why) // caller holds g_live_hud.m
{
    ++g_live_hud.skipped;
    for (auto& w : g_live_hud.whys) {
        if (!w.n) { strncpy_s(w.text, why, _TRUNCATE); w.n = 1; break; }
        if (!std::strncmp(w.text, why, sizeof w.text - 1)) { ++w.n; break; }
    }
    if (std::strcmp(g_live_hud.why, why)) {
        strncpy_s(g_live_hud.why, why, _TRUNCATE);
        na::eventlog::Emit("fg_hud", "HUD-free picture skipped: %s (skips so far %llu)", why, static_cast<unsigned long long>(g_live_hud.skipped));
    }
}

void committed_sources(const PendingHistory& p) {
    if (p.sets_j2_output) { g.output_from_sharp = p.output_from_sharp; g.output_kept = p.output_kept; }
    if (!p.keep_reset && p.scene_inputs[0] && p.scene_inputs[1]) g.last_scene_inputs = p.scene_inputs;
    if (p.folded && g_last_fold_frame != g.frame) {
        g_last_fold_frame = g.frame;
        g_fold_delivered_frames.fetch_add(1, std::memory_order_relaxed);
    }
    if (p.jitter_history != neural_alias::JitterMode::Unset) g.jitter_history = p.jitter_history;
    if (p.recovery_scene.color) g.recovery.SetScene(p.recovery_scene);
    else g.recovery.Suspend();
    if(p.native_source) {
        const auto order=p.native_source.SubmissionOrder(g.queue.Get());
        if(order)g.consumed_native_order=(std::max)(g.consumed_native_order,order);
        else g.consumed_foreign_native_source=(std::max)(g.consumed_foreign_native_source,p.native_source_serial);
    }
    if(p.depth_source>=1 && p.depth_source<=4)++g.stats.depth_sources[p.depth_source-1];
    if(p.camera_source>=1 && p.camera_source<=6)++g.stats.camera_sources[p.camera_source-1];
    g.stats.depth_source_last=p.depth_source;g.stats.camera_source_last=p.camera_source;
    g.stats.camera_age_last=p.camera_age;
    g.stats.camera_age_max=(std::max)(g.stats.camera_age_max,p.camera_age);
    // Whose motion the delivered frame got, and the newest delivered DLSS reset.
    g.delivered_border = p.viewport_border;
    g.no_camera_last=p.no_camera;g.measured_refused=false;
    if (p.verify_camera_cut && !p.keep_reset)
        na::camera_trust::CommitCut(na::j2::compute_flow::CameraLane::Dx12, p.selection_version, p.frame);
    if(p.measured)++g.stats.supplied_measured;else ++g.stats.supplied_camera;
    na::referee::g_camera_search.NoteMotion(p.measured);
    if (camera_setting() == 1) { // camera/endless-search-stops
        static na::referee::CameraSearchTrial trial; // under g.m
        using V = na::referee::CameraSearchTrial::Verdict;
        static uint64_t pictures = 0;
        LARGE_INTEGER hz{}; QueryPerformanceFrequency(&hz);
        const V verdict = trial.Note(p.selection_version, g_full_scan_frame == p.frame, {g_camera_ticks, ++pictures, double(hz.QuadPart) / 1000.0});
        if (verdict != V::Nothing)
            na::eventlog::Emit(verdict == V::Stopped ? "camera_search_stopped" : "camera_search_kept",
                               "api=dx12 frame=%llu camera_ms=%.2f limit_ms=%.1f pictures=%u cheap=%u motion{camera=%llu measured=%llu} why=\"%s\"",
                               static_cast<unsigned long long>(p.frame), trial.Last().cost_ms, na::referee::CameraSearchTrial::kCostMs, trial.Last().pictures, trial.Last().cheap,
                               static_cast<unsigned long long>(trial.Last().camera), static_cast<unsigned long long>(trial.Last().measured),
                               verdict == V::Stopped ? "the camera search still read every block on most pictures and cost more than the limit; it is not looked for again in this session and the motion is measured on the pictures"
                                                     : "the camera search still reads every block on most pictures, but costs less than the limit; it stays on");
    }
    if(p.reset)g.last_reset_frame=p.frame;
    // The hand-over is on the queue: the lists before it are this frame's depth evidence, the
    // lists after it are not (an inline hand-over was already cut at its list in Execute).
    if(p.depth_cut && g.depth_evidence) {
        if(!p.depth_inline && !g.depth_post_scene && p.depth_submission && p.depth_submission==g.depth_batch.submission)depth_feed_locked(p.depth_lists);
        g.depth_post_scene=true;
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, UINT before, UINT after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(before);
    b.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(after);
    return b;
}

bool texture(UINT w, UINT h, DXGI_FORMAT fmt, bool uav, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    out.Reset();
    return SUCCEEDED(na::gpu::mem::CreateResource(g.device.Get(),D3D12_HEAP_TYPE_DEFAULT,d,state,nullptr,out.GetAddressOf()));
}

// A typed format for our own copies of a (possibly typeless) game texture.
DXGI_FORMAT typed(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
}

// Writes the debug picture into `out` (UNORDERED_ACCESS, ow x oh); motion and depth32 (rw x rh)
// are readable (NPSR). slot < 2 * kRing (see debug_init).
bool debug_record(ID3D12GraphicsCommandList* l, int mode, ID3D12Resource* out, DXGI_FORMAT out_format, uint32_t ow, uint32_t oh,
                  uint32_t rw, uint32_t rh, uint32_t slot)
{
    if (!debug_init() || !out || slot >= 2 * kRing) return false;
    const UINT base = slot * 3;
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dbg.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(base) * g_dbg.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_R32G32_FLOAT;
    g.device->CreateShaderResourceView(g.motion.Get(), &sv, c);
    c.ptr += g_dbg.inc;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    g.device->CreateShaderResourceView(g.depth32.Get(), &sv, c);
    c.ptr += g_dbg.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = out_format;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(out, nullptr, &uv, c);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_dbg.heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(base) * g_dbg.inc;
    ID3D12DescriptorHeap* heaps[] = {g_dbg.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_dbg.root.Get());
    l->SetPipelineState(g_dbg.pso.Get());
    l->SetComputeRootDescriptorTable(0, gh);
    const float scale = mode == 2 ? 5.0f : 0.25f;
    uint32_t k[6] = {static_cast<uint32_t>(mode), 0, ow, oh, rw, rh};
    std::memcpy(&k[1], &scale, 4);
    l->SetComputeRoot32BitConstants(1, 6, k, 0);
    l->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    return true;
}

// A render-size target in UNORDERED_ACCESS for the shifted colour (kept across frames; replaced
// when the size or format changes).
bool jshift_target(ComPtr<ID3D12Resource>& tex, uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    if (tex) {
        const auto d = tex->GetDesc();
        if (d.Width == w && d.Height == h && d.Format == f) return true;
        tex.Reset();
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = f; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex))))
        return false;
    tex->SetName(L"NeuralAlias jitter-shifted colour");
    return true;
}

// `in` readable (NON_PIXEL_SHADER_RESOURCE), `out` UNORDERED_ACCESS (left so; the caller
// transitions it for DLSS). Sign: DLSS's contract (EvalDesc, measured in dlss_real_test) is that
// pixel p's colour was sampled at (centre - jitter), so the shifted colour samples there.
bool jshift_dispatch(ID3D12GraphicsCommandList* l, ID3D12Resource* in, ID3D12Resource* out, uint32_t w, uint32_t h, DXGI_FORMAT f,
                     float jx, float jy, UINT slot)
{
    if (!in || !out || slot >= 2 * kRing || !jshift_init()) return false;
    const int sign = na::settings::Get().j2_jitter_shift.load(std::memory_order_relaxed);
    if (!sign) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_jshift.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(slot) * 2 * g_jshift.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = f;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g.device->CreateShaderResourceView(in, &sv, c);
    c.ptr += g_jshift.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = f;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.device->CreateUnorderedAccessView(out, nullptr, &uv, c);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_jshift.heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(slot) * 2 * g_jshift.inc;
    ID3D12DescriptorHeap* heaps[] = {g_jshift.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_jshift.root.Get());
    l->SetPipelineState(g_jshift.pso.Get());
    l->SetComputeRootDescriptorTable(0, gh);
    const float sx = static_cast<float>(sign) * jx, sy = static_cast<float>(sign) * jy;
    uint32_t k[4] = {w, h, 0, 0};
    std::memcpy(&k[2], &sx, 4);
    std::memcpy(&k[3], &sy, 4);
    l->SetComputeRoot32BitConstants(1, 4, k, 0);
    l->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ++g.stats.jitter_shifted;
    return true;
}

// What our own sample of the coming frame is chosen for (core/temporal_aa.hpp SampleAsk).
na::taa::SampleAsk taa12_ask()
{
    const uint32_t v = g_taa12_share.load(std::memory_order_relaxed);
    na::taa::SampleAsk a;
    a.way = na::taa::Way(v & 0xff);
    a.game_shifts = (v >> 8 & 1) != 0;
    a.finished = (v >> 9 & 1) != 0;
    a.cycle = v >> 16;
    a.block[0] = g_fold.spacing.block.x;
    a.block[1] = g_fold.spacing.block.y;
    a.small_window = SmallWindowLevel() != 0;
    return a;
}

// Depth direction evidence costs draw time, so it is gathered only while asked for.
void depth_evidence_want(bool on)
{
    if (g.depth_evidence == on) return;
    g.depth_evidence = g.stats.depth_evidence = on;
    na::observe::SetDepthWriteEvidence(on);
    if (!on) { // nothing is decided while nothing is counted
        g.depth_dir.Reset();
        g.depth_batch = State::DepthBatch{};
        g.depth_fed_id = 0;
        g.depth_post_scene = false;
        g.stats.depth_near = 0;
    }
    na::eventlog::Emit("j2_depth_evidence", "on=%u camera_setting=%d", on ? 1u : 0u, camera_setting());
}

// The team audit (SE5-STABILITY-REVIEW-20261107, item 1): the producer for a consumer is
// the newest retained scene recording of the same colour/depth that is unused and ALREADY
// ordered before the consumer on the GPU: submitted (Ready), or earlier in the batch being
// submitted, or the consumer's own list. CPU Close order alone qualifies nothing. g.m held.
// allow_unsubmitted: the pre-existing scene-pass route (no stretch input) also accepts a closed,
// not yet submitted producer of this frame; its order is then only CHECKED at submission
// (producer_order/order_refused), which cannot cancel the recorded work. The Quality step
// route does not use that allowance.
const SceneInput* pick_producer_locked(uint64_t color,uint64_t depth,ID3D12CommandQueue* queue,
                                       ID3D12CommandList* const* lists,UINT count,UINT at,bool allow_unsubmitted)
{
    const SceneInput *submitted=nullptr,*prefix=nullptr,*closed=nullptr,*latest=nullptr;
    uint64_t order=g.consumed_native_order,newest_frame=0;
    UINT prefix_at=0;
    for(const auto& p:g.native_producers) {
        if(p.color!=color || p.depth!=depth || !p.native_origin || !p.native_recording || !p.native_list)continue;
        if(p.native_origin.Retired() && !p.native_origin.Ready(queue))continue; // discarded, never executed
        latest=&p;
        newest_frame=(std::max)(newest_frame,p.frame);
        if(!p.native_origin.Retired() && !p.native_origin.Ready(queue))closed=&p;
        if(lists)for(UINT j=0;j<=at && j<count;++j)
            if(lists[j] && uint64_t(na::observe::IdOf(lists[j]))==p.native_list && na::observe::ListRecording(lists[j])==p.native_recording && (!prefix || j>=prefix_at)) {
                prefix=&p;prefix_at=j;
            }
        const auto executed=p.native_origin.SubmissionOrder(queue);
        if(executed>order){submitted=&p;order=executed;}
    }
    // An exact prefix is later than any previously submitted writer. A future
    // CPU Close cannot hide it. Without a prefix, never substitute last frame's
    // scene for this frame's as-yet-unsubmitted producer.
    if(prefix)return prefix;
    if(submitted && submitted->frame>=newest_frame)return submitted;
    // Keep the existing completed-foreign-queue route. Same-queue receipt
    // numbers deliberately do not manufacture an order across queues.
    if(latest && latest->native_serial>g.consumed_foreign_native_source &&
       !latest->native_origin.SubmissionOrder(queue) && latest->native_origin.Ready(queue))return latest;
    return allow_unsubmitted?closed:nullptr;
}

void InstallScreenDiscovery() {
    KeepOperationRecords();
    na::observe::SetTextureTraceListener(trace_texture);
    na::observe::SetShaderOperationHook(na::observe::ShaderLane::Reconstruction, std::make_shared<NativeScaleHook>());
    g_screen_discovery_installed.store(true, std::memory_order_release);
}
} // namespace dlaa12

void SetEnabled(bool on)
{
    na::settings::ConfigureReferee(on, referee::gpu::Supported());
    g.enabled.store(on);
    g.configured.store(on);
    referee::route_a::SetAddedRouteOwns(on);
    if (on) {
        na::observe::SetTableBindCallback(&on_table_bind);
        if (native_discovery_enabled() && !g_screen_discovery_installed.load()) InstallScreenDiscovery();
    }
    na::observe::SetEntryCallback(on?&on_entry:nullptr);
}

void EnableRelativeSceneCamera(bool on) { g.wwii_scene_camera.store(on, std::memory_order_relaxed); }
bool Enabled() { return na::settings::EffectsReady() && g.enabled.load(); }
void SetUpscaleTarget(const UpscaleTarget& t) { std::lock_guard<std::mutex> lk(g_up_m); g_up = t; }

void KeepOperationRecords() {
    na::observe::SetOperationSnapshots(true);
    na::observe::SetRasterStateTracking(true);
}

void EnableNativeScaleBridge(bool enabled) {
    g_native_bridge.store(enabled);g_native_reduced.store(false);
    if (enabled) InstallScreenDiscovery();
}

void EnableCameraInputDiagnostic(bool enabled) { g_camera_input_diagnostic.store(enabled); }

NativeBridgeStats GetNativeBridgeStats() {
    NativeBridgeStats r;auto& n=g_nb;
    r.enabled=g_native_bridge.load();r.reduced=g_native_reduced.load();
    r.lighting_reader = g_trace.lighting_pso.load(std::memory_order_acquire);
    r.hints=n.hints.load();r.examined=n.examined.load();r.not_reading=n.not_reading.load();r.snapshot=n.snapshot.load();
    r.source_size=n.source_size.load();r.draw_state=n.draw_state.load();r.viewport=n.viewport.load();r.no_destination=n.no_destination.load();
    r.ambiguous=n.ambiguous.load();r.candidates=n.candidates.load();r.recorded=n.recorded.load();r.record_failed=n.record_failed.load();
    r.after_skipped=n.after_skipped.load();r.redirected=n.redirected.load();r.redirect_failed=n.redirect_failed.load();
    r.redirect_submitted=n.redirect_submitted.load();r.depth_state_refused=n.depth_state_refused.load();
    {std::lock_guard<std::mutex> lock(g_up_m);r.rw=g_native_extent.rw;r.rh=g_native_extent.rh;r.ow=g_native_extent.ow;r.oh=g_native_extent.oh;}
    std::lock_guard<std::mutex> lock(n.m);std::snprintf(r.reason,sizeof r.reason,"%s",n.reason);
    r.src_w=n.src_w;r.src_h=n.src_h;r.src_fmt=n.src_fmt;r.seen_w=n.seen_w;r.seen_h=n.seen_h;r.seen_fmt=n.seen_fmt;
    r.st_gated=n.st_gated.load();r.st_full=n.st_full.load();r.st_examined=n.st_examined.load();r.st_no_input=n.st_no_input.load();
    r.st_ambiguous=n.st_ambiguous.load();r.st_draw_state=n.st_draw_state.load();r.st_candidates=n.st_candidates.load();
    r.st_recorded=n.st_recorded.load();r.st_failed=n.st_failed.load();r.st_ungated_full=n.st_ungated_full.load();r.st_budget=n.st_budget.load();r.st_aux=n.st_aux.load();
    r.st_late_staged=n.st_late_staged.load();r.st_late_changed=n.st_late_changed.load();r.st_late_same=n.st_late_same.load();r.st_late_resolved=n.st_late_resolved.load();r.st_late_inline=n.st_late_inline.load();
    r.st_late_no_producer=n.st_late_no_producer.load();r.st_late_no_state=n.st_late_no_state.load();
    r.snap_closes=n.snap_closes.load();r.snap_depth_unknown=n.snap_depth_unknown.load();r.snap_format=n.snap_format.load();r.snap_no_slot=n.snap_no_slot.load();r.snap_taken=n.snap_taken.load();
    size_t used=0;
    for(uint32_t i=0;i<n.step_count&&used+100<sizeof r.steps;++i){
        const auto& e=n.steps[i];
        const int k=std::snprintf(r.steps+used,sizeof r.steps-used,"%s[%s pso=%llu out=%ux%u/%u in=%u:%ux%u/%u scene=%u n=%llu %s]",i?" ":"",
            e.compute?"cs":"draw",(unsigned long long)e.pso,e.dw,e.dh,e.df,e.inputs,e.iw,e.ih,e.ifmt,e.scene,(unsigned long long)e.n,e.verdict);
        if(k<=0)break;used+=size_t(k);
    }
    r.delivered=n.delivered;r.first_delivery_frame=n.first_delivery_frame;r.streak=n.streak;r.best_streak=n.best_streak;
    r.order_refused=n.order_refused;r.later_written=n.later_written;
    probe_stats(r.probe,sizeof r.probe);
    {
        // Furthest stage the Quality route reached (the team 480af25), in pipeline order;
        // submission and screen confirmation are separate stages.
        uint64_t learned=0;{std::lock_guard<std::mutex> t(g_trace.m);learned=g_trace.learned.pso?1:0;}
        const bool screen=std::strstr(r.probe,"verdict=confirmed_in_presented")!=nullptr;
        const char* furthest=screen?"screen_confirmed":n.delivered?"submitted":r.st_recorded?"recorded":n.q_entered.load()?"entered":
            r.st_candidates?"matched":learned?"learned":"not_learned";
        // record_failed: every record() refusal at the learned step (colour/depth state, camera,
        // NGX...), each also counted under its reason in refusals{}; actual NGX failures are dlss_failed.
        std::snprintf(r.stages,sizeof r.stages,"learned=%llu matched=%llu entered=%llu recorded=%llu record_failed=%llu submitted=%llu order_refused=%llu furthest=%s gate{run=%llu warmup=%u held=%llu drops=%llu} stop=\"%s\"",
            (unsigned long long)learned,(unsigned long long)r.st_candidates,(unsigned long long)n.q_entered.load(),(unsigned long long)r.st_recorded,
            (unsigned long long)n.q_failed.load(),(unsigned long long)n.delivered,(unsigned long long)n.order_refused,furthest,
            (unsigned long long)g.q_run,g_quality_warmup,(unsigned long long)n.q_warmup.load(),(unsigned long long)n.q_drops.load(),n.reason);
    }
    used=0;
    for(uint32_t i=0;i<n.refusal_kinds&&used+120<sizeof r.refusals;++i){
        const int k=std::snprintf(r.refusals+used,sizeof r.refusals-used,"%s%llu:%s",i?" | ":"",(unsigned long long)n.refusals[i].n,n.refusals[i].why);
        if(k<=0)break;used+=size_t(k);
    }
    return r;
}

void SetQualityWarmupForTests(uint32_t frames){ g_quality_warmup=frames; }

void NativeTraceResult(char* out,size_t n,uint64_t* traces){
    std::lock_guard<std::mutex> lock(g_trace.m);
    std::snprintf(out,n,"%s",g_trace.result);if(traces)*traces=g_trace.traces;
}

void SetNativeRenderExtent(uint32_t rw,uint32_t rh,uint32_t ow,uint32_t oh) {
    {std::lock_guard<std::mutex> lock(g_up_m);g_native_extent={rw,rh,ow,oh};}
    g_native_reduced.store(g_native_bridge.load()&&rw&&rh&&ow&&oh&&(rw<ow||rh<oh),std::memory_order_release);
}

uint32_t JitterPhasesFor(uint32_t render_w, uint32_t out_w)
{
    return na::fold::JitterCycleFor(render_w, out_w); // 16 / 20 / 24 / 32 by level, as on DX11
}

float UpscaleMipBias(uint32_t render_w, uint32_t out_w)
{
    if (!render_w || !out_w) return -1.0f;
    return static_cast<float>(std::log2(static_cast<double>(render_w) / out_w)) - 1.0f;
}

bool Configured() { return g.configured.load(); }

void SetPaused(bool paused)
{
    if (!paused && Paused()) { std::lock_guard<std::mutex> lock(g.m); g.resume_reset = true; }
    g.paused.store(paused);
    // The next DX11 draws can precede Present. Resume watching uploads now.
    na::native11::SetEvaluationPaused(Paused() || !g.enabled.load());
}

void SwitchByPlayer(bool on)
{
    SetPaused(!on);
    // DX11 asks for both at each draw (on12/d3d11_on12.cpp, install_native).
    if (!na::observe::GetMipLiveStats().enabled) return;
    if (LodSelectable()) na::observe::SetSamplerMipBiasLive(on ? na::settings::LodBias(na::settings::Get()) : 0.0f);
    na::observe::SetSamplerAfFollow(on && !na::settings::SafeStart() ? 2 : 0);
}

bool Paused()
{
    const auto phase = comparison_phase.load(std::memory_order_acquire);
    return phase == ComparisonPhase::Before || (phase == ComparisonPhase::Idle && g.paused.load());
}

bool PausedByPlayer() { return g.paused.load(); }

void SetComparisonPhase(ComparisonPhase phase)
{
    const bool was_paused = Paused();
    settings::SetComparisonBaseline(phase == ComparisonPhase::Before);
    comparison_phase.store(phase, std::memory_order_release);
    const bool paused = Paused();
    if (!paused && was_paused) {
        std::lock_guard<std::mutex> lock(g.m);
        g.resume_reset = true;
    }
    native11::SetEvaluationPaused(paused || !g.enabled.load());
    if (phase == ComparisonPhase::Before)
        observe::SetSceneViewportJitter(0, 0.f, 0.f);
}

bool RecordGameDlssSharpening(ID3D12GraphicsCommandList* list, ID3D12Resource* output,
                              uint32_t width, uint32_t height, uint32_t strength)
{
    if (!strength || !list || !output || !width || !height ||
        !na::nr::states::CanTransitionOn(list->GetType(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
        !na::observe::ListStateRestorable(list)) return false;
    const auto desc = output->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != width || desc.Height != height ||
        desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
    switch (desc.Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT: break;
    default: return false;
    }
    D3D12_RESOURCE_STATES state{};
    if (na::nr::states::Inspect(list, output, state) != na::nr::states::Evidence::Known ||
        state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return false;
    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;

    static auto& mutex = *new std::mutex;
    static auto& current = *new std::shared_ptr<GameSharpening>;
    std::lock_guard<std::mutex> lock(mutex);
    if (!current || current->device != device || current->desc.Width != width ||
        current->desc.Height != height || current->desc.Format != desc.Format) {
        if (current && current->status.load(std::memory_order_acquire) == GameSharpening::Status::Preparing) return false;
        auto next = std::make_shared<GameSharpening>();
        next->device = device;
        next->desc = desc;
        next->desc.Alignment = 0;
        next->desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        next->desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (na::background::Submit([next] {
            auto prepare = [&] {
                D3D12_FEATURE_DATA_FORMAT_SUPPORT support{next->desc.Format};
                if (FAILED(next->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)) ||
                    !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) return false;
                if (!sharpen::Init(next->device.Get(), next->pass, static_cast<uint32_t>(next->slots.size()))) return false;
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                heap.CreationNodeMask = heap.VisibleNodeMask = 1;
                for (auto& slot : next->slots)
                    if (FAILED(next->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &next->desc,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&slot.scratch))))
                        return false;
                return true;
            };
            next->status.store(prepare() ? GameSharpening::Status::Ready : GameSharpening::Status::Unavailable,
                               std::memory_order_release);
        })) current = std::move(next);
        return false;
    }
    if (current->status.load(std::memory_order_acquire) != GameSharpening::Status::Ready) return false;
    for (UINT i = 0; i < current->slots.size(); ++i) {
        auto& slot = current->slots[i];
        if (slot.use && !slot.use.Retired()) continue;
        auto use = na::nr::native::RetainRecording(list, current);
        if (!use) return false;
        slot.use = std::move(use);
        na::observe::HostWorkScope own;
        auto read = transition(output, state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &read);
        const bool recorded = sharpen::Record(device.Get(), current->pass, list, output, slot.scratch.Get(), width,
                                               height, strength, desc.Format, i, static_cast<uint32_t>(current->slots.size()));
        if (recorded) {
            const D3D12_RESOURCE_BARRIER copy[] = {
                transition(output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                transition(slot.scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            list->ResourceBarrier(2, copy);
            list->CopyResource(output, slot.scratch.Get());
            const D3D12_RESOURCE_BARRIER restore[] = {
                transition(output, D3D12_RESOURCE_STATE_COPY_DEST, state),
                transition(slot.scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            };
            list->ResourceBarrier(2, restore);
        } else {
            auto restore = transition(output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, state);
            list->ResourceBarrier(1, &restore);
        }
        na::observe::RestoreListState(list);
        return recorded;
    }
    return false;
}

bool RecordSharpeningForTests(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* in, ID3D12Resource* out,
                        uint32_t w, uint32_t h, uint32_t percent, DXGI_FORMAT fmt)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.device) g.device = device;
    if (g.device.Get() != device) return false;
    return sharpen_dispatch(list, in, out, w, h, percent, fmt, 0);
}

bool CompileHudShadersForTests(char* why, size_t why_size)
{
    for (const char* entry : {"classify", "dilate", "composite", "clear", "layer", "witness", "wclear", "unblend", "uclear"}) {
        ComPtr<ID3DBlob> code, err;
        if (FAILED(::na::shader_cache::Compile(kHudHlsl, sizeof(kHudHlsl) - 1, "j2_small_hud.hlsl", nullptr, nullptr, entry, "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
            std::snprintf(why, why_size, "%s: %s", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "no message");
            return false;
        }
    }
    return true;
}

bool RecordHudUnblendForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* picture, DXGI_FORMAT picture_format,
                              ID3D12Resource* l0, ID3D12Resource* l1, DXGI_FORMAT view, float grey, bool srgb, ID3D12Resource* out,
                              uint32_t w, uint32_t h, ID3D12Resource* counts)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init()) return false;
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &grey, 4);
    const uint32_t k[8] = {w, h, w, h, srgb ? 4u : 0u, 0, grey_bits, 0};
    {
        ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(list, 8, 0, srv, sf, uav, uf, k, 1, 1);
    }
    std::vector<D3D12_RESOURCE_BARRIER> b;
    b.push_back(uav_barrier(g_small.hud_stats.Get()));
    flush(list, b);
    {
        ID3D12Resource* const srv[3] = {picture, l0, l1};
        const DXGI_FORMAT sf[3] = {picture_format, view, view};
        ID3D12Resource* const uav[3] = {out, nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {picture_format, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(list, 7, 0, srv, sf, uav, uf, k, (w + 7) / 8, (h + 7) / 8);
    }
    if (counts) {
        b.push_back(uav_barrier(g_small.hud_stats.Get()));
        add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush(list, b);
        list->CopyBufferRegion(counts, 0, g_small.hud_stats.Get(), 64, 32);
        add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        flush(list, b);
    }
    return true;
}

bool RecordHudLayerForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* picture, DXGI_FORMAT picture_format,
                            ID3D12Resource* n0, ID3D12Resource* n1, DXGI_FORMAT view, float grey, bool srgb, ID3D12Resource* out,
                            uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init()) return false;
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &grey, 4);
    const uint32_t k[8] = {w, h, w, h, srgb ? 4u : 0u, 0, grey_bits, 0};
    ID3D12Resource* const srv[3] = {picture, n0, n1};
    const DXGI_FORMAT sf[3] = {picture_format, view, view};
    ID3D12Resource* const uav[3] = {out, nullptr, nullptr};
    const DXGI_FORMAT uf[3] = {picture_format, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    hud_pass(list, 4, 0, srv, sf, uav, uf, k, (w + 7) / 8, (h + 7) / 8);
    return true;
}

bool RecordHudClassifyForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* cur, ID3D12Resource* prev,
                               DXGI_FORMAT color_format, ID3D12Resource* motion, ID3D12Resource* evidence, uint32_t w, uint32_t h, uint32_t flags)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init()) return false;
    const uint32_t k[8] = {w, h, w, h, flags, 0, 0, 0};
    ID3D12Resource* const srv[3] = {cur, prev, motion};
    const DXGI_FORMAT sf[3] = {color_format, color_format, DXGI_FORMAT_R32G32_FLOAT};
    ID3D12Resource* const uav[3] = {nullptr, evidence, nullptr};
    const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN};
    hud_pass(list, 0, 0, srv, sf, uav, uf, k, (w + 7) / 8, (h + 7) / 8);
    return true;
}

bool RecordJitterWitnessForTests(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list, ID3D12Resource* cur,
    ID3D12Resource* prev, ID3D12Resource* motion, uint32_t w, uint32_t h, float dx, float dy, ID3D12Resource* counts)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!small_init(queue) || !hud_init() || !counts) return false;
    uint32_t k[8] = {w,h,0,0,0,0,0,0};
    std::memcpy(&k[6],&dx,4); std::memcpy(&k[7],&dy,4);
    ID3D12Resource* const empty[3] = {nullptr,nullptr,nullptr};
    const DXGI_FORMAT none[3] = {DXGI_FORMAT_UNKNOWN,DXGI_FORMAT_UNKNOWN,DXGI_FORMAT_UNKNOWN};
    hud_pass(list,6,0,empty,none,empty,none,k,1,1);
    auto barrier=uav_barrier(g_small.hud_stats.Get());list->ResourceBarrier(1,&barrier);
    ID3D12Resource* const srv[3] = {cur,prev,motion};
    const DXGI_FORMAT sf[3] = {typed(cur->GetDesc().Format),typed(prev->GetDesc().Format),DXGI_FORMAT_R32G32_FLOAT};
    hud_pass(list,5,0,srv,sf,empty,none,k,(w+7)/8,(h+7)/8);
    barrier=uav_barrier(g_small.hud_stats.Get());list->ResourceBarrier(1,&barrier);
    std::vector<D3D12_RESOURCE_BARRIER> b;
    add(b,g_small.hud_stats.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);flush(list,b);
    list->CopyBufferRegion(counts,0,g_small.hud_stats.Get(),32,16);
    add(b,g_small.hud_stats.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);flush(list,b);
    return true;
}

void SetDebugView(int mode) { g_debug_view.store(mode < 0 || mode > 3 ? 0 : mode); }
int DebugView() { return g_debug_view.load(); }
void SetProjectionWindow(bool on) { g_window_enabled.store(on); }
void SetProjectionWindowScissor(bool on) { g_window_scissor_wanted.store(on); }
bool ProjectionWindow() { return g_window_enabled.load(); }

bool ProjectionWindowScissor(uint64_t* depth, uint32_t* ew, uint32_t* eh)
{
    if (!g_window_scissor.load(std::memory_order_acquire)) return false;
    if (depth) *depth = g_window_depth.load();
    if (ew) *ew = g_window_ew.load();
    if (eh) *eh = g_window_eh.load();
    return true;
}

void SetJitter(bool on)
{
    std::lock_guard<std::mutex> lock(g.m);
    g.jitter_on = on;
    if (!on && !g.jit.applied) g.jit.valid = false;
}

bool Jitter()
{
    std::lock_guard<std::mutex> lock(g.m);
    return g.jitter_on;
}

void OnPresent(ID3D12CommandQueue* queue, na::referee::gpu::Presentation* receipt)
{
    na::capture::scene_blend::PollDx12(queue != nullptr);
    na::eventlog::TickFrame(); // every game Present: the event log's frame number
    na::game_msaa::Allow(Enabled() && !Paused() && settings::Get().MsaaRequested());
    std::lock_guard<std::mutex> lock(g.m);
    if (queue && g.queue.Get() == queue) {
        const void* source = receipt ? receipt->swapchain : nullptr;
        if (!settings::Get().referee_enabled.load(std::memory_order_relaxed)) source = nullptr;
        const bool source_changed = g.recovery_swapchain != source;
        if (source_changed) {
            g.recovery.Clear();
            g.recovery_swapchain = source;
        }
        {
            // Route selector: close this frame's structure + outcome.
            na::j2::FrameObservation& o = g.frame_agg.Observation();
            o.executed = g.submitted_frame == g.frame;
            if (receipt) {
                receipt->ordinal = g.frame;
                receipt->owns_temporal_inputs = g.enabled.load(std::memory_order_relaxed);
                receipt->eligible = o.scene;
                // Upload buffers may be reused with an earlier matrix patch, even after jitter stops.
                receipt->jittered = (g.jit.applied && g.jit.valid && g.jit.frame == g.frame) ||
                                    (settings::ComparisonBaseline() && g.jitter_writes.Size());
                receipt->submitted = o.scene && o.executed && g.placement_unproved != g.frame;
            }
            const uint64_t late = g.stats.inline_late_writes + g.stats.post_scene_batches;
            o.later_scene_write = o.executed && late > g.route_prev_late;
            na::capture::j2::OnFrameClosed(g.frame, late - g.route_prev_late); // evidence capture identity
            o.camera_missed = g.stats.no_camera > g.route_prev_no_camera;
            o.depth_state_missed = g.stats.no_state > g.route_prev_no_state;
            if (!o.executed && g.stats.frames) { // a present without DLAA, once DLAA has run at all: why
                if (o.camera_missed) ++g.stats.miss_no_camera;
                else if (o.depth_state_missed) ++g.stats.miss_no_state;
                else if (g.inline_mode && g.inl_frame != g.frame) ++g.stats.miss_no_candidate;
                else ++g.stats.miss_other;
            }
            if (g.stats.frames) { // every delivered/not-delivered edge, timed to the frame (sub-5 s flicker)
                static na::eventlog::Edge exec_edge;
                if (exec_edge.Changed(o.executed ? 1 : 0)) {
                    const char* why = o.executed ? "delivered"
                                    : o.camera_missed ? "no_camera"
                                    : o.depth_state_missed ? "no_depth_state"
                                    : (g.inline_mode && g.inl_frame != g.frame) ? "no_candidate" : "other";
                    const auto& fs = g.insertion_frame.decision;
                    const auto& ls = g.insertion_learned.decision;
                    char handoff[512];
                    na::eventlog::Emit("dlss", "delivered=%u why=%s inline=%u rejects=%u reject=\"%s\" later_scene_write=%u "
                                       "shape{writer=%llu occ=%u tr=%u cand=%u writes=%u dst=%llu} prev_shape{writer=%llu occ=%u tr=%u cand=%u} remembered=%d "
                                       "handoff=%s handoff_reader=\"%s\" inline_recorded=%u entries_after_dlss{this=%u prev=%u} lists=\"%s\" trace=\"%s\"",
                                       o.executed ? 1u : 0u, why, g.inline_mode ? 1u : 0u, unsigned(g.frame_rejects),
                                       g.frame_reject_text, o.later_scene_write ? 1u : 0u,
                                       (unsigned long long)fs.boundary_writer, fs.writer_occurrence, fs.final_transition, fs.final_candidate, fs.writes,
                                       (unsigned long long)fs.destination, (unsigned long long)ls.boundary_writer, ls.writer_occurrence,
                                       ls.final_transition, ls.final_candidate, g.delivered_shape_count,
                                       handoff_words(g.frame_handoff, handoff, sizeof handoff), g.handoff_reader, g.inl_frame == g.frame ? 1u : 0u,
                                       unsigned(g.frame_owned_entries), unsigned(g.prev_owned_entries), g.insertion_trace, g.frame_trace);
                }
            }
            {
                // Current-frame ownership by a supported upscaler: the GAME's own evaluations
                // this frame (J2's NGX calls are marked as injector calls and excluded).
                // Lifetime/creation counts are not ownership; when the game stops
                // evaluating, the selector relearns from structure.
                const uint64_t external = na::ngx::GetStats().evaluates_external + na::ffx::GetStats().upscale_dispatches +
                                          na::xess::GetStats().executes;
                o.interceptor = external > g.route_prev_external;
                g.route_prev_external = external;
            }
            const auto& incumbent = g.router.Current();
            const bool can_place = source && o.scene && !o.interceptor &&
                g.router.Mode() == na::j2::RouteMode::Auto && !g_native_reduced.load(std::memory_order_relaxed) &&
                !window_now() && !window_frame_now();
            uint64_t depth = 0, color = 0, lighting = 0;
            if (can_place) {
                na::observe::GetLiveSelection(&depth, &color);
                if (g_trace.lighting_pso.load(std::memory_order_acquire) &&
                    (!g.placement_trial.OwnsComparison() || g.placement_lighting)) {
                    std::lock_guard<std::mutex> trace_lock(g_trace.m);
                    const auto& first = g_trace.lighting[0];
                    if (g_trace.discovery_source == source && first.scene == color && first.native_depth == depth &&
                        first.lighting_pair(g_trace.lighting[1])) lighting = first.pso;
                }
            }
            if (receipt && can_place && o.executed && !o.camera_missed && !o.depth_state_missed) {
                using na::referee::shadow::Path;
                const auto& route = g.router.Current();
                auto& alternate = receipt->alternate;
                if (lighting)
                    alternate.placement = {Path::Inline, lighting};
                else if (route.route == na::j2::Route::Inline && o.consumer_in_later_list && g.frame_seq_complete) {
                    uint64_t producer = 0;
                    if (const auto* reader = na::j2::SeparateSceneReader(g.frame_seq, &producer)) {
                        using V = na::j2::ConsumerProfile::Verdict;
                        const auto verdict = g.profile.Judge(na::j2::MakeClass(reader->raw, g.scene_w, g.scene_h), producer);
                        if (verdict == V::Accepted || verdict == V::AcceptedWithProducer)
                            alternate.placement = {Path::Between, 0};
                    }
                } else if (route.route == na::j2::Route::Between && o.boundary_inside_list && o.inline_signature)
                    alternate.placement = {Path::Inline, o.inline_signature};
                if (alternate.placement.path != Path::None) {
                    na::observe::GetLiveSelection(&alternate.depth, &alternate.color);
                    alternate.generation = route.history_generation;
                }
            }
            g.route_prev_late = late;
            g.route_prev_no_camera = g.stats.no_camera;
            g.route_prev_no_state = g.stats.no_state;
            auto& placement = g.placement_trial;
            const bool was_candidate = placement.UsesCandidate();
            const auto previous_phase = placement.Comparison().Current();
            const auto now = GetTickCount64();
            const bool placement_available = can_place &&
                ((incumbent.route == Route::Inline && (lighting || g.frame_seq_complete)) ||
                 (lighting && incumbent.route == Route::Between));
            const uint64_t selection = placement_available ? na::observe::LiveSelectionVersion() : 0;
            const auto scope = placement_available ? referee::PlacementTrial::Scope{color, depth, incumbent.history_generation,
                                                                                     selection, lighting}
                                                   : referee::PlacementTrial::Scope{};
            const bool lost_lighting = g.placement_lighting && g.placement_lighting != lighting;
            const bool placement_invalidated = placement.OwnsComparison() &&
                (source_changed || !placement.Matches(scope) || lost_lighting);
            if (source_changed) {
                placement.ClearPresentation();
                g.placement_lighting = 0;
            } else if (placement_invalidated) placement.Invalidate(now);
            if (source) {
                using na::referee::shadow::Path;
                static referee::TrialSample sample;
                const bool can_nominate = can_place && o.executed && !o.camera_missed && !o.depth_state_missed;
                // An intact inline recording can run ahead during warmup,
                // but receives no candidate ticket.
                const bool warmup_fallback = g.inl_frame == g.frame && !placement.Ticket(g.frame);
                const bool candidate_submitted = o.executed && !o.later_scene_write &&
                    (g.placement_submitted == g.frame || warmup_fallback);
                referee::AdvancePlacement(placement, scope, can_nominate, lighting != 0, candidate_submitted, g.recovery,
                    g.frame, now, referee::gpu::TakeTrialSample,
                    [&](const referee::TrialSample& seen, bool active, bool candidate) {
                        const auto& context = seen.context;
                        if (context.color != color || context.depth != depth || context.generation != incumbent.history_generation)
                            return false;
                        if (!active && !lighting && referee::PlacementTrial::ShowsFlicker(seen) &&
                            seen.origin.stage != referee::FlickerStage::Unknown && native_discovery_enabled()) {
                            std::lock_guard<std::mutex> trace_lock(g_trace.m);
                            if (g_trace.native_resolution && !g_trace.find_lighting &&
                                (!g_trace.lighting_search_at ||
                                 g_trace.presents - g_trace.lighting_search_at >= g_trace.learned_interval)) {
                                g_trace.find_lighting = true;
                                g_trace.lighting_search_at = g_trace.presents;
                                g_trace.refresh_requested.store(true, std::memory_order_relaxed);
                            }
                        }
                        if (candidate)
                            return g.placement_lighting ? context.placement == referee::shadow::Placement{Path::Inline, g.placement_lighting}
                                                       : context.placement.path == Path::Between;
                        const auto incumbent_path = incumbent.route == Route::Between ? Path::Between : Path::Inline;
                        if (context.placement.path != incumbent_path) return false;
                        if (!active || placement.Comparison().Current() == referee::RouteTrial::Phase::Baseline)
                            return (lighting && seen.alternate == referee::shadow::Placement{Path::Inline, lighting}) ||
                                (!verified_native_reader() && seen.alternate.path == Path::Between);
                        return true;
                    }, sample, lighting && referee::gpu::ParityRoleSwapSeen(source, scope));
                if (previous_phase != referee::RouteTrial::Phase::Baseline &&
                    placement.Comparison().Current() == referee::RouteTrial::Phase::Baseline)
                    g.placement_lighting = lighting;
                // VARIANT: referee/proved-roles-kept: a proved role pair skips the baseline.
                if (placement.KeptByStructure() && !g.placement_lighting) g.placement_lighting = lighting;
            }
            if (!placement.OwnsComparison()) g.placement_lighting = 0;
            g_trace.active_lighting.store(placement.UsesCandidate() ? g.placement_lighting : 0, std::memory_order_release);
            if (was_candidate != placement.UsesCandidate()) {
                g.resume_reset = true;
                g.waiting_scene = {};
            }
            const auto& comparison = placement.Comparison();
            if (comparison.Current() != previous_phase)
                na::eventlog::Emit("dx12_route_trial", "next_frame=%llu phase=%s region=%u stops=%.3f/%.3f/%.3f regional=%u verified_reduction=%.4f why=%s",
                    (unsigned long long)(g.frame + 1), placement_invalidated ? "rejected" : comparison.Name(), comparison.Region(),
                    comparison.Baseline(), comparison.Candidate(), comparison.Confirmation(),
                    unsigned(comparison.Regional()), comparison.VerifiedReduction(),
                    placement_invalidated ? "the scene or comparison scope changed" : comparison.Reason());
            if (comparison.Current() != previous_phase && !placement_invalidated)
                referee::EmitTrialEvidence("dx12_route", g.frame + 1, comparison);
            const auto& d = g.router.OnFrame(o, placement.OwnsComparison());
            g.frame_agg.Reset();
            auto& r = g.stats.route;
            r.route = static_cast<uint32_t>(d.route);
            r.state = static_cast<uint32_t>(d.state);
            r.mode = static_cast<uint32_t>(g.router.Mode());
            r.matches = d.matches;
            r.observed = d.observed;
            r.generation = d.history_generation;
            r.changes = d.route_changes;
            r.scene_frames = d.scene_frames;
            r.executed_frames = d.executed_frames;
            r.placement_consistent = d.placement_consistent;
            r.contradictions = d.contradictions;
            r.unstable_windows = d.unstable_windows;
            r.contribution_established = d.contribution_established ? 1u : 0u;
            std::snprintf(r.reason, sizeof r.reason, "%s", d.reason);
            std::snprintf(r.missing, sizeof r.missing, "%s", d.missing);
            std::snprintf(r.change, sizeof r.change, "%s", d.change);
            {
                static na::eventlog::Edge route_edge;
                int64_t was = 0;
                if (route_edge.Changed(int64_t(r.route) << 16 | int64_t(r.state) << 8 | int64_t(r.mode), &was))
                    na::eventlog::Emit("route", "route=%u state=%u mode=%u was{route=%lld state=%lld mode=%lld} changes=%u reason=\"%s\" change=\"%s\" missing=\"%s\"",
                                       r.route, r.state, r.mode, was < 0 ? -1ll : (long long)(was >> 16), was < 0 ? -1ll : (long long)(was >> 8 & 0xFF),
                                       was < 0 ? -1ll : (long long)(was & 0xFF), unsigned(r.changes), r.reason, r.change, r.missing);
            }
            apply_route_locked(nullptr);
        }
        std::memcpy(g.stats.insertion_frame_trace, g.insertion_trace, sizeof g.insertion_trace);
        g.insertion_trace[0] = 0;
        g.insertion_trace_used = 0;
        if (g.inline_mode) {
            ++g.stats.inline_presents;
            if (g.submitted_frame == g.frame) ++g.stats.inline_covered;
            else if (g.insertion_frame.decision.writes)
                // The reason recorded at rejection time this frame (never a recycled
                // earlier success string); else no candidate reached the matcher.
                std::snprintf(g.stats.insertion_last_miss, sizeof g.stats.insertion_last_miss,
                    "frame=%llu rejects=%u %s", (unsigned long long)g.frame, g.frame_rejects,
                    g.frame_reject_text[0] ? g.frame_reject_text
                                           : "no candidate reached the matcher (no read of the scene colour after its last write was seen in a scene recording)");
            if (g.insertion_frame.decision.writes && g.submitted_frame != g.frame) {
                char why[200];
                std::snprintf(why, sizeof why, "Inline DLAA missed this frame (%s).",
                              g.frame_reject_text[0] ? "the scene boundary did not match the learned one; see j2_last_miss" : "no boundary candidate");
                reason(why); // not the previous frame's "running" text
            }
            g.stats.active = g.submitted_frame == g.frame;
        }
        if (g.submitted_frame == g.frame && g.submitted_boundary.color &&
            g.stats.inline_late_writes + g.stats.post_scene_batches > g.route_prev_late_class) {
            // A once-terminal boundary can become intermediate when an optional
            // scene pass appears. Withdraw every cached alias matching the actual
            // executed prefix; otherwise FindBoundary rescues it forever despite
            // the entry profile learning "middle", and the route cycles 3 on/2 off.
            // Do this only after submission and observed later writes. The current
            // completed frame still teaches its true final boundary below.
            int kept = 0;
            for (int i = 0; i < g.delivered_shape_count; ++i) {
                if (na::j2::MatchesBoundary(g.delivered_shapes[i], g.submitted_boundary.color,
                        g.submitted_boundary.depth, g.submitted_boundary.decision)) {
                    ++g.stats.entry_shapes_retired;
                } else g.delivered_shapes[kept++] = g.delivered_shapes[i];
            }
            g.delivered_shape_count = kept;
            g.stats.entry_shapes = static_cast<uint32_t>(kept);
        }
        g.submitted_boundary = {};
        if (g.insertion_frame.color) {
            g.insertion_learned = g.insertion_frame;
            g.learned_delivered = g.submitted_frame == g.frame;
            if (g.submitted_frame == g.frame && g.stats.inline_late_writes + g.stats.post_scene_batches == g.route_prev_late_class) {
                // Remember only deliveries that survived the remaining observed scene work.
                const auto same = [](const State::LearnedInsertion& a, const State::LearnedInsertion& b) {
                    return a.color == b.color && a.depth == b.depth && a.decision.final_candidate == b.decision.final_candidate &&
                           a.decision.final_transition == b.decision.final_transition && a.decision.boundary_writer == b.decision.boundary_writer &&
                           a.decision.writer_occurrence == b.decision.writer_occurrence && a.decision.destination == b.decision.destination &&
                           a.decision.pipeline == b.decision.pipeline;
                };
                int at = g.delivered_shape_count < State::kShapes ? g.delivered_shape_count : State::kShapes - 1;
                for (int k = 0; k < g.delivered_shape_count; ++k) if (same(g.delivered_shapes[k], g.insertion_frame)) { at = k; break; }
                for (int k = at; k > 0; --k) g.delivered_shapes[k] = g.delivered_shapes[k - 1];
                g.delivered_shapes[0] = g.insertion_frame;
                if (at == g.delivered_shape_count && g.delivered_shape_count < State::kShapes) ++g.delivered_shape_count;
                g.stats.entry_shapes = static_cast<uint32_t>(g.delivered_shape_count);
            }
        }
        {
            // Placement profile: label this frame's consumers from the submission-ordered
            // writes and reads (facts once the frame is closed) and learn their classes.
            if (g.frame_seq_complete && !g.frame_seq.empty() && g.scene_w) {
                g.entries.Observe(g.frame_seq,true,g.frame);
                g.stats.entry_keys=static_cast<uint32_t>(g.entries.Size());g.stats.entry_ctx_keys=static_cast<uint32_t>(g.entries.ContextSize());
                std::vector<na::j2::Labelled> labels;
                na::j2::LabelFrame(g.frame_seq, g.scene_w, g.scene_h, labels);
                for (const auto& lab : labels) g.profile.Observe(lab, g.frame);
                ++g.stats.labelled_frames;
            } else if (!g.frame_seq.empty()) {
                ++g.stats.unlabelled_frames;
            }
            if (g.submitted_frame == g.frame && g.stats.inline_late_writes + g.stats.post_scene_batches > g.route_prev_late_class) note_late_frame();
            // A class-triggered DLAA followed by more scene content: demote that class now.
            if (g.class_fired && g.submitted_frame == g.frame && g.stats.inline_late_writes + g.stats.post_scene_batches > g.route_prev_late_class) {
                // The route tolerates an isolated misplacement; the pattern that caused it
                // does not keep its acceptance.
                g.profile.Contradict(g.fired_class, g.fired_producer, g.frame, g.fired_context);
                if (g.fired_class.op == na::j2::Op::Barrier) ++g.stats.barrier_contradictions;
                else ++g.stats.class_contradictions;
            }
            g.route_prev_late_class = g.stats.inline_late_writes + g.stats.post_scene_batches;
            g.class_fired = false;
            g.fired_mode = 0;
            g.fired_barrier_event = false;
            g.frame_seq.clear();
            g.frame_seq_complete = true;
            na::observe::ResetDerived();
            g.stats.profile_accepted = g.profile.AcceptedCount();
            g.stats.profile_rejected = g.profile.RejectedCount();
            g.stats.profile_ambiguous = g.profile.AmbiguousCount();
            g.stats.profile_entries = static_cast<uint32_t>(g.profile.Size());
            g.stats.profile_forgotten = g.profile.Evictions();
            // An inline recording that was never submitted within two frames is released
            // (its capture slot retired; the frame already counted as missed).
            if (g.inl.valid && g.frame >= g.inl.frame + 2) {
                na::capture::j2::Discard(g.inl.history.capture, true);
                g.inl.history.capture = 0;
                g.inl.valid = false; g.inl_redirected = false;
                ++g.stats.expired_inline;
            }
        }
        g.insertion_frame = {};
        update_window(g.submitted_frame == g.frame);
        // I1.4: what the Present-time source may use for the frame that closes now.
        g.pcam = {};
        if (g.jit.valid && g.jit.applied && g.jit.frame == g.frame) {
            const auto L = g.jit.layout ? na::camera::Layout::ColumnMajor : na::camera::Layout::RowMajor;
            const std::vector<uint8_t> jb(g.jit.jvp[g.jit.layout], g.jit.jvp[g.jit.layout] + 64);
            const na::camera::Matrix m = na::camera::LoadMatrix(jb, 0, L);
            na::camera::Candidate c{};
            if (na::camera::ViewProjection(m, c)) {
                g.pcam.valid = true; g.pcam.frame = g.frame; g.pcam.vp = m;
                g.pcam.px[0] = g.jit.px[0]; g.pcam.px[1] = g.jit.px[1];
            }
        }
        g.depth_clears_closed = g_depth_clears.exchange(0, std::memory_order_relaxed);
        {
            uint64_t dsel = 0, csel = 0;
            na::observe::GetLiveSelection(&dsel, &csel);
            g_clear_watch.store(dsel, std::memory_order_relaxed);
        }
        g.stats.depth_clears_last = g.depth_clears_closed;
        // Stability gate: judge the frame that just ended.
        if (g.q_attempt_frame.load(std::memory_order_relaxed)==g.frame) {
            if (g.q_ok_frame.load(std::memory_order_relaxed)==g.frame) ++g.q_run;
            else { if (g.q_run>=g_quality_warmup) g_nb.q_drops.fetch_add(1,std::memory_order_relaxed); g.q_run=0; }
        }
        depth_frame_end_locked();
        taa12_frame_end(g.frame);
        ++g.frame;
        g_taa12_frame.store(g.frame, std::memory_order_relaxed);
        g.wwii_submitted_camera = {};
        g.native_deferred = {};
        vpj_advance();
        update_draw_replay();
        update_depth_reads();
        g.jit.valid = false; // J1: the next camera block starts a new jitter sample
        g.inline_sample_locked = false;
        g.inline_camera_submitted = false;
        g.stats.inline_frame_rejects = g.frame_rejects;
        g.frame_rejects = 0;
        g.frame_reject_text[0] = 0;
        g.prev_owned_entries = g.frame_owned_entries;
        g.frame_owned_entries = 0;
        g.frame_handoff = 0;
        g.handoff_reader[0] = 0;
        g.frame_trace[0] = 0;
        g.frame_trace_used = 0;
        if (g.scene_batches_cur) {
            g.batch_hist[g.batch_hist_n++ % 16] = static_cast<uint8_t>(g.scene_batches_cur > 255 ? 255 : g.scene_batches_cur);
            uint32_t votes[256] = {};
            const uint32_t n = g.batch_hist_n < 16 ? g.batch_hist_n : 16;
            for (uint32_t i = 0; i < n; ++i) ++votes[g.batch_hist[i]];
            uint32_t best = 0;
            for (uint32_t c = 1; c < 256; ++c) if (votes[c] > votes[best]) best = c;
            g.scene_batches_target = best;
            g.stats.scene_batches = g.scene_batches_cur;
            g.stats.scene_batches_target = best;
            if (g.scene_batches_cur > g.stats.scene_batches_max) g.stats.scene_batches_max = g.scene_batches_cur;
        }
        g.scene_batches_cur = 0;
    } else if (receipt) {
        *receipt = {};
    }
}

void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn forward)
{
    // A layer between the game and the driver (the debug layer, a capture tool, an overlay that wraps the queue) can
    // pass a submission we forward back through this hook on the same thread, while g.m is still held: that inner call
    // is our own forwarding, and only goes on.
    static thread_local bool t_inside = false;
    if (t_inside) {
        forward(queue, count, lists);
        return;
    }
    struct Inside { Inside() { t_inside = true; } ~Inside() { t_inside = false; } } inside;
    if (forward) g_forward.store(forward, std::memory_order_relaxed);
    if (lists && count) { try { trace_submit(queue, count, lists); } catch (...) {} }
    if (lists && count) { try { live_hud_submitted(count, lists); } catch (...) {} } // live Frame Generation: queue order is certain here
    if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused() || !queue || !lists || !count) {
        forward(queue, count, lists);
        return;
    }
    const na::observe::HostWorkScope host; // our objects and our list are never observed as the game's
    std::unique_lock<std::mutex> lock(g.m);
    if (g.latched && retryable_latch_due()) g.latched = false;
    if (g.latched) {
        g.stats.active = false;
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    ++g.stats.submissions;
    {
        // [j2] route=auto|between|inline (diagnostic overrides); legacy inline=1 = inline override.
        const uint32_t rm = na::settings::Get().j2_route.load();
        const na::j2::RouteMode mode = rm == 1 ? na::j2::RouteMode::ForceBetween
                                     : (rm == 2 || na::settings::Get().j2_inline.load()) ? na::j2::RouteMode::ForceInline
                                     : na::j2::RouteMode::Auto;
        g.router.SetMode(mode);
        apply_route_locked(queue);
    }
    uint64_t selected_depth = 0, selected_color = 0;
    bool requires_screen = false;
    na::observe::GetLiveSelection(&selected_depth, &selected_color, &requires_screen);
    if (requires_screen && !selected_color && !g.device && native_discovery_enabled() &&
        queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        uint64_t depth = 0, color = 0;
        na::observe::GetScreenSelection(&depth, &color);
        for (UINT i = 0; color && depth && i < count; ++i) {
            if (!lists[i] || !na::observe::ListRendersTo(lists[i], color, depth)) continue;
            ensure_device(queue);
            break;
        }
    }
    depth_batch_open_locked(lists, count, selected_depth);
    if(vpj_mode()&&selected_depth)for(UINT i=0;i<count;++i){
        const auto sample = na::observe::ListSceneViewportJitter(lists[i], selected_depth);
        if (sample.packed) {
            if (g.vpj_submitted_frame != g.frame || g.vpj_submitted_depth != selected_depth) g.vpj_submitted.Clear();
            g.vpj_submitted.Include(sample);
            g.vpj_submitted_frame = g.frame;
            g.vpj_submitted_depth = selected_depth;
        }
    }
    if (selected_color && selected_color != g.scene_color_id) {
        // A different scene image: its size is the class reference; the old profile does not apply.
        g.scene_color_id = selected_color;
        g.scene_single_subresource = false;
        g.scene_w = g.scene_h = 0;
        g.profile.Clear();
        g.entries.Clear();
        ComPtr<ID3D12Resource> c;
        c.Attach(na::observe::AcquireResource(selected_color));
        if (c) {
            const D3D12_RESOURCE_DESC cd = c->GetDesc();
            g.scene_single_subresource = cd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && cd.MipLevels == 1 && cd.DepthOrArraySize == 1;
            g.scene_w = static_cast<uint32_t>(cd.Width);
            g.scene_h = cd.Height;
        }
    }
    na::wwii::SceneCameraReceipt scene_camera_to_submit;
    UINT after_last_selected_write = 0;
    if (selected_color && selected_depth) for (UINT i = 0; i < count; ++i) {
        if (!lists[i]) continue;
        const auto id = na::observe::IdOf(lists[i]);
        const auto decision = na::observe::ListInsertionDecision(lists[i], selected_color);
        if (decision.truncated || decision.states_unknown) {
            // Name a list that reached a limit. A truncated one leaves the frame unknown: without this it
            // looked like a list that never touches the scene, and DLAA waited for ever without a reason.
            if (decision.truncated) g.frame_seq_complete = false;
            static uint64_t seen[2]; // submissions are serialized by our lock
            const uint64_t n = ++seen[decision.truncated ? 0 : 1];
            if (n == 1 || n % 4096 == 0)
                na::eventlog::Emit("command_list_limit", "api=dx12 list=%llu what=\"%s\" times=%llu", (unsigned long long)id,
                                   decision.truncated ? "more scene reads and target changes than are kept; the frame is not used"
                                                      : "resource states not fully known", (unsigned long long)n);
        }
        if (decision.writes) after_last_selected_write = i + 1;        if (decision.writes && g.scene_w && g.scene_h) { // I1.1: this frame's scene was drawn at this size
            g.stats.seen_scene_w = g.scene_w; g.stats.seen_scene_h = g.scene_h; g.stats.seen_scene_frame = g.frame;
        }
        if ((decision.writes || decision.all_reads) && g.frame_seq_complete) {
            // Placement profile: this list's writes and consumers, in submission order.
            // 512 events silently dropped later lists in the Sniper frames and
            // taught early barriers as final ones. Bound the complete frame, and
            // never train on an unmarked prefix when that bound is exceeded.
            if (!na::observe::ListColorEvents(lists[i], selected_color, g.frame_seq)) g.frame_seq_complete = false;
            constexpr size_t kMaxFrameEvents = 16384;
            if (g.frame_seq.size() > kMaxFrameEvents) {
                g.frame_seq.resize(kMaxFrameEvents);
                g.frame_seq_complete = false;
                static uint64_t seen = 0;
                if (++seen == 1 || seen % 4096 == 0)
                    na::eventlog::Emit("command_list_limit", "api=dx12 list=%llu what=\"the frame's lists together hold more scene reads and target changes than are kept\" times=%llu",
                                       (unsigned long long)id, (unsigned long long)seen);
            }
        }
        {
            // Structure for the route selector, in submission order.
            na::j2::ListSummary sum;
            sum.renders_scene = na::observe::ListRendersTo(lists[i], selected_color, selected_depth);
            sum.color_writes = decision.writes;
            sum.reads = decision.all_reads + decision.derived_reads; // a read of a copy of the scene continues its chain
            sum.reads_after_last_write = decision.final_candidate ? 1u : 0u;
            sum.consumed_after_last_write = decision.consumed_after_last_write;
            sum.clears_color = g.scene_single_subresource && decision.cleared_full_view;
            sum.boundary_signature = na::j2::BoundarySignature(decision);
            g.frame_agg.AddList(sum);
            if (sum.renders_scene) {
                if (g.inline_mode && g.queue.Get() == queue && g.wwii_scene_camera.load(std::memory_order_relaxed) && vpj_mode()) {
                    const uint32_t submitted_writes = g.wwii_submitted_camera.Matches(g.frame, selected_color, selected_depth) ?
                        g.wwii_submitted_camera.writes : 0;
                    if (decision.writes > std::max(submitted_writes, scene_camera_to_submit.writes)) {
                        const auto camera = wwii_scene_camera(lists[i], selected_color, selected_depth, decision.writes);
                        if (camera.writes) scene_camera_to_submit = camera;
                    }
                }
                // Present must be attributable to learn, and every route needs DLSS:
                // start it here (host-work scope), never from Present.
                if (!g.device) ensure_device(queue);
                if (g.device && g.queue.Get() == queue && !g.dlss_ready && g.dlss_tried_frame != g.frame) {
                    g.dlss_tried_frame = g.frame;
                    dlss_on();
                }
            }
        }
        if ((decision.writes || decision.all_reads) && g.insertion_trace_used < sizeof g.insertion_trace - 160) {
            const int n = std::snprintf(g.insertion_trace + g.insertion_trace_used, sizeof g.insertion_trace - g.insertion_trace_used,
                " L%llu:w%u/r%u/f%u/d%llu/p%llu/b%llu:%u%s", (unsigned long long)id, decision.writes,
                decision.all_reads, decision.final_candidate, (unsigned long long)decision.destination,
                (unsigned long long)decision.pipeline, (unsigned long long)decision.boundary_writer,
                decision.writer_occurrence, g.inl.valid && g.inl.list == lists[i] ? "*" : "");
            if (n > 0) g.insertion_trace_used += static_cast<size_t>(n);
        }
        if (!na::observe::ListRendersTo(lists[i], selected_color, selected_depth)) continue;
        // Command-list objects are pooled/reused. Learn the last scene-writing
        // recording in SUBMISSION order across this frame, not the prior job
        // assigned to this particular object. A later write-only list invalidates
        // an earlier consumer; a later consumer after that write replaces it.
        if (decision.writes) {
            if (g.insertion_frame.decision.final_candidate != decision.final_candidate)
                ++g.stats.insertion_changes;
            // Learned in SUBMISSION order from recordings actually submitted (the team #4);
            // a recording that is never submitted cannot replace the learned anchor.
            g.insertion_frame = {selected_color, selected_depth, decision};
        }
        ++g.stats.insertion_traces;
        if (decision.candidates) {
            g.stats.insertion_list = id;
            g.stats.insertion_reads = decision.candidates;
            g.stats.insertion_final = decision.final_candidate;
            g.stats.insertion_writes = decision.writes;
            g.stats.insertion_destination = decision.destination;
            g.stats.insertion_pipeline = decision.pipeline;
        }
    }
    const bool lighting_owns = g.placement_lighting && g.placement_trial.UsesCandidate() &&
        g_trace.active_lighting.load(std::memory_order_acquire) == g.placement_lighting &&
        g.placement_trial.Matches({selected_color, selected_depth, g.router.Current().history_generation,
                                   na::observe::LiveSelectionVersion(), g.placement_lighting});
    // An inline recording is committed when its list is submitted, whatever the route: DLAA at the game's temporal
    // pass is recorded in the list that holds that pass, also when the scene reaches it between lists.
    if (g.inline_mode || lighting_owns || g.inl.valid) {
        // Count actual observed writes after our insertion, including later
        // lists without the scene depth bound. This is not a full-overwrite claim.
        bool after = g.submitted_frame == g.frame;
        for (UINT i = 0; i < count; ++i) {
            if (!lists[i]) continue;
            const bool lighting = g.inl.history.referee_lighting_reader &&
                (g.inl.valid || g.placement_submitted == g.frame);
            const auto color = lighting ? g.inl.color : selected_color;
            const auto d = na::observe::ListInsertionDecision(lists[i], color);
            if (g.inl.valid && lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec) {
                if (d.writes > g.inl.writes) { g.stats.inline_late_writes += d.writes - g.inl.writes; note_late_writer(lists[i], color, g.inl.writes, 1, d.writes - g.inl.writes); }
                after = true;
            } else if (after) { g.stats.inline_late_writes += d.writes; if (d.writes) note_late_writer(lists[i], color, 0, 2, d.writes); }
        }
        // Inline mode: no J2 list is inserted; DLAA is already inside the game's list.
        // Its history is committed when that list is actually submitted.
        bool has = false;
        UINT consumer_at = 0;
        if (g.inl.valid)
            for (UINT i = 0; i < count && !has; ++i)
                if ((has = lists[i] == g.inl.list && na::observe::ListRecording(lists[i]) == g.inl.rec)) consumer_at = i;
        // The team bafa40a: a native delivery recorded before its separate scene producer
        // was submitted is valid only if that producer recording executes first on
        // this queue: submitted here earlier, or earlier in this same batch.
        bool producer_order = true;
        const char* producer_refusal = nullptr;
        if (has && g.inl.history.native_delivery && g.inl.producer) {
            producer_order = g.inl.producer.Ready(queue);
            for (UINT j = 0; j < consumer_at && !producer_order; ++j)
                producer_order = lists[j] && uint64_t(na::observe::IdOf(lists[j])) == g.inl.producer_list && na::observe::ListRecording(lists[j]) == g.inl.producer_rec;
            if (!producer_order) producer_refusal = "The scene producer was not submitted before the upscale list on this queue.";
        }
        // Delivery target written again later in the same recording than the delivery.
        uint32_t later_dest_writes = 0;
        if (has && g.inl.history.native_delivery && g.inl.dest) {
            const auto w = na::observe::ListInsertionDecision(lists[consumer_at], g.inl.dest).writes;
            if (w > g.inl.dest_writes) later_dest_writes = w - g.inl.dest_writes;
        }
        if (has && g_taa12_commit.op && g_taa12_commit.list == uint64_t(na::observe::IdOf(lists[consumer_at])) &&
            g_taa12_commit.recording == g.inl.rec)
            taa12_submitted();
        const bool lighting_binding_changed = has && g.inl.history.referee_lighting_reader &&
            na::observe::RefreshNativeOperation(*g.inl.history.referee_lighting_reader) != 0;
        if (lighting_binding_changed) g.placement_unproved = g.frame;
        jitter_batch(lists, count);
        for (UINT i = 0; i < count; ++i) { // diagnostic only: was a reader in this batch refused under an earlier frame number?
            if (!lists[i]) continue;
            const uint64_t rec = na::observe::ListRecording(lists[i]);
            for (const auto& r : g.refused_readers)
                if (rec && r.list == lists[i] && r.rec == rec && r.frame != g.frame)
                    g.frame_handoff |= r.by_submitted ? kHoEarlyVsSubmit : kHoEarlyVsInline;
        }
        for (UINT i = 0; i < count; ++i)
            if (lists[i] && na::observe::ListReferences(lists[i], selected_depth) &&
                !na::observe::ListRootConstantBuffers(lists[i]).empty())
                g.inline_camera_submitted = true;
        ID3D12GraphicsCommandList* ours = nullptr;
        PendingHistory pending;
        int before=lighting_owns ? -1 : record_deferred_native(queue,lists,count,&ours,pending);
        ft(" |");
        const bool placement_candidate = g.placement_trial.UsesCandidate() && !g.placement_lighting && !window_now() && !window_frame_now() &&
            settings::Get().referee_enabled.load(std::memory_order_relaxed) &&
            g.placement_trial.Matches({selected_color, selected_depth, g.router.Current().history_generation,
                                       na::observe::LiveSelectionVersion()});
        if (before<0 && !lighting_owns && !g_native_reduced.load(std::memory_order_relaxed) && !verified_native_reader() && !g.inl.valid &&
            g.submitted_frame != g.frame && g.queue.Get() == queue && g.dlss_ready &&
            selected_color && selected_depth && g.router.Mode() == na::j2::RouteMode::Auto)
            before=record_between_consumer(lists,count,selected_color,selected_depth,&ours,pending,placement_candidate,after_last_selected_write);
        else if (before<0 && !g_native_reduced.load(std::memory_order_relaxed))
        {
            g.frame_handoff |= g.inl.valid ? kHoBlockedInline : g.submitted_frame == g.frame ? kHoBlockedOwned : kHoBlockedOther;
            ft("x%c", g.inl.valid ? 'I' : g.submitted_frame == g.frame ? 'O' : g.queue.Get() != queue ? 'q' : !g.dlss_ready ? 'd'
                          : !(selected_color && selected_depth) ? 's' : 'm');
        }
        if (before >= 0) {
                std::vector<ID3D12CommandList*> batch(lists, lists + count);
                batch.insert(batch.begin() + before, ours);
                Slot& slot = g.slots[g.slot];
                g.slot = (g.slot + 1) % kRing;
                na::dlss::BeforeExecute(queue, static_cast<UINT>(batch.size()), batch.data());
                forward(queue, static_cast<UINT>(batch.size()), batch.data());
                na::dlss::OnExecuted(queue, static_cast<UINT>(batch.size()), batch.data());
                g.tracker = pending.tracker;
                if (pending.has_interlopers) g.interlopers = pending.interlopers;
                g.eval_selection_version = pending.selection_version;
                committed_sources(pending);
                picture_submitted(g.frame);
                if (pending.referee_handoff) g.placement_submitted = g.frame;
                if (!pending.keep_reset) g.resume_reset = false;
                g.stats.active = true;
                ++g.stats.frames;
                if (pending.native_delivery) { ++g.stats.native_deliveries; native_delivery_submitted(true,nullptr,0,g.frame); }
                else ++g.stats.between_observed;
                if (pending.cut) ++g.stats.cuts;
                for (UINT i = static_cast<UINT>(before); i < count; ++i)
                    if (lists[i]) g.stats.inline_late_writes += na::observe::ListInsertionDecision(lists[i], selected_color).writes;
                slot.fence_value = g.fence_next++;
                queue->Signal(g.fence.Get(), slot.fence_value);
                na::capture::j2::Submitted(pending.capture, queue, g.stats.submissions, pending.recovery_tools, pending.recovery_applied);
                na::j2::compute_flow::Committed(pending.compute_flow);
                na::j2::compute_flow::Committed(pending.compute_flow_prime);
                reason(pending.native_delivery ? "Native scene DLSS reconstructed between the upscale and the game's next list." :
                    "Live DLAA is running before a learned post-processing consumer in a separate list.");
                return;
        }
        na::capture::j2::Discard(pending.capture, false);
        const auto resolved = has && queue == g.queue.Get() && producer_order && !lighting_binding_changed && g.inl.frame == g.frame
            ? g.inl.history.resolved_raster : na::observe::ResolvedRaster{};
        lock.unlock();
        forward(queue, count, lists);
        if (resolved.sample) na::observe::SubmitResolvedRaster(resolved);
        if (!has && !scene_camera_to_submit.writes) return;
        lock.lock();
        // A recording only contributes its pose after forwarding the work on
        // the scene queue. If Present closed the frame meanwhile, drop it.
        if (scene_camera_to_submit.Matches(g.frame, selected_color, selected_depth) &&
            (!g.wwii_submitted_camera.Matches(g.frame, selected_color, selected_depth) ||
             scene_camera_to_submit.writes > g.wwii_submitted_camera.writes))
            g.wwii_submitted_camera = scene_camera_to_submit;
        if (!has) return;
        g.tracker = g.inl.history.tracker;
        if (g.inl.history.has_interlopers) g.interlopers = g.inl.history.interlopers;
        g.eval_selection_version = g.inl.history.selection_version;
        committed_sources(g.inl.history);
        g.submitted_boundary = g.inl.boundary;
        if (g.inl.history.native_delivery) { native_delivery_submitted(producer_order, producer_refusal, later_dest_writes, g.frame); probe_submitted(g.inl.frame, producer_order); }
        if (g.inl.history.native_delivery && producer_order) ++g.stats.native_deliveries;
        picture_submitted(g.frame);
        if (g.inl.history.referee_handoff && producer_order && !later_dest_writes && !lighting_binding_changed)
            g.placement_submitted = g.frame;
        if (!g.inl.history.keep_reset) g.resume_reset = false;
        // A delivery that read an unwritten depth snapshot: its history is not trusted.
        if (!producer_order || lighting_binding_changed) g.resume_reset = true;
        if (g.inl.history.cut) ++g.stats.cuts;
        ++g.stats.frames;
        ++g.stats.inline_frames;
        if (g.stats.inline_jitter_x != 0 || g.stats.inline_jitter_y != 0) ++g.stats.inline_jittered;
        g.stats.active = true;
        g.slots[g.inl.slot].fence_value = g.fence_next++;
        queue->Signal(g.fence.Get(), g.slots[g.inl.slot].fence_value);
        if (g.inl_redirected) { g_nb.redirect_submitted.fetch_add(1, std::memory_order_relaxed); g.inl_redirected = false; }
        na::capture::j2::Submitted(g.inl.history.capture, queue, g.stats.submissions, g.inl.history.recovery_tools, g.inl.history.recovery_applied);
        na::j2::compute_flow::Committed(g.inl.history.compute_flow);
        na::j2::compute_flow::Committed(g.inl.history.compute_flow_prime);
        g.inl.history.capture = 0;
        g.inl.valid = false;
        reason(g_native_reduced.load(std::memory_order_relaxed)?"Native scene DLSS reconstructed at full output before later game draws.":
            "Live DLAA is running inside the game's scene list (post-processing shares it).");
        return;
    }
    if (requires_screen) {
        if (!selected_color) reason("Waiting for the active scene rectangle to reach the screen.");
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    if (g.router.Current().route != na::j2::Route::Between) {
        // Observing, or a route that J2 does not run between lists (none / interceptor).
        const auto& d = g.router.Current();
        char why[200];
        std::snprintf(why, sizeof why, "%s %s", d.route == na::j2::Route::None ? "Choosing where DLAA belongs:" : "Route:", d.reason);
        reason(why);
        if (d.route == na::j2::Route::None) { // still observing: say in the status line whether a scene was chosen at all
            uint64_t ds = 0, cs = 0;
            na::observe::GetLiveSelection(&ds, &cs);
            if (!ds || !cs) ++g.stats.no_selection;
        }
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    if (g.submitted_frame == g.frame) {
        ++g.stats.duplicate_submissions;
        uint64_t dsel = 0, csel = 0;
        na::observe::GetLiveSelection(&dsel, &csel);
        if (g.jitter_on) count_post_dlaa(lists, 0, count, dsel); // later batches of a frame whose DLAA already ran
        // Scene drawing after our DLAA (this frame's insertion was too early): counted so
        // the next frame inserts after it, and reported (post_scene).
        if (dsel && csel) {
            // A batch that CLEARS the colour starts the image over (a repeat or another
            // view), not more of the same scene: not counted. A depth clear alone is
            // fine (first-person weapons are drawn that way onto the same image).
            bool scene_here = false, restarts = false;
            for (UINT i = 0; i < count; ++i) {
                if (!lists[i]) continue;
                if (na::observe::ListRendersTo(lists[i], csel, dsel)) {
                    scene_here = true;
                    if (na::observe::ListClearsTarget(lists[i], csel)) restarts = true;
                }
            }
            if (scene_here && !restarts) {
                ++g.scene_batches_cur; ++g.stats.post_scene_batches;
                for (UINT i = 0; i < count; ++i)
                    if (lists[i] && na::observe::ListRendersTo(lists[i], csel, dsel)) { note_late_writer(lists[i], csel, 0, 3, 1); break; }
            }
        }
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    uint64_t depth_id = 0, color_id = 0;
    na::observe::GetLiveSelection(&depth_id, &color_id);
    jitter_batch(lists, count); // J1, before anything in this batch is forwarded
    if (!depth_id || !color_id) {
        ++g.stats.no_selection;
        reason("Waiting for discovery to choose the scene depth and colour.");
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    int scene = -1;
    bool before_reader = false, restarts = false;
    for (UINT i = 0; i < count; ++i) {
        // Prefer the last scene writer BEFORE the first explicit downstream
        // reader (AA, tonemap, etc.). A postprocess list may rebind the scene RTV
        // at its end; that rebind must not move us past its earlier read.
        if (lists[i] && scene >= 0 && na::observe::ListSamplesTexture(lists[i], color_id)) {
            before_reader = true;
            break;
        }
        if (lists[i] && na::observe::ListRendersTo(lists[i], color_id, depth_id)) {
            scene = static_cast<int>(i);
            if (na::observe::ListClearsTarget(lists[i], color_id)) restarts = true;
        }
    }
    // A batch that clears the colour starts the image over: it is scene batch 1 again.
    if (scene >= 0) g.scene_batches_cur = restarts ? 1 : g.scene_batches_cur + 1;
    // More scene batches are expected this frame (the last frame had them) and
    // post-processing has not started: DLAA waits for the last one.
    const bool wait_later = scene >= 0 && g.scene_batches_cur < g.scene_batches_target;
    ID3D12GraphicsCommandList* ours = nullptr;
    PendingHistory pending;
    // P4-0b: the flow pair needs a GPU wait between our pre list and our DLAA list.
    // Without the diagnostic split switch that is only done when no game list follows
    // the scene list in this submission (the game's lists keep their grouping).
    na::j2::flow::Ticket flow_ticket;
    const bool flow_pair_ok = scene >= 0 && (static_cast<UINT>(scene) + 1 == count || na::j2::flow::AllowSplit());
    if (scene < 0) {
        ++g.stats.no_scene_list;
    } else if (wait_later) {
        ++g.stats.waited_batches;
    } else if (!ensure_device(queue)) {
        // reason set
    } else {
        if (!dlss_on()) {
            // reason set
        } else if (record(lists, static_cast<UINT>(scene), depth_id, color_id, &ours, pending, nullptr, nullptr, nullptr, 0,
                          &flow_ticket, flow_pair_ok)) {
            g.stats.later_passes = na::observe::ListTargetsAfter(lists[scene], color_id, depth_id);
        } else if (window_frame_now()) {
            // Projection window: whatever stopped DLSS this frame, the corner must not reach the
            // screen clipped. Repeat the last result.
            na::capture::j2::Discard(pending.capture, false);
            na::j2::flow::Abandon(queue, flow_ticket);
            flow_ticket = {};
            pending = PendingHistory{};
            if (record(lists, static_cast<UINT>(scene), depth_id, color_id, &ours, pending, nullptr, nullptr, nullptr, 0, nullptr, false, true))
                ++g.stats.window_repeat_fallbacks;
        }
    }
    if (!wait_later) g.stats.active = ours != nullptr;
    if (scene >= 0 && !wait_later) g.jit.valid = false; // the scene closes this frame's jitter: the next camera block starts a new sample
    if (!ours) {
        na::capture::j2::Discard(pending.capture, false); // our list is reset before any GPU use
        na::j2::flow::Abandon(queue, flow_ticket);        // never leaves the flow engine waiting
        lock.unlock();
        forward(queue, count, lists);
        return;
    }
    if (before_reader) ++g.stats.between_observed; // an observed reader follows in this batch
    else ++g.stats.between_predicted;              // placed after a predicted last scene list
    std::vector<ID3D12CommandList*> batch(lists, lists + count);
    UINT ours_at = static_cast<UINT>(scene) + 1;
    if (flow_ticket.valid) batch.insert(batch.begin() + ours_at++, flow_ticket.pre); // P4-0b pre list, right before ours
    batch.insert(batch.begin() + ours_at, ours);
    const UINT n2 = static_cast<UINT>(batch.size());
    Slot& s = g.slots[g.slot];
    g.slot = (g.slot + 1) % kRing;
    na::dlss::BeforeExecute(queue, n2, batch.data());
    na::j2::flow::Submit(queue, flow_ticket, batch.data(), n2, ours_at, forward); // one forward unless a flow pair is consumed
    if (g.jitter_on) count_post_dlaa(lists, static_cast<UINT>(scene) + 1, count, depth_id); // same batch, after the DLAA list
    // The void D3D12 forward has now submitted our list. Failed recording/NGX
    // attempts above must never replace the previous submitted camera.
    g.tracker = pending.tracker;
    if (pending.has_interlopers) g.interlopers = pending.interlopers;
    g.eval_selection_version = pending.selection_version;
    committed_sources(pending);
    picture_submitted(g.frame);
    if (!pending.keep_reset) g.resume_reset = false;
    ++g.stats.frames;
    if (pending.cut) ++g.stats.cuts;
    if (g.stats.later_passes) {
        char why[160];
        std::snprintf(why, sizeof why, "Live DLAA is running (inserted after the scene list; it draws %u other targets after the scene).", g.stats.later_passes);
        reason(why);
    } else if (before_reader) {
        reason("Live DLAA is running before a later scene-colour reader.");
    } else {
        reason("Live DLAA is running.");
    }
    na::dlss::OnExecuted(queue, n2, batch.data());
    s.fence_value = g.fence_next++;
    queue->Signal(g.fence.Get(), s.fence_value);
    na::j2::flow::Committed(flow_ticket, g.fence.Get(), s.fence_value);
    na::j2::compute_flow::Committed(pending.compute_flow);
    na::j2::compute_flow::Committed(pending.compute_flow_prime);
    na::capture::j2::Submitted(pending.capture, queue, g.stats.submissions, pending.recovery_tools, pending.recovery_applied);
}

void SetLiveFrameGeneration(bool on) { g_live_fg.store(on, std::memory_order_release); }

uint32_t LiveHudJudgeCover(uint64_t interface_px, uint64_t total_px, uint32_t frames)
{
    using na::fglive::SplitSearch;
    using na::fglive::kCoverShow; using na::fglive::kCoverDropped; using na::fglive::kCoverHold;
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    // How much of the screen the Referee sees staying as it was while the picture under it changes: a game with
    // big panels may have that much separated as interface (core/live_frame_gen.hpp CoverLimit).
    const float screen_static = na::referee::belief::InterfaceShare();
    if (!g_live_hud.learned) return kCoverShow;
    if (!na::fglive::UsesSheet(static_cast<na::fglive::HudVariant>(g_live_hud.variant))) {
        // A direct backbuffer snapshot has no sheet copy point to move.
        auto& watch = g_live_hud.watch;
        watch.limit = na::fglive::CoverLimit(.5f, screen_static);
        if (watch.Feed(interface_px, total_px, frames) && watch.dropped % 20 == 1)
            na::eventlog::Emit("hud_cover", "variant=\"%s\" separated_pct=%.0f limit_pct=%.0f screen_static_pct=%.0f frames_in_a_row=%u times=%llu acted=0 "
                               "why=\"what is separated as interface covers more of the screen than the screen explains; only recorded for this variant\"",
                               g_live_hud.method, double(watch.last_share) * 100.0, double(watch.limit) * 100.0, double(screen_static) * 100.0, watch.need,
                               static_cast<unsigned long long>(watch.dropped));
        return kCoverShow;
    }
    if (g_live_hud.cover_drop) return kCoverDropped;
    g_live_hud.cover.limit = na::fglive::CoverLimit(.25f, screen_static);
    auto& split = g_live_hud.split;
    const auto measurement = split.ObserveMeasurement(g_live_hud.presents, total_px && frames);

    if (measurement == SplitSearch::Measurement::Lost) na::referee_ledger::EndHudSearch(split, true);
    if (measurement == SplitSearch::Measurement::Lost)
        na::eventlog::Emit("hud_split", "api=dx12 coverage measurements stopped; showing real pictures and retaining the copy point");
    if (measurement == SplitSearch::Measurement::Lost || measurement == SplitSearch::Measurement::Missing) return kCoverHold;
    if (measurement == SplitSearch::Measurement::Resumed) {
        na::eventlog::Emit("hud_split", "api=dx12 coverage measurements resumed");
        if (split.state == SplitSearch::State::Settled) g_live_hud.cover.clean_needed = 2;
    }
    if (split.state == SplitSearch::State::Trying) {
        if (!total_px || !frames || !na::referee_ledger::BeginHudSearch(split, true)) return kCoverHold;
        bool decided = false;
        const uint32_t tried = split.skip;
        const auto step = split.Feed(interface_px, total_px, frames, &decided, true);
        if (split.skip != tried) na::present::NoteHudRelearn();
        if (step != SplitSearch::Step::Hold) na::referee_ledger::EndHudSearch(split, true);
        g_hud_sheet_skip.store(split.skip, std::memory_order_release);
        if (decided)
            na::eventlog::Emit("hud_split", "trial %u: copy taken %u draws into the run of %u, separated as interface %.1f%% of the screen (limit %.0f%%) -> %s %u",
                               split.trials, tried, split.run, double(split.last_share) * 100.0, double(split.limit) * 100.0,
                               step == SplitSearch::Step::Show ? "settled at" : step == SplitSearch::Step::Fail ? "no split fits, run of" : "next try", split.skip);
        if (step == SplitSearch::Step::Fail) {
            ++g_live_hud.cover.dropped;
            g_live_hud.cover.last_share = split.last_share;
            g_live_hud.cover_drop = true;
            na::eventlog::Emit("fg_hud", "%s dropped by the picture: no copy point inside the run of %u draws leaves an interface over less than %.0f%% of the screen",
                               g_live_hud.method, split.run, double(split.limit) * 100.0);
            return kCoverDropped;
        }
        if (step == SplitSearch::Step::Show) { g_live_hud.known_skip = split.skip; g_live_hud.known_run = split.run; g_live_hud.cover.Reset(); }
        return kCoverHold; // also on the frame it settles: that frame's picture was taken at the last trial's point
    }
    if (!g_live_hud.cover.RecheckSplit(interface_px, total_px, frames)) {
        // Limit consecutive failures, not the number of HUD changes in a session.
        if (g_live_hud.cover.clean_run >= 24) g_live_hud.researches = 0;
        return g_live_hud.cover.clean_needed ? kCoverHold : kCoverShow;
    }
    if (split.HasOtherCopy() && g_live_hud.researches < 2) {
        if (!na::referee_ledger::BeginHudSearch(split, true)) return kCoverHold;
        ++g_live_hud.researches;
        na::eventlog::Emit("hud_split", "the settled copy point (%u draws into the run) now separates %.0f%% of the screen: searching again (%u)",
                           split.skip, double(g_live_hud.cover.last_share) * 100.0, g_live_hud.researches);
        split.RestartAfterLeak(na::fglive::CoverLimit(.25f, screen_static));
        na::present::NoteHudRelearn();
        split.holds_permit = true;
        g_hud_sheet_skip.store(split.skip, std::memory_order_release);
        return kCoverHold;
    }
    g_live_hud.cover_drop = true;
    na::eventlog::Emit("fg_hud", "%s dropped by the picture: the separated layer covered %.0f%% of the screen for %u frames in a row, after %u searches for a copy point "
                       "(an interface leaves most of the screen alone); judged %llu frames, dropped %llu times",
                       g_live_hud.method, double(g_live_hud.cover.last_share) * 100.0, g_live_hud.cover.need, g_live_hud.researches,
                       static_cast<unsigned long long>(g_live_hud.cover.judged),
                       static_cast<unsigned long long>(g_live_hud.cover.dropped));
    return kCoverDropped;
}

ID3D12Resource* LiveHudFree(const char** why)
{
    thread_local char t_why[112];
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    const bool for_this_frame = g_live_hud.fresh && g_live_hud.fresh_present + 1 == g_live_hud.presents; // submitted before THIS Present
    g_live_hud.fresh = false;
    if (for_this_frame && g_live_hud.target) return g_live_hud.target.Get();
    if (!g_live_hud.learned) strncpy_s(t_why, g_live_hud.verdict, _TRUNCATE);
    else strncpy_s(t_why, g_live_hud.why, _TRUNCATE);
    if (why) *why = t_why;
    return nullptr;
}

LiveHudStats GetLiveHudStatsAnyApi()
{
    if (!na::on12::NativeRoute()) return GetLiveHudStats();
    const auto h = na::native11::hud_free::GetStats();
    LiveHudStats s;
    s.learned = h.learned;
    s.learn_attempts = h.learn_attempts;
    s.grabs = s.redraws = s.submitted = h.pictures;
    s.skipped = h.skipped;
    s.relearns = h.relearns;
    s.cover_judged = h.cover_judged; s.cover_dropped = h.cover_dropped; s.cover_share = h.cover_share;
    s.split_state = h.split_state; s.split_skip = h.split_skip; s.split_run = h.split_run; s.split_trials = h.split_trials;
    strncpy_s(s.verdict, h.verdict, _TRUNCATE);
    strncpy_s(s.last_skip, h.last_skip, _TRUNCATE);
    strncpy_s(s.method, h.method, _TRUNCATE);
    snprintf(s.skip_counts, sizeof s.skip_counts, "%llu skipped (DX11: last reason in last_skip)", static_cast<unsigned long long>(h.skipped));
    return s; // GPU ms of the DX11 copies are not measured separately (they are in the game's own D3D11 work)
}

LiveHudStats GetLiveHudStats()
{
    LiveHudStats s;
    {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        s.learned = g_live_hud.learned;
        s.sheet = g_live_hud.sheet;
        s.learn_attempts = g_live_hud.learn_attempts;
        s.run = g_live_hud.run;
        s.redraws = g_live_hud.redraws;
        s.skipped = g_live_hud.skipped;
        s.blended_backgrounds = g_live_hud.blended;
        strncpy_s(s.verdict, g_live_hud.verdict, _TRUNCATE);
        strncpy_s(s.last_skip, g_live_hud.why, _TRUNCATE);
        strncpy_s(s.method, g_live_hud.method, _TRUNCATE);
        s.submitted = g_live_hud.submitted;
        s.relearns = g_live_hud.relearns;
        s.cover_judged = g_live_hud.cover.judged; s.cover_dropped = g_live_hud.cover.dropped; s.cover_share = g_live_hud.cover.last_share;
        s.split_state = static_cast<uint32_t>(g_live_hud.split.state); s.split_skip = g_live_hud.split.skip; s.split_run = g_live_hud.split.run; s.split_trials = g_live_hud.split.trials;
        size_t used = 0;
        for (const auto& w : g_live_hud.whys) {
            if (!w.n || used + 140 >= sizeof s.skip_counts) break;
            const int k = snprintf(s.skip_counts + used, sizeof s.skip_counts - used, "%s%llu x %s", used ? "; " : "", static_cast<unsigned long long>(w.n), w.text);
            if (k > 0) used += size_t(k);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_hud_sheet.m);
        s.grabs = g_hud_sheet.grabs;
    }
    const auto grab = na::gputime::GetStats(1), redraw = na::gputime::GetStats(2);
    s.grab_ms = grab.last_ms; s.grab_avg = grab.avg_ms;
    s.redraw_ms = redraw.last_ms; s.redraw_avg = redraw.avg_ms;
    return s;
}

int FormatInlineCost(char* out, size_t n)
{
    if (!out || !n) return 0;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const double us = 1e6 / double(f.QuadPart);
    uint64_t t[kIcCount];
    for (uint32_t i = 0; i < kIcCount; ++i) t[i] = g_ic_ticks[i].exchange(0, std::memory_order_relaxed);
    const uint64_t calls = g_ic_calls.exchange(0, std::memory_order_relaxed), deep = g_ic_deep.exchange(0, std::memory_order_relaxed),
                   mx = g_ic_max.exchange(0, std::memory_order_relaxed);
    return std::snprintf(out, n,
        "j2_inline_cost calls=%llu past_lock=%llu us{pre=%.0f lock_wait=%.0f query=%.0f match=%.0f record=%.0f camera=%.0f evaluate=%.0f after_record=%.0f setup=%.0f copies=%.0f flow=%.0f textures=%.0f game_motion=%.0f motion=%.0f ao=%.0f finish=%.0f} max_call_us=%.0f\r\n",
        (unsigned long long)calls, (unsigned long long)deep, t[kIcPre] * us, t[kIcLock] * us, t[kIcQuery] * us, t[kIcMatch] * us,
        t[kIcRecord] * us, t[kIcCamera] * us, t[kIcEvaluate] * us, t[kIcAfter] * us, t[kIcSetup]*us, t[kIcCopies]*us, t[kIcFlow]*us, t[kIcTextures]*us, t[kIcGameMotion]*us, t[kIcMotion]*us, t[kIcAO]*us, t[kIcFinish]*us, double(mx) * us);
}

bool FoldRefused(uint32_t level) { return level && g_fold.st.refused.load(std::memory_order_relaxed) == level; }
void FoldStatus(char* out, size_t n) { g_fold.st.Format(out, n); }
uint64_t FoldDeliveredFrames() { return g_fold_delivered_frames.load(std::memory_order_relaxed); }

bool TaaRouteStatus(char* out, size_t n, bool* offered)
{
    na::taa::RouteStatus s;
    {
        std::lock_guard<std::mutex> l(g_taa12_status_m);
        s = g_taa12_status;
    }
    if (offered) *offered = s.offered;
    // Under the game's TAA, DLAA's picture is sharpened as always; in its place or over it, it is the game's history.
    return na::taa::RouteStatusText(out, n, s) && s.way >= na::taa::Way::Cover;
}

Stats GetStats()
{
    std::lock_guard<std::mutex> lock(g.m);
    g.stats.frame_now = g.frame;
    if (g.game_motion_ok) g.game_motion.Describe(g.stats.game_motion, sizeof g.stats.game_motion);
    na::j2::depth_reads::Format(g.stats.depth_reads, sizeof g.stats.depth_reads);
    if (na::settings::Get().j2_draw_replay.load(std::memory_order_relaxed)) {
        na::observe::DrawReplayStats d{};
        na::observe::GetDrawReplayStats(&d);
        const char* state = !vpj_mode() ? "Requires viewport jitter mode." :
            !g.submitted_frame || g.frame > g.submitted_frame + 2 ? "Waiting for DLAA." :
            g.replay_fed_frame && g.replay_fed_frame + 2 >= g.frame ? "Replay motion available to DLSS." :
            !d.built && d.build_failed ? "Could not prepare a replay pipeline." :
            "Waiting for matching scene draws.";
        std::snprintf(g.stats.draw_replay, sizeof g.stats.draw_replay, "%s", state);
    } else {
        g.stats.draw_replay[0] = '\0';
    }
    return g.stats;
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(g.m);
    taa12_reset();
    g.recovery.Clear();
    g.placement_trial = referee::PlacementTrial{};
    g.placement_submitted = 0;
    g.placement_unproved = 0;
    g.placement_lighting = 0;
    g.recovery_swapchain = nullptr;
    g.depth32.Reset(); g.motion.Reset(); g.provenance.Reset(); g.output.Reset(); g.color_in.Reset(); g.sharp.Reset(); g.jshift.Reset();
    g.msaa = MsaaResolve{};
    for (auto& s : g.slots) { s.list.Reset(); s.alloc.Reset(); s.fence_value = 0; s.native_scale_resources={}; s.late_input_buffer={}; }
    na::j2::flow::Shutdown(); // before the device and J2's fence go
    na::j2::depth_reads::Shutdown(); // the game's views go back to its own depth; the twin's users keep it alive
    na::j2::compute_flow::Reset();
    g.fence.Reset(); g.queue.Reset(); g.device.Reset();
    g.arbiter = na::motion::gpu::Arbiter{};
    na::observe::SetDrawReplay(0, nullptr);
    g.replay = na::j2::replay_motion::Pass{}; g.replay_ok = false; g.replay_fed_frame = 0;
    g.game_motion = na::j2::game_motion::Feed{}; g.game_motion_ok = false; g.game_motion_logged = false; g.game_motion_used = -2;
    g_late_input_copy=LateInputCopy{};
    g_dbg = DebugPass{};
    g_sharpen = sharpen::Pass{};
    g_sharpen_stretched = {};
    g.output_from_sharp = false;
    g_jshift = JitterShift{}; // released here, not in static destruction after D3D12 has gone
    na::observe::SetSceneCoarseShading(0);
    g_fold.pass.Reset(); g_fold.frame_mode = na::fold::Mode::Off; g_fold.rate_set = 0;
    g_small.jshift.Reset();
    g.arbiter_ok = false;
    g.passes_made = false;
    {
        auto& start = TheDlssStart();
        int running = DlssStart::Running;
        if (!start.state.compare_exchange_strong(running, DlssStart::Abandoned) && running == DlssStart::Finished) {
            start.passes.reset();
            na::dlss::LetGoUnused(start.device); // started, never used
            start.state.store(DlssStart::Idle, std::memory_order_release);
        }
    }
    g.tracker.Reset();
    g.interlopers.Reset();
    g.cam_f0 = g.cam_f1 = 0;
    g.vpj_submitted = {};
    g.vpj_submitted_depth = g.vpj_submitted_frame = 0;
    g.frame = 1;
    g.submitted_frame = 0;
    g.eval_selection_version = 0;
    g.last_scene_inputs = {};
    g.scene_batches_cur = g.scene_batches_target = 0;
    g.batch_hist_n = 0;
    g.inline_mode = false;
    g.router.Reset();
    g.frame_agg.Reset();
    g.route_prev_late = g.route_prev_post_scene = g.route_prev_no_camera = g.route_prev_no_state = 0;
    g.route_gen_applied = 0;
    g.dlss_ready = false;
    g.dlss_tried_frame = ~0ull;
    g.frame_rejects = 0;
    g.frame_reject_text[0] = 0;
    g.frame_handoff = 0;
    g.handoff_reader[0] = 0;
    g.frame_trace[0] = 0;
    g.frame_trace_used = 0;
    g.frame_owned_entries = 0;
    g.prev_owned_entries = 0;
    for (auto& r : g.refused_readers) r = {};
    g.refused_next = 0;
    g.profile.Clear();
    g.entries.Clear();
    g.waiting_scene = {};
    g.native_scene = {};
    g.native_producers.clear();
    g.native_deferred = {};
    g_native_reduced.store(false);g_native_bridge.store(false);g_native_discovery.store(false);
    {
        std::lock_guard<std::mutex> trace_lock(g_trace.m);
        g_trace.ClearLighting();
    }
    g.jitter_writes.Clear();
    g.frame_seq.clear();
    g.frame_seq_complete = true;
    g.scene_color_id = 0;
    g.scene_w = g.scene_h = 0;
    g.class_fired = false;
    g.route_prev_late_class = 0;
    g.insertion_frame = g.insertion_learned = g.submitted_boundary = {};
    g.learned_delivered = false;
    g.delivered_shape_count = 0;
    g.inl = State::InlinePending{};
    g.inl_frame = 0;
    g.inline_sample_locked = false;
    g.inline_camera_submitted = false;
    g.resume_reset = false;
    g.jitter_history = g.small_jitter_history = neural_alias::JitterMode::Unset;
    g.no_camera_last = g.measured_refused = false;
    g.last_reset_frame = 0;
    g.camera_streak = 0;
    depth_evidence_want(false);
    g.w = g.h = 0;
    g.rw = g.rh = g.ow = g.oh = 0;
}

} // namespace na::j2
