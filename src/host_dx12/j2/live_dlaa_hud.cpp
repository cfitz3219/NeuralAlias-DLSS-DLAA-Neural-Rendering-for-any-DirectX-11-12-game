// DLAA for DirectX 12 games: the picture without the interface that Frame Generation needs.
#include "host_dx12/j2/live_dlaa_parts.hpp"
#include "host_dx12/j2/full_hud12.hpp"
#include "host_dx12/j2/late_overlays12.hpp"
#include "host_dx12/j2/gliding12.hpp"

namespace na::j2 {

namespace dlaa12 {
HudSheetGrab g_hud_sheet;
std::atomic<uint64_t> g_hud_sheet_id{0};
std::atomic<bool> g_hud_sheet_taken{false};
std::atomic<bool> g_hud_sheet_search{false}; // a live sheet needs a qualified copy point

// ---- Route B live Frame Generation: the HUD-free picture (see live_dlaa.hpp) ----------------
std::atomic<bool> g_live_fg{false};
std::atomic<int> g_small_hud_wanted{0};

LiveHud g_live_hud;

// hudfree/snapshot-before-interface active: the k-th draw into the shown picture in a recording is the first interface draw (-1 = off).
std::atomic<int64_t> g_live_snapshot_k{-1};
std::atomic<uint64_t> g_live_pass{0};
} // namespace dlaa12

namespace {
std::atomic<uint32_t> g_hud_sheet_skip{0};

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

// The place for the picture drawn into this image: its own when it has one, else the first that is free. A picture that was
// never shown gives its place up after a few Presents. The caller holds g_live_hud.m.
LiveHud::Kept& live_hud_place(uint64_t shown_id)
{
    LiveHud::Kept *free_place = nullptr, *oldest = &g_live_hud.kept[0];
    for (auto& k : g_live_hud.kept) {
        if (k.shown == shown_id) return k;
        if (k.shown && g_live_hud.presents - k.at > na::picture::Clock::kMostAhead + 1) k.Free();
        if (!k.shown && !free_place) free_place = &k;
        if (k.at < oldest->at) oldest = &k;
    }
    return free_place ? *free_place : *oldest;
}
void live_hud_kept(LiveHud::Kept& k, uint64_t shown_id, uint64_t list_id, uint64_t recording)
{
    k.shown = shown_id; k.list = list_id; k.recording = recording;
    k.submitted = false;
    k.at = g_live_hud.presents;
}
// The Present of this image is over: its picture's place is free again.
void live_hud_over(uint64_t shown_id)
{
    if (!shown_id) return;
    for (auto& k : g_live_hud.kept) if (k.shown == shown_id && k.at < g_live_hud.presents) k.Free();
}

// hudfree/snapshot-before-interface: just before the first interface draw on the shown picture (its bound render target, so in
// RENDER_TARGET state there), copy it into our HUD-free picture. Everything happens in the game's own
// recording, in order; the game's render target binding is not touched.
// A compute step instead (hudfree/before-compute-interface): `from_id` is the picture that holds the scene, in `state`.
void live_hud_snapshot(ID3D12GraphicsCommandList* l, uint64_t shown_id, uint64_t from_id = 0, D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET) noexcept // caller holds g_live_hud.m
{
    try {
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        if (list_id && list_id == g_live_hud.tried_list && recording == g_live_hud.tried_recording) return; // one attempt per recording
        g_live_hud.tried_list = list_id;
        g_live_hud.tried_recording = recording;
        ++g_live_hud.attempts_at_present;
        if (!g_live_hud.door.MayRun(GetTickCount64())) { live_hud_skip("the HUD-free picture's textures could not be made on the graphics card"); return; }
        ComPtr<ID3D12Resource> shown;
        shown.Attach(na::observe::AcquireResource(static_cast<na_object_id>(shown_id)));
        if (!shown) { live_hud_skip("the shown picture has gone"); return; }
        ComPtr<ID3D12Resource> from = shown;
        if (from_id) {
            from.Reset();
            from.Attach(na::observe::AcquireResource(static_cast<na_object_id>(from_id)));
            if (!from) { live_hud_skip("the picture under the interface has gone"); return; }
        }
        auto bd = shown->GetDesc();
        if (bd.SampleDesc.Count != 1) { live_hud_skip("the shown picture is multisampled"); return; }
        if (g_live_hud.carrier && g_live_hud.frame_format != DXGI_FORMAT_UNKNOWN) bd.Format = g_live_hud.frame_format; // the game copies one to the other: one family
        const auto sd = from->GetDesc();
        if (sd.Width != bd.Width || sd.Height != bd.Height || sd.SampleDesc.Count != 1) { live_hud_skip("the picture under the interface changed since it was learned"); return; }
        ComPtr<ID3D12Device> dev;
        if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) { live_hud_skip("no device"); return; }
        LiveHud::Kept& kept = live_hud_place(shown_id);
        if (kept.target) {
            const auto c = kept.target->GetDesc();
            if (c.Width != bd.Width || c.Height != bd.Height || c.Format != bd.Format) {
                g_live_hud.retired.push_back({kept.target, g_live_hud.presents + 16}); kept.target.Reset();
                kept.rtv_format = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!kept.target) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = bd; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; td.MipLevels = 1; td.Alignment = 0;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&kept.target)))) {
                g_live_hud.door.Fail(GetTickCount64()); live_hud_skip("the HUD-free picture could not be made"); return;
            }
            kept.target->SetName(L"NeuralAlias HUD-free picture");
        }
        const UINT part = sd.MipLevels == 1 && sd.DepthOrArraySize == 1 ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : 0;
        constexpr auto RT = D3D12_RESOURCE_STATE_RENDER_TARGET, CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST;
        ID3D12Resource* target = kept.target.Get();
        na::gputime::Begin(l, 2);
        D3D12_RESOURCE_BARRIER b[2] = {live_barrier(target, RT, CD), live_barrier(from.Get(), state, CS, part)};
        l->ResourceBarrier(state == CS ? 1 : 2, b);
        live_copy0(l, target, from.Get());
        D3D12_RESOURCE_BARRIER a[2] = {live_barrier(target, CD, RT), live_barrier(from.Get(), CS, state, part)};
        l->ResourceBarrier(state == CS ? 1 : 2, a);
        na::gputime::End(l, 2);
        ++g_live_hud.redraws;
        ++g_live_hud.snapshots;
        live_hud_kept(kept, shown_id, list_id, recording);
        if (!g_live_hud.carrier && !from_id) full_hud12::Begin(l, target, RT, true);
        if (!g_live_hud.first_ok_logged) {
            g_live_hud.first_ok_logged = true;
            na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free picture copied just before the first interface draw (hudfree/snapshot-before-interface)");
        }
    } catch (...) {}
}

// Present-time bookkeeping while the sheet is in use: the pictures the game presents, frames with
// no final draw or no sheet copy (menus, loading, cutscenes, a changed frame shape), relearning.
// Returns true when the learned shape no longer matches and must be learned again.
bool live_hud_present(uint64_t shown, uint64_t sheet_copies)
{
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    ++g_live_hud.presents;
    for (size_t i = 0; i < g_live_hud.retired.size();)
        if (g_live_hud.retired[i].second <= g_live_hud.presents) g_live_hud.retired.erase(g_live_hud.retired.begin() + static_cast<std::ptrdiff_t>(i)); else ++i;
    if (shown && shown != g_live_hud.shown[0] && shown != g_live_hud.shown[1] && shown != g_live_hud.shown[2]) { g_live_hud.shown[2] = g_live_hud.shown[1]; g_live_hud.shown[1] = g_live_hud.shown[0]; g_live_hud.shown[0] = shown; }
    g_live_hud.retry.Observe(na::present::HudGameplayRequested(), g_live_hud.learn_after);
    if (!g_live_hud.learned) return false;
    if (g_live_hud.cover_drop) { // judged on the picture: not an interface. Real frames only; looked for again later.
        g_live_hud.cover_drop = false;
        na::present::NoteHudRelearn();
        g_live_hud.frames_without_copy = g_live_hud.frames_without_final = 0;
        g_live_hud.learned = 0;
        g_live_hud.variant = 0;
        g_live_hud.door.Open();
        const bool covered = g_live_hud.split.ScreenCovered() || g_live_hud.cover.last_share > .9f; // an effect over the whole screen: no verdict on the interface, asked again soon
        g_live_hud.cover_barred_until.Set(g_live_hud.presents, covered ? 120 : 1800, GetTickCount64());
        g_live_hud.learn_after.Set(g_live_hud.presents, covered ? 120 : 600, GetTickCount64());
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
    const unsigned without = (std::max)(g_live_hud.frames_without_copy, g_live_hud.frames_without_final);
    const bool remade = g_live_hud.remade.Missed(copied && final_seen);
    const unsigned missing = remade ? without : g_live_hud.retry.playing ? 12u : 120u;
    if (g_live_hud.frames_without_copy >= missing || g_live_hud.frames_without_final >= missing) {
        const bool no_copy = g_live_hud.frames_without_copy >= missing;
        na::referee_ledger::EndHudSearch(g_live_hud.split, true);
        ++g_live_hud.relearns;
        na::present::NoteHudRelearn(); // the still-area steadying drops its frame pair
        na::eventlog::Emit("fg_hud", "relearning the HUD sheet (%llu): %s for %u frames in a row", static_cast<unsigned long long>(g_live_hud.relearns),
                           no_copy ? "nothing was drawn on the learned sheet" : "no final draw into the shown picture was seen", missing);
        g_live_hud.frames_without_copy = g_live_hud.frames_without_final = 0;
        g_live_hud.learned = 0;
        live_direct_off();
        g_live_hud.door.Open();
        g_live_hud.learn_after.Clear(g_live_hud.presents); // at once
        snprintf(g_live_hud.verdict, sizeof g_live_hud.verdict, "The HUD sheet is being learned again (the frame's shape changed).");
        return true;
    }
    return false;
}
} // namespace

namespace dlaa12 {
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
                full_hud12::Dropped(l);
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
        full_hud12::Begin(l,g_hud_sheet.copy.Get(),D3D12_RESOURCE_STATE_COPY_DEST,false);
        g_hud_sheet.has=true;++g_hud_sheet.grabs;g_hud_sheet.list_id=list_id;g_hud_sheet.recording=recording;
        g_hud_sheet_taken.store(true,std::memory_order_release);
    }catch(...){}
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
        if (!g_live_hud.door.MayRun(GetTickCount64())) { live_hud_skip("the HUD-free picture's textures could not be made on the graphics card"); return; }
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
        if (g_live_hud.carrier && bd.Format != g_live_hud.frame_format) { live_hud_skip("the picture the game copies to the screen is stored in another format"); return; }
        const DXGI_FORMAT view = di.rtv_format ? static_cast<DXGI_FORMAT>(di.rtv_format) : bd.Format;
        const auto pd = g_hud_sheet.copy->GetDesc();
        if (pd.Width != sd.Width || pd.Height != sd.Height || pd.Format != sd.Format) { live_hud_skip("the HUD sheet changed size or format since it was learned"); return; }
        // A size or format change (resize, mode switch) replaces our textures; the old ones may still
        // be read by lists in flight, so they live on for a while.
        if (g_live_hud.save) {
            const auto c = g_live_hud.save->GetDesc();
            if (c.Width != sd.Width || c.Height != sd.Height || c.Format != sd.Format) { g_live_hud.retired.push_back({g_live_hud.save, g_live_hud.presents + 16}); g_live_hud.save.Reset(); }
        }
        LiveHud::Kept& kept = live_hud_place(shown_id);
        if (kept.target) {
            const auto c = kept.target->GetDesc();
            if (c.Width != bd.Width || c.Height != bd.Height || c.Format != bd.Format) {
                g_live_hud.retired.push_back({kept.target, g_live_hud.presents + 16}); kept.target.Reset();
                kept.rtv_format = DXGI_FORMAT_UNKNOWN;
            }
        }
        if (!g_live_hud.save || !kept.target || !kept.rtv || kept.rtv_format != view) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (!g_live_hud.save) {
                D3D12_RESOURCE_DESC cd = sd; cd.Flags = D3D12_RESOURCE_FLAG_NONE; cd.MipLevels = 1; cd.Alignment = 0;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_live_hud.save)))) {
                    g_live_hud.door.Fail(GetTickCount64()); live_hud_skip("the HUD sheet's spare copy could not be made"); return;
                }
            }
            if (!kept.target) {
                D3D12_RESOURCE_DESC td = bd; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; td.MipLevels = 1; td.Alignment = 0;
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&kept.target)))) {
                    g_live_hud.door.Fail(GetTickCount64()); live_hud_skip("the HUD-free picture could not be made"); return;
                }
                kept.target->SetName(L"NeuralAlias HUD-free picture");
            }
            if (!kept.rtv) {
                D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
                if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&kept.rtv)))) { g_live_hud.door.Fail(GetTickCount64()); live_hud_skip("no render-target view"); return; }
            }
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = view;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            dev->CreateRenderTargetView(kept.target.Get(), &rv, kept.rtv->GetCPUDescriptorHandleForHeapStart());
            kept.rtv_format = view;
        }
        const auto S = static_cast<D3D12_RESOURCE_STATES>(resolved.state);
        constexpr auto CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12Resource* pre = g_hud_sheet.copy.Get();
        ID3D12Resource* save = g_live_hud.save.Get();
        ID3D12Resource* target = kept.target.Get();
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
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = kept.rtv->GetCPUDescriptorHandleForHeapStart();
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
        live_hud_kept(kept, shown_id, list_id, recording);
        if (!full_hud12::Finish(l, call, sheet_id, bd.Format)) g_live_hud.restore_failed = true;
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

// The compute step that lays the interface on is about to be recorded (hudfree/before-compute-interface).
void live_hud_before_pass(ID3D12GraphicsCommandList* l) noexcept
{
    try {
        std::lock_guard<std::mutex> lock(g_live_hud.m);
        if (!g_live_hud.learned || g_live_hud.variant != static_cast<uint32_t>(na::fglive::HudVariant::BeforePass) || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        const uint64_t list_id = uint64_t(na::observe::IdOf(l)), recording = na::observe::ListRecording(l);
        LiveHud::Count* c = nullptr;
        for (auto& e : g_live_hud.counts) if (e.list == list_id) { c = &e; break; }
        if (!c) { c = &g_live_hud.counts[list_id % 16]; *c = {list_id, recording, 0}; }
        if (c->recording != recording) { c->recording = recording; c->draws = 0; }
        if (c->draws++ != g_live_hud.pass.ordinal || g_live_hud.split.skip >= g_live_hud.pass.count) return;
        const uint64_t from = g_live_hud.pass.sources[g_live_hud.split.skip];
        if (!from) { live_hud_snapshot(l, g_live_hud.carrier, g_live_hud.carrier, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); return; } // written by this step: so it is in that state
        uint32_t state = 0;
        if (na::observe::ListStateSub(l, static_cast<na_object_id>(from), 0, &state) != na::observe::StateLookup::Known) {
            live_hud_skip("the state of the picture under the interface is not known at the compute step");
            ++g_live_hud.attempts_at_present;
            return;
        }
        live_hud_snapshot(l, g_live_hud.carrier, from, static_cast<D3D12_RESOURCE_STATES>(state));
    } catch (...) {}
}

// The k-th draw into a shown picture in this recording (counted per list and recording).
void live_hud_count_draw(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call, uint64_t rt, int64_t k) noexcept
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
        if (c->draws >= uint32_t(k)) full_hud12::Draw(l, call); // this one and every later one of the recording
        ++c->draws;
    } catch (...) {}
}

// From J2's ExecuteCommandLists: the HUD-free picture becomes usable once the recording that drew
// it is submitted (queue order is certain there).
void live_hud_submitted(UINT count, ID3D12CommandList* const* lists)
{
    if (!g_live_fg.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    for (auto& k : g_live_hud.kept) {
        if (!k.shown || k.submitted || !k.list) continue;
        for (UINT i = 0; i < count; ++i) {
            if (!lists[i] || uint64_t(na::observe::IdOf(lists[i])) != k.list) continue;
            if (na::observe::ListRecording(lists[i]) != k.recording) continue;
            k.submitted = true;
            ++g_live_hud.submitted;
            full_hud12::Submitted(k.list, k.recording);
            if (!g_live_hud.first_submit_logged) { g_live_hud.first_submit_logged = true; na::eventlog::Emit("fg_hud", "FIRST SUCCESS HUD-free picture submitted"); }
            break;
        }
    }
}

// One present's bookkeeping of the HUD-free picture: shown pictures, frames without HUD or final draw, relearning, and textures
// whose lists have long finished. Called at every present, with or without the screen discovery. True while a learned variant stays in use.
bool live_hud_frame(ID3D12Resource* frame)
{
    full_hud12::Present();
    {
        std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
        live_hud_over(g_live_hud.presenting); // a Present that nobody closed (LiveHudFreeOver)
        g_live_hud.presenting=!frame?0:g_live_hud.carrier?g_live_hud.carrier:uint64_t(na::observe::IdOf(frame)); // the picture's name (LiveHud::Kept)
        for(size_t i=1;i<std::size(g_live_hud.kept);++i){ // the game no longer works ahead: the extra pictures go
            auto& k=g_live_hud.kept[i];
            if(!k.target||k.shown||g_live_hud.presents-k.at<=600)continue;
            g_live_hud.retired.push_back({k.target,g_live_hud.presents+16});k=LiveHud::Kept{};
        }
    }
    {   // VARIANT: overlays/drawn-after-dlss (late_overlays12.hpp)
        const auto& set = na::settings::Get();
        const char* const off = g_render_small.load(std::memory_order_relaxed) || ProjectionWindow() || g_native_reduced.load(std::memory_order_relaxed) ?
            "the smaller window draws the scene smaller than the picture" : na::fg::WantsInputs() ? "Frame Generation is on" : na::nr::WantsInputs() ? "Neural Rendering is on" :
            !vpj_mode() ? "the camera itself is shifted, and the pieces with it" : nullptr;
        late_overlays12::Configure(set.j2_late_overlays.load(std::memory_order_relaxed) != 0, off, set.j2_late_overlay_pictures.load(std::memory_order_relaxed));
        late_overlays12::EndFrame();
        gliding12::Configure(set.j2_gliding_places.load(std::memory_order_relaxed) != 0);
        gliding12::EndFrame();
    }
    bool live_keep=frame&&live_fg_on()&&live_variant_active();
    {
        std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
        if(!live_keep)g_live_hud.remade.Unwatched();
        if(frame){const auto fd=frame->GetDesc();g_live_hud.remade.Size(static_cast<uint32_t>(fd.Width),fd.Height,GetTickCount64());}
    }
    if(live_keep){ // live Frame Generation: shown pictures, frames without HUD or final draw, relearning
        uint64_t copies=0;
        if(live_direct_on()){std::lock_guard<std::mutex> hud_lock(g_live_hud.m);copies=g_live_hud.snapshots;}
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
    bool allow_sheet;
    { std::lock_guard<std::mutex> hud_lock(g_live_hud.m); allow_sheet = g_live_hud.cover_barred_until.Over(g_live_hud.presents, GetTickCount64()); }
    auto found=na::fglive::FindInterface(g_trace.frame,shown,shown_size.ow,shown_size.oh,allow_sheet);
    na::fglive::Sheet& learned=found.sheet;na::fglive::Snapshot& snap=found.snap;
    const auto variant=found.variant;
    const uint64_t frame_id=shown;
    shown=found.target; // where the interface is drawn: the shown picture, or the one the game copies to it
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
    const bool pass=!live_found&&!snapshot&&variant==na::fglive::HudVariant::BeforePass;
    DXGI_FORMAT frame_format=DXGI_FORMAT_UNKNOWN;
    if(ComPtr<ID3D12Resource> r;frame_id){r.Attach(na::observe::AcquireResource(static_cast<na_object_id>(frame_id)));if(r)frame_format=r->GetDesc().Format;}
    std::lock_guard<std::mutex> hud_lock(g_live_hud.m);
    g_live_hud.carrier=(live_found||snapshot||pass)&&(shown!=frame_id||pass)?shown:0;
    g_live_hud.frame_format=frame_format;
    g_live_hud.unsure=snapshot?snap.run<4:pass||found.unsure;
    g_live_hud.judging=g_live_hud.unsure;g_live_hud.searched=false;
    if(shown!=frame_id)na::eventlog::Emit("fg_hud","the game finishes its picture elsewhere and copies it to the screen: the interface is looked for there (hudfree/carried-by-a-copy)");
    if(snapshot||pass){ // where the copy belongs is searched as in a sheet when it is not sure
        g_live_hud.snap_base=snapshot?snap.draws_before:0;
        na::referee_ledger::EndHudSearch(g_live_hud.split,true);
        g_live_hud.split.Start(snapshot?(std::max)(1u,snap.run_here):found.pass.count,0,na::fglive::CoverLimit(.25f,na::referee::belief::InterfaceShare())); g_live_hud.blur.Reset();
        g_live_hud.researches=0;g_live_hud.cover.Reset();g_live_hud.watch.Reset();
        g_live_hud.pass=found.pass;
    }
    ++g_live_hud.learn_attempts;
    if(!live_found&&!snapshot&&!pass&&(g_live_hud.learn_attempts<=3||g_live_hud.learn_attempts%10==0)){ // the shape that fitted no variant, in full (as native11/hud_free.cpp)
        char shape[300];
        na::fglive::ShapeSheet(g_trace.frame,learned,shown,shape,sizeof shape);
        char* order=std::strstr(shape," order{"); // two lines: the event log cuts long ones
        if(order)*order++=0;
        na::eventlog::Emit("hud_shape","attempt=%llu sheet_verdict=%d snapshot_verdict=%d %s",(unsigned long long)g_live_hud.learn_attempts,int(learned.verdict),int(snap.verdict),shape);
        if(order)na::eventlog::Emit("hud_shape","attempt=%llu %s",(unsigned long long)g_live_hud.learn_attempts,order);
        na::fglive::ShapeTail(g_trace.frame,shown,learned.sheet,9,shape,sizeof shape);
        na::eventlog::Emit("hud_shape","attempt=%llu shown=%ux%u last_writes: %s",(unsigned long long)g_live_hud.learn_attempts,shown_size.ow,shown_size.oh,shape);
    }
    g_live_hud.variant=static_cast<uint32_t>(live_found?(late?na::fglive::HudVariant::SheetAfterScene:na::fglive::HudVariant::SheetRedraw):snapshot?na::fglive::HudVariant::Snapshot:pass?na::fglive::HudVariant::BeforePass:na::fglive::HudVariant::None);
    g_live_snapshot_k.store(snapshot?int64_t(snap.draws_before):-1,std::memory_order_release);
    g_live_pass.store(pass?found.pass.pso:0,std::memory_order_release);
    if(pass){
        for(auto& c:g_live_hud.counts)c={};
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        g_live_hud.learned=1u;g_live_hud.sheet=0;g_live_hud.run=0;
        g_live_hud.shown[0]=frame_id;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"the interface is laid on by a compute step: the picture under it is copied just before (%u places to look)",found.pass.count);
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(na::fglive::HudVariant::BeforePass));
        na::eventlog::Emit("fg_hud","learn attempt %llu: variant hudfree/before-compute-interface, pipeline=%llu ordinal=%u places=%u first=#%llu",(unsigned long long)g_live_hud.learn_attempts,
            (unsigned long long)found.pass.pso,found.pass.ordinal,found.pass.count,(unsigned long long)found.pass.sources[0]);
    }else if(snapshot){
        for(auto& c:g_live_hud.counts)c={};
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        g_live_hud.learned=1u;g_live_hud.sheet=0;g_live_hud.run=snap.run;
        g_live_hud.shown[0]=frame_id;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.verdict,sizeof g_live_hud.verdict,"%s (sheet: %s)",na::fglive::SnapshotWhy(snap.verdict),
                 same_list_why?same_list_why:na::fglive::SheetWhy(learned.verdict));
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(na::fglive::HudVariant::Snapshot));
        na::eventlog::Emit("fg_hud","learn attempt %llu: variant hudfree/snapshot-before-interface%s, run=%u first_interface_op=%zu copy at draw %u into the shown picture of its recording; why not T2: %s",
            (unsigned long long)g_live_hud.learn_attempts,g_live_hud.unsure?" (few draws: judged on the picture first)":"",snap.run,snap.first_hud_op,snap.draws_before,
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
        g_live_hud.shown[0]=frame_id;g_live_hud.shown[1]=g_live_hud.shown[2]=0;
        snprintf(g_live_hud.method,sizeof g_live_hud.method,"%s",na::fglive::HudVariantName(late?na::fglive::HudVariant::SheetAfterScene:na::fglive::HudVariant::SheetRedraw));
        g_live_hud.retry.Reset(); na::present::NoteHudRelearn();
        const auto* const before=g_live_hud.known.Find(learned.run);
        na::referee_ledger::EndHudSearch(g_live_hud.split, true);
        g_live_hud.split.Start(learned.run,before?before->skip:0,na::fglive::CoverLimit(.25f,na::referee::belief::InterfaceShare()),before&&before->proven,before!=nullptr); g_live_hud.blur.Reset();
        g_live_hud.researches=0;
        g_live_hud.cover.Reset();
        if(before&&before->run==learned.run&&g_live_hud.split.SettleAtProven()){
            g_live_hud.cover.StartAgain();
            na::eventlog::Emit("hud_split","api=dx12 the same frame is back: the proven copy point is used at once (%u draws into the run of %u)",g_live_hud.split.skip,g_live_hud.split.run);
        }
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
} // namespace dlaa12

void SetLiveFrameGeneration(bool on) { g_live_fg.store(on, std::memory_order_release); }

uint32_t LiveHudJudgeCover(uint64_t interface_px, uint64_t total_px, uint32_t frames)
{
    using na::fglive::SplitSearch;
    using na::fglive::kCoverShow; using na::fglive::kCoverDropped; using na::fglive::kCoverHold; using na::fglive::kCoverLeak;
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    const bool world_remade = na::present::TakeHudWorldRemade(); // taken on every measurement, used where a point is settled
    // How much of the screen the Referee sees staying as it was while the picture under it changes: a game with
    // big panels may have that much separated as interface (core/live_frame_gen.hpp CoverLimit).
    const float screen_static = na::referee::belief::InterfaceShare();
    if (!g_live_hud.learned) return kCoverShow;
    const bool sheet = na::fglive::UsesSheet(static_cast<na::fglive::HudVariant>(g_live_hud.variant));
    const bool sure_direct = !sheet && !g_live_hud.unsure;
    // The copy point the search is at, handed to the recording threads.
    const auto place = [&] {
        if (sheet) g_hud_sheet_skip.store(g_live_hud.split.skip, std::memory_order_release);
        else if (g_live_snapshot_k.load(std::memory_order_relaxed) >= 0) g_live_snapshot_k.store(int64_t(g_live_hud.snap_base) + g_live_hud.split.skip, std::memory_order_release);
    };
    if (!sheet && !g_live_hud.judging) {
        // An interface of four draws or more on the shown picture is taken at its first draw. When that goes on separating
        // most of the screen (a full-screen layer drawn before the interface), the copy point is searched once; with
        // nothing better, it stays.
        auto& watch = g_live_hud.watch;
        watch.limit = na::fglive::CoverLimit(.5f, screen_static);
        if (!world_remade) {
            if (watch.Feed(interface_px, total_px, frames)) {}
            else if (total_px && frames && g_live_hud.blur.Back(g_live_hud.split.skip, watch.last_share)) {
                g_live_hud.split.skip = g_live_hud.blur.play;
                watch.Reset();
                na::present::NoteHudRelearn();
                place();
                na::eventlog::Emit("hud_split", "api=dx12 the layer over the world has gone: back to the copy point of play (%u draws into the run)", g_live_hud.split.skip);
                return kCoverHold;
            } else return kCoverShow;
        }
        if (world_remade) {
            if (const uint32_t again = g_live_hud.blur.Again(g_live_hud.split.skip); again < g_live_hud.split.run) { // the pause's point, used again at once
                g_live_hud.blur.Searching(g_live_hud.split.skip);
                g_live_hud.split.skip = again;
                g_live_hud.blur.Settled(again);
                watch.Reset();
                na::present::NoteHudRelearn();
                place();
                na::eventlog::Emit("hud_split", "api=dx12 a layer over the world again: the copy point of the last pause is used at once (%u draws into the run)", again);
                return kCoverHold;
            }
        }
        const bool search = (world_remade || !g_live_hud.searched) && g_live_hud.split.HasOtherCopy() && na::referee_ledger::BeginHudSearch(g_live_hud.split, true);
        if (search || watch.dropped % 20 == 1)
            na::eventlog::Emit("hud_cover", "variant=\"%s\" separated_pct=%.0f limit_pct=%.0f screen_static_pct=%.0f frames_in_a_row=%u times=%llu acted=%d "
                               "why=\"what is separated as interface covers more of the screen than the screen explains; %s\"",
                               g_live_hud.method, double(watch.last_share) * 100.0, double(watch.limit) * 100.0, double(screen_static) * 100.0, watch.need,
                               static_cast<unsigned long long>(watch.dropped), search ? 1 : 0, search ? "another copy point is looked for" : "no other copy point is left to try");
        if (!search) return kCoverShow;
        g_live_hud.searched = g_live_hud.judging = true;
        if (world_remade) g_live_hud.blur.Searching(g_live_hud.split.skip);
        g_live_hud.split.state = SplitSearch::State::Settled;
        g_live_hud.split.RestartAfterLeak(watch.limit, false, world_remade);
        g_live_hud.split.holds_permit = true;
        g_live_hud.cover.Reset();
        na::present::NoteHudRelearn();
        place();
        return kCoverHold;
    }
    if (g_live_hud.cover_drop) return kCoverDropped;
    g_live_hud.cover.limit = na::fglive::CoverLimit(sure_direct ? .5f : .25f, screen_static);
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
        place();
        if (sure_direct && step != SplitSearch::Step::Hold) { // the one search is over: a better point is kept, else the first draw again
            if (step == SplitSearch::Step::Fail) { split.skip = 0; split.state = SplitSearch::State::Settled; place(); }
            g_live_hud.blur.Settled(split.skip);
            na::eventlog::Emit("hud_split", "api=dx12 the copy point on the shown picture stays %u draws into the run of %u", split.skip, split.run);
            g_live_hud.judging = false;
            g_live_hud.watch.Reset();
            na::present::NoteHudRelearn();
            return kCoverHold;
        }
        if (decided)
            na::eventlog::Emit("hud_split", "trial %u: copy taken %u draws into the run of %u, separated as interface %.1f%% of the screen (limit %.0f%%) -> %s %u",
                               split.trials, tried, split.run, double(split.last_share) * 100.0, double(split.limit) * 100.0,
                               step == SplitSearch::Step::Show ? "settled at" : step == SplitSearch::Step::Fail ? "no split fits, run of" : "next try", split.skip);
        if (step == SplitSearch::Step::Fail && split.ReturnToProven()) {
            g_live_hud.cover.KeepWatching(split.skip == split.proven);
            na::present::NoteHudRelearn();
            place();
            na::eventlog::Emit("hud_split", "api=dx12 no other copy point does better: back to the proven one (%u draws into the run) until the effect over the screen has passed", split.skip);
            return kCoverLeak;
        }
        if (step == SplitSearch::Step::Fail) {
            ++g_live_hud.cover.dropped;
            g_live_hud.cover.last_share = split.last_share;
            g_live_hud.cover_drop = true;
            na::eventlog::Emit("fg_hud", "%s dropped by the picture: no copy point inside the run of %u draws leaves an interface over less than %.0f%% of the screen",
                               g_live_hud.method, split.run, double(split.limit) * 100.0);
            return kCoverDropped;
        }
        if (step == SplitSearch::Step::Show) {
            g_live_hud.blur.Settled(split.skip);
            if (sheet && !g_live_hud.blur.active) g_live_hud.known.Note(split.run, split.skip, false); // a pause's point is not remembered as play's
            g_live_hud.cover.Reset();
        }
        return kCoverHold; // also on the frame it settles: that frame's picture was taken at the last trial's point
    }
    if (!g_live_hud.cover.RecheckSplit(interface_px, total_px, frames, world_remade)) {
        // Limit consecutive failures, not the number of HUD changes in a session.
        if (g_live_hud.cover.clean_run >= 24) { g_live_hud.researches = 0; if (sheet && !g_live_hud.blur.active) g_live_hud.known.Note(split.run, split.skip, true); }
        if (total_px && frames && !g_live_hud.cover.clean_needed && g_live_hud.blur.Back(split.skip, g_live_hud.cover.last_share)) {
            split.skip = g_live_hud.blur.play;
            g_live_hud.cover.Reset();
            if (sheet) g_live_hud.known.Note(split.run, split.skip, true);
            na::present::NoteHudRelearn();
            place();
            na::eventlog::Emit("hud_split", "api=dx12 the layer over the world has gone: back to the copy point of play (%u draws into the run)", split.skip);
            return kCoverHold;
        }
        return g_live_hud.cover.clean_needed ? kCoverLeak : kCoverShow;
    }
    if (world_remade) {
        if (const uint32_t again = g_live_hud.blur.Again(split.skip); again < split.run) { // the pause's point, used again at once
            g_live_hud.blur.Searching(split.skip);
            split.skip = again;
            g_live_hud.blur.Settled(again);
            g_live_hud.cover.Reset();
            na::present::NoteHudRelearn();
            place();
            na::eventlog::Emit("hud_split", "api=dx12 a layer over the world again: the copy point of the last pause is used at once (%u draws into the run)", again);
            return kCoverHold;
        }
    }
    if (split.HasOtherCopy() && g_live_hud.researches < 2) {
        if (!na::referee_ledger::BeginHudSearch(split, true)) return kCoverHold;
        ++g_live_hud.researches;
        if (world_remade) g_live_hud.blur.Searching(split.skip);
        na::eventlog::Emit("hud_split", "the settled copy point (%u draws into the run) now separates %.0f%% of the screen: searching again (%u)",
                           split.skip, double(g_live_hud.cover.last_share) * 100.0, g_live_hud.researches);
        split.RestartAfterLeak(na::fglive::CoverLimit(.25f, screen_static), g_live_hud.cover.proven, world_remade);
        na::present::NoteHudRelearn();
        split.holds_permit = true;
        place();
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
    if (g_live_hud.presenting)
        for (auto& k : g_live_hud.kept)
            if (k.shown == g_live_hud.presenting && k.submitted && k.target) {
                k.submitted = false; k.list = 0; // asked for once
                return k.target.Get();
            }
    if (!g_live_hud.learned) strncpy_s(t_why, g_live_hud.verdict, _TRUNCATE);
    else strncpy_s(t_why, g_live_hud.why, _TRUNCATE);
    if (why) *why = t_why;
    return nullptr;
}

void LiveHudFreeOver()
{
    std::lock_guard<std::mutex> lock(g_live_hud.m);
    live_hud_over(g_live_hud.presenting);
    g_live_hud.presenting = 0;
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

} // namespace na::j2
