// DLAA for DirectX 12 games: taking the place of a game's own temporal anti-aliasing.
#include "host_dx12/j2/live_dlaa_parts.hpp"

namespace na::j2 {

namespace dlaa12 {
// DLAA working with a game's own TAA (taa12_*, below), decided at each present for the next frame, for the threads that
// record the game's lists and for our own sample.
std::atomic<uint8_t> g_taa12_way{0};        // na::taa::Way

TaaObserver12& g_taa12 = *new TaaObserver12;

TaaCommit12 g_taa12_commit;
} // namespace dlaa12

namespace {
                                            // each thread keeps, t_taa12_*, cost every draw a look-up of their own)
std::atomic<bool> g_taa12_compute{false};   // it is a dispatch

std::atomic<uint32_t> g_taa12_vertices{0};  // of each of its draws (0: any number), told before any look-up at a draw
std::atomic<uint64_t> g_taa12_replaced_frame{0}, g_taa12_covered_frame{0}; // the last frame whose pass was left out, or covered, for DLAA's picture
std::atomic<uint64_t> g_taa12_hook_refused{0};
std::atomic<const char*> g_taa12_hook_why{""};

// The game's own temporal anti-aliasing (core/temporal_aa.hpp, the same core as DX11's). Windows of consecutive traced
// frames feed the temporal-pass search; the scene list's constant blocks give the game's sample shift, in a camera
// matrix or as plain numbers; small boxes of the pictures tell what the pass holds. Its lock is a leaf: taken under g.m
// or g_trace.m, never the other way round.
constexpr uint64_t kTaaViewportPlace = 1; // the game's scene viewport, given to the number search as if it were a buffer

// For the threads that record the game's lists (its own leaf lock, taken only when the pass's own pipeline comes).
std::mutex g_taa12_route_m;

struct TaaRoute12 {
    na::taa::RouteOne route;
    na::taa::Way way = na::taa::Way::None;
    bool under_at_pass = false; // Under: the ordinary hand-over never comes in this game, the pass itself is the last moment
    uint64_t parts_frame = 0;
    uint32_t parts = 0;         // operations of the pass recorded on that frame
    uint64_t scene_frame = 0;   // the last frame the pass was recorded reading its picture
} g_taa12_route;

// g_taa12.m held: the route from what is known now, at a window's end (`now`: the observer's present count), or when a
// comparison of pictures or the search for the game's shift was settled in between.
void taa12_choose(uint64_t now, bool window_ended)
{
    auto& t = g_taa12;
    const bool shifting = t.shift.Proven();
    const uint64_t state = shifting ? 2 : t.shift.numbers.Still() ? 1 : 0;
    if (!window_ended && !t.book_changed && state == t.shift_state) return;
    t.book_changed = false;
    t.shift_state = state;
    const auto shift = t.shift.GetReport();
    const na::taa::RouteOne before = t.route;
    if (window_ended) t.book.Refresh(now, t.book.For(before.picture_key).kind == na::taa::PictureAnswer::Kind::Same);
    t.route = na::taa::RouteOneOf(t.passes, shift, t.book);
    t.pass_known = t.route.shader || t.passes.Best(false) || (t.pass_known && !window_ended);
    const auto v = na::taa::Judge(t.passes, shift, t.route);
    if (window_ended) {
        t.schedule.Verdict(v.key);
        na::taa::WatchAfterWindow(t.schedule, before, t.route, now);
        t.ledger.NewWindow(); // a fresh window: a way that missed its pass may try again
    }
    if (v.key == t.said_key && !(window_ended && t.said < 2)) return;
    t.said_key = v.key;
    ++t.said;
    char line[1600];
    if (na::taa::Describe(line, sizeof line, "dx12", now, v, t.passes, shift, t.book) > 0)
        na::eventlog::Emit("taa_observe", "%s camera_reads=%llu camera_cost_us{avg=%llu max=%llu} numbers{windows=%u found=%d fit=%.3f unit=%s unrest=%.3f}", line,
                           static_cast<unsigned long long>(t.camera_reads),
                           static_cast<unsigned long long>(t.camera_timed ? t.camera_us / t.camera_timed : 0),
                           static_cast<unsigned long long>(t.camera_us_max), t.shift.numbers.windows(), int(t.shift.numbers.Proven()),
                           t.shift.numbers.fit(), t.shift.numbers.unit(), t.shift.numbers.unrest());
}

void taa12_writes(const na::observe::NativeOperation& op, std::vector<TaaWrite12>& out)
{
    out.clear();
    uint32_t buffers = op.root_uavs;
    const auto picture = [&](const na::observe::OperationDescriptor& d, uint32_t view_format, bool whole, uint32_t descriptor) {
        const auto desc = d.resource->GetDesc();
        TaaWrite12 w;
        w.id = d.view.resource;
        w.w = uint32_t(desc.Width);
        w.h = desc.Height;
        w.format = view_format ? view_format : uint32_t(desc.Format);
        w.descriptor = descriptor;
        w.plain = whole && desc.SampleDesc.Count == 1;
        w.resource = d.resource;
        out.push_back(std::move(w));
    };
    for (uint32_t i = 0; i < op.descriptors.size(); ++i) {
        const auto& d = op.descriptors[i];
        if (!d.used || !d.resource || d.view.kind != NA_DESC_UAV) continue;
        if (d.resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { ++buffers; continue; }
        const auto& u = d.view.uav;
        picture(d, d.view.explicit_view ? uint32_t(u.Format) : 0,
                !d.view.explicit_view || (u.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D && !u.Texture2D.MipSlice && !u.Texture2D.PlaneSlice), i);
    }
    for (const auto& d : op.colors) {
        if (!d.resource) continue;
        const auto& r = d.view.rtv;
        picture(d, d.view.explicit_view ? uint32_t(r.Format) : 0,
                !d.view.explicit_view || (r.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && !r.Texture2D.MipSlice && !r.Texture2D.PlaneSlice), UINT32_MAX);
    }
    out.resize(out.size() + buffers);
}

// The same from a thread recording the game's lists (no lock held). Returns false.
bool taa12_refuse(const char* why)
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    g_taa12.ledger.Refused(g_taa12_frame.load(std::memory_order_relaxed), why);
    return false;
}

// What the pictures of a temporal pass hold is known: the route is chosen again at the frame's end (g_taa12.m held).
void taa12_settle_pictures(uint64_t key, const na::taa::PictureAnswer& a)
{
    if (g_taa12.book.Set(key, a, g_taa12.frames)) g_taa12.book_changed = true;
    na::eventlog::Emit("taa_pictures", "api=dx12 frame=%llu pass=%llu pictures=%s slots=%x frames=%u middle_difference=%.3f why=\"%s\"",
                       static_cast<unsigned long long>(g_taa12_frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(g_taa12.route.shader),
                       a.kind == na::taa::PictureAnswer::Kind::Same ? "same" : "different", a.slots, g_taa12.check.samples(), g_taa12.check.last().median, a.why);
}

// The boxes of one picture's first level, in `state` in `l`, to CPU-readable memory. `keep` holds what the copy uses: it
// already belongs to the recording (taa12_hold), so that no copy is ever left in the game's list without its memory.
bool taa12_take_boxes(ID3D12GraphicsCommandList* l, ID3D12Resource* r, uint32_t state, uint32_t view_format, TaaBoxes12& b,
                      std::vector<ComPtr<ID3D12Resource>>& keep)
{
    b.w = b.h = 0;
    if (!l || !r || !g.device) return false;
    const auto d = r->GetDesc();
    const uint32_t texel = na::taa::TexelBytes(view_format), w = uint32_t(d.Width), h = d.Height;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || !texel || !na::taa::PicturesFit(w, h)) return false;
    constexpr uint32_t kAlign = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const uint32_t pitch = (texel * na::taa::kAtlasW + kAlign - 1) / kAlign * kAlign, bytes = pitch * na::taa::kAtlasH;
    if (!b.buffer || b.bytes < bytes) {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        b.buffer.Reset();
        if (FAILED(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b.buffer)))) return false;
        b.bytes = bytes;
    }
    keep.push_back(b.buffer);
    // The screen's own picture stays out: a resolution change fails while it is held, and the game's pass in this very
    // list needs it as long as the copy does.
    if (!trace_is_presented(uint64_t(na::observe::IdOf(r)))) keep.emplace_back(r);
    std::vector<D3D12_RESOURCE_BARRIER> bars;
    const UINT kSource = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (state != kSource) { addsub(bars, r, 0, state, kSource); flush(l, bars); }
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = r;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.pResource = b.buffer.Get();
    to.PlacedFootprint.Footprint = {DXGI_FORMAT(view_format), na::taa::kAtlasW, na::taa::kAtlasH, 1, pitch};
    for (uint32_t i = 0; i < na::taa::kBoxes; ++i) {
        const auto p = na::taa::PlaceOf(i, w, h);
        const D3D12_BOX box{p.x, p.y, 0, p.x + na::taa::kBoxSize, p.y + na::taa::kBoxSize, 1};
        l->CopyTextureRegion(&to, p.ax, p.ay, 0, &from, &box);
    }
    if (state != kSource) { addsub(bars, r, 0, kSource, state); flush(l, bars); }
    b.pitch = pitch;
    b.format = view_format;
    b.w = w;
    b.h = h;
    return true;
}

TaaShot12* taa12_free_shot()
{
    for (auto& s : g_taa12.shots) if (s.of == TaaShot12::Of::Nothing) return &s;
    return nullptr;
}

// Before the first copy: what the copies need stays until the recording has run or was thrown away. False: no copies.
bool taa12_hold(ID3D12GraphicsCommandList* l, TaaShot12& s)
{
    s.keep = std::make_shared<std::vector<ComPtr<ID3D12Resource>>>();
    s.keep->reserve(2 * (2 + na::taa::PictureCheck::kMaxSlots));
    s.lease = na::recordings::RetainRecording(l, s.keep);
    if (!s.lease) s.keep.reset();
    return s.keep != nullptr;
}

// The pictures of a shot whose recording has run: input, scene, the outputs (an empty one was not taken).
bool taa12_read(TaaShot12& s, na::taa::Boxes (&read)[2 + na::taa::PictureCheck::kMaxSlots])
{
    TaaBoxes12* const all[] = {&s.input, &s.scene, &s.out[0], &s.out[1], &s.out[2], &s.out[3]};
    static_assert(na::taa::PictureCheck::kMaxSlots == 4);
    for (size_t i = 0; i < 6; ++i) {
        if (!all[i]->w) continue;
        void* data = nullptr;
        const D3D12_RANGE range{0, SIZE_T(all[i]->pitch) * na::taa::kAtlasH}, nothing{0, 0};
        if (FAILED(all[i]->buffer->Map(0, &range, &data))) return false;
        const bool ok = na::taa::ReadBoxes(read[i], data, all[i]->pitch, all[i]->format, all[i]->w, all[i]->h);
        all[i]->buffer->Unmap(0, &nothing);
        if (!ok) return false;
    }
    return true;
}
void taa12_drop(TaaShot12& s, bool arrived)
{
    s.of = TaaShot12::Of::Nothing;
    s.lease = {};
    s.keep.reset();
    for (auto* b : {&s.input, &s.scene, &s.out[0], &s.out[1], &s.out[2], &s.out[3]}) {
        b->w = b->h = 0;
        if (!arrived) { b->buffer.Reset(); b->bytes = 0; } // the card may still write it: never used again
    }
}

// At a frame's end: how sharp the game's temporal pass made its picture, beside ours (core/taa_sharpness.hpp; g.m and
// g_taa12.m held).
void taa12_read_sharpness()
{
    auto& t = g_taa12;
    TaaShot12& s = t.sharp;
    if (s.of == TaaShot12::Of::Nothing) return;
    const bool arrived = s.lease.Completed();
    if (!arrived && g.frame < s.frame + 120) return;
    na::taa::Boxes read[2 + na::taa::PictureCheck::kMaxSlots];
    if (!arrived || !s.lease.Ran() || !taa12_read(s, read) || !read[0].ok()) t.watch.Lost();
    else {
        const na::taa::Boxes* made[na::taa::PictureCheck::kMaxSlots] = {};
        for (size_t k = 0; k < std::size(made); ++k) if (read[2 + k].ok()) made[k] = &read[2 + k];
        if (t.watch.Answer(s.key, s.doubt, na::sharpness::g_doubt.load(std::memory_order_relaxed), read[0], made, std::size(made)))
            na::eventlog::Emit("taa_sharpness", "api=dx12 frame=%llu pass=%llu strength=%u game_adds=%.3f boxes=%u",
                               static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(t.route.shader), t.watch.Base(),
                               t.watch.last().game_adds, t.watch.last().boxes);
    }
    taa12_drop(s, arrived);
}

// At a frame's end: what has arrived, oldest first (g.m and g_taa12.m held).
void taa12_read_shots()
{
    using Of = TaaShot12::Of;
    auto& t = g_taa12;
    for (;;) {
        TaaShot12* s = nullptr;
        for (auto& x : t.shots) if (x.of != Of::Nothing && (!s || x.frame < s->frame)) s = &x;
        if (!s) return;
        const bool arrived = s->lease.Completed();
        if (!arrived && g.frame < s->frame + 120) return;
        na::taa::Boxes read[2 + na::taa::PictureCheck::kMaxSlots];
        const bool lost = !arrived || !s->lease.Ran() || !taa12_read(*s, read); // its list was thrown away, or has not run for two seconds
        if (s->of == Of::Scene) {
            if (lost || !read[1].ok()) t.shift.numbers.Lost(s->frame);
            else t.shift.numbers.Picture(s->frame, std::move(read[1]), s->ours[0], s->ours[1]);
        } else if (lost || !read[0].ok()) t.check.Lost();
        else {
            const na::taa::Boxes* outs[na::taa::PictureCheck::kMaxSlots] = {};
            for (uint32_t k = 0; k < na::taa::PictureCheck::kMaxSlots; ++k) if (read[2 + k].ok()) outs[k] = &read[2 + k];
            na::taa::PictureAnswer a;
            if (t.check.Add(s->key, read[0], outs, na::taa::PictureCheck::kMaxSlots, read[1].ok() ? &read[1] : nullptr, a))
                taa12_settle_pictures(s->key, a);
        }
        taa12_drop(*s, arrived);
    }
}

// The state a picture is in for a read by the operation just recorded in `l`. False: not known.
bool taa12_read_state(ID3D12GraphicsCommandList* l, uint64_t id, uint32_t* state)
{
    const auto known = na::observe::ListStateSub(l, na_object_id(id), 0, state);
    if (known == na::observe::StateLookup::Unavailable) return false;
    if (known == na::observe::StateLookup::Absent && !na::observe::KnownSubStateOnQueueNow(g.queue.Get(), na_object_id(id), 0, state)) return false;
    return *state != 0; // the common state may have been promoted by the read
}

// After the game's temporal pass (no copies of ours in between): the picture it blended and those it wrote.
void taa12_compare(ID3D12GraphicsCommandList* l, TaaPassNow12& now) noexcept
{
    try {
        const na::observe::HostWorkScope host;
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.queue) return;
        std::lock_guard<std::mutex> tl(g_taa12.m);
        const auto& r = g_taa12.route;
        TaaShot12* s = taa12_free_shot();
        if (!s || (!r.check && !r.confirm)) return;
        const auto unread = [&] {
            if (g_taa12.check.Unread(r.picture_key, g.frame))
                taa12_settle_pictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "its pictures could not be read (their size, colour format, state or memory)", true});
        };
        // Both states before the first copy is recorded.
        uint32_t state = 0, scene_state = 0;
        if (!taa12_read_state(l, now.input_id, &state) || (now.scene && !taa12_read_state(l, now.scene_id, &scene_state))) { unread(); return; }
        if (!taa12_hold(l, *s)) return;
        auto& keep = *s->keep;
        const bool taken = taa12_take_boxes(l, now.input.Get(), state, now.input_format, s->input, keep) &&
                           (!now.scene || taa12_take_boxes(l, now.scene.Get(), scene_state, now.scene_format, s->scene, keep));
        uint32_t outs = 0;
        for (uint32_t k = 0; taken && k < now.writes.size() && k < na::taa::PictureCheck::kMaxSlots; ++k) {
            const auto& w = now.writes[k];
            if (!w.id || !w.plain || w.w != r.w || w.h != r.h) continue;
            const uint32_t want = w.descriptor == UINT32_MAX ? uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET) : uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const auto known = na::observe::ListStateSub(l, na_object_id(w.id), 0, &state);
            if (known == na::observe::StateLookup::Unavailable || (known == na::observe::StateLookup::Known && state != want)) continue;
            if (taa12_take_boxes(l, w.resource.Get(), want, w.format, s->out[k], keep)) ++outs;
        }
        if (outs) {
            s->of = TaaShot12::Of::Pass;
            s->frame = g.frame;
            s->key = r.picture_key;
            g_taa12.check.Sent(s->key, s->frame);
            return;
        }
        *s = {}; // the recording keeps the memory of copies already in it, though nobody reads them
        unread();
    } catch (...) {
    }
}

// The pass is listened to (core/taa_sharpness.hpp): the boxes of what it wrote, when it is time. Ours follow where DLAA's
// picture would have gone in (taa12_deliver), which stays out.
void taa12_take_made(ID3D12GraphicsCommandList* l, TaaPassNow12& now) noexcept
{
    try {
        const na::observe::HostWorkScope host;
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.queue) return;
        std::lock_guard<std::mutex> tl(g_taa12.m);
        TaaShot12& s = g_taa12.sharp;
        if (s.of != TaaShot12::Of::Nothing || !g_taa12.watch.Due(g.frame) || !taa12_hold(l, s)) return;
        bool taken = now.place.outs != 0;
        const uint32_t outs = g_taa12.route.shown_known ? 1 : now.place.outs; // the first is the one the screen shows
        for (uint32_t k = 0; taken && k < outs; ++k)
            taken = taa12_take_boxes(l, now.place.out[k].resource.Get(), now.place.out[k].state, now.place.out[k].view_format, s.out[k], *s.keep);
        if (!taken) { s = {}; g_taa12.watch.Stop(); return; } // a format or size the boxes cannot be read from
        s.of = TaaShot12::Of::Pass;
        s.frame = g.frame;
        s.key = g_taa12.watch.pass();
        s.doubt = na::sharpness::g_doubt.load(std::memory_order_relaxed);
        g_taa12.watch.Sent(s.frame);
    } catch (...) {
    }
}
// record() (g.m held), in the place of a delivery. False: this pass cannot be listened to, DLAA's picture goes in.
bool taa12_listen(ID3D12GraphicsCommandList* l, ID3D12Resource* picture, UINT state)
{
    std::lock_guard<std::mutex> tl(g_taa12.m);
    if (na::sharpness::g_used.load(std::memory_order_relaxed) == na::sharpness::kUnknown) { g_taa12.watch.Stop(); return false; } // another picture is shown
    TaaShot12& s = g_taa12.sharp;
    if (s.of == TaaShot12::Of::Pass && s.frame == g.frame && s.keep && !s.input.w)
        taa12_take_boxes(l, picture, state, uint32_t(picture->GetDesc().Format), s.input, *s.keep); // not taken: the shot is lost
    return true;
}
// record() (g.m held), after a delivery: before the pass is listened to, DLAA's own picture has to rest: its boxes, when it
// is time.
void taa12_watch(ID3D12GraphicsCommandList* l, ID3D12Resource* picture, UINT state)
{
    std::lock_guard<std::mutex> tl(g_taa12.m);
    TaaShot12& s = g_taa12.sharp;
    if (!g_taa12.watch.Watching() || s.of != TaaShot12::Of::Nothing || !g_taa12.watch.Due(g.frame)) return;
    if (na::sharpness::g_used.load(std::memory_order_relaxed) == na::sharpness::kUnknown || !taa12_hold(l, s)) return;
    if (!taa12_take_boxes(l, picture, state, uint32_t(picture->GetDesc().Format), s.input, *s.keep)) { // looked at again later
        s = {};
        g_taa12.watch.Sent(g.frame);
        g_taa12.watch.Lost();
        return;
    }
    s.of = TaaShot12::Of::Pass;
    s.frame = g.frame;
    s.key = g_taa12.watch.pass();
    s.doubt = na::sharpness::g_doubt.load(std::memory_order_relaxed);
    g_taa12.watch.Sent(s.frame);
}

// g.m and g_taa12.m held: how DLAA works on the frame after `frame`: the same questions as on DX11 (RouteLedger::Decide),
// plus whether this frame trace still runs. Our own sample follows on the next frame. `was`, `delivered`: the way that
// frame ran and whether DLAA delivered. `under_reached`: DLAA ran before the pass, or there was no pass.
void taa12_engage(uint64_t frame, na::taa::Way was, bool delivered, bool under_reached)
{
    using na::taa::Way;
    auto& t = g_taa12;
    const auto& r = t.route;
    na::taa::EngageAsk a;
    a.dlaa_on = !t.off;
    a.trace_running = t.still < 2;
    a.shift_live = t.shift.Live();
    a.shift_quiet = t.shift.Quiet();
    a.shift_stands = t.shift.Stands();
    a.dlaa_ready = g.submitted_frame && frame < g.submitted_frame + 120;
    t.plan = t.floor.Ask(t.ledger.Decide(a, r, frame), r, delivered && was >= Way::Cover, na::referee_ledger::GameTaa{1});
    const Way way = t.plan.way;
    if (t.ledger.Settle(t.plan, was, r))
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu way=%s why=\"%s\" shader=%llu %s outputs=%u{%llu,%llu,%llu,%llu}%s slots=%x parts=%u in=%ux%u/%u out=%ux%u/%u role=%u camera_holds_shift=%d",
                           static_cast<unsigned long long>(frame), way == Way::None ? "none" : na::taa::WayName(way), t.plan.why ? t.plan.why : "",
                           static_cast<unsigned long long>(r.shader), r.compute ? "cs" : "draw", r.output_count,
                           static_cast<unsigned long long>(r.outputs[0]), static_cast<unsigned long long>(r.outputs[1]),
                           static_cast<unsigned long long>(r.outputs[2]), static_cast<unsigned long long>(r.outputs[3]), r.any_output ? "+" : "",
                           r.slots, r.parts, r.in_w, r.in_h, r.in_format, r.w, r.h, r.format, unsigned(r.role), int(t.cam_check.holds()));
    // Before the pass, DLAA runs at its ordinary hand-over. A game where that one never comes while the pass reads the
    // scene picture gets it at the pass itself, the last moment.
    const uint64_t sig = r.shader && way == Way::Under ? na::taa::RouteLedger::Signature(r) : 0;
    if (sig != t.under_sig) { t.under_sig = sig; t.under_missed = 0; }
    else if (sig && t.under_missed < 8) t.under_missed = under_reached ? 0 : t.under_missed + 1;
    {
        std::lock_guard<std::mutex> rl(g_taa12_route_m);
        g_taa12_route.route = r;
        g_taa12_route.way = way;
        g_taa12_route.under_at_pass = sig && t.under_missed >= 8;
    }
    g_taa12_early.store(way >= Way::Cover || (sig && t.under_missed >= 8), std::memory_order_relaxed);
    g_taa12_way.store(uint8_t(way), std::memory_order_relaxed);
    {
        t.watch.Frame(frame, na::taa::SharpnessKey(r), na::sharpness::g_doubt.load(std::memory_order_relaxed), way >= Way::Cover);
        // Before the pass, or without it, the game's TAA sharpens the picture itself.
        na::sharpness::g_base.store(way >= Way::Cover ? t.watch.Base() : 0u, std::memory_order_relaxed);
        na::sharpness::g_listen.store(t.watch.Listening(), std::memory_order_relaxed);
        if (t.watch.Turned())
            na::eventlog::Emit("taa_sharpness", "api=dx12 frame=%llu pass=%llu listening=%d known=%d strength=%u", static_cast<unsigned long long>(frame),
                               static_cast<unsigned long long>(r.shader), int(t.watch.Listening()), int(t.watch.Known()), t.watch.Base());
    }
    g_taa12_compute.store(r.compute, std::memory_order_relaxed);
    g_taa12_vertices.store(r.vertices, std::memory_order_relaxed);
    // The pass is met at its own operation while there is something to do there.
    const uint64_t pass = r.shader && a.dlaa_on && (way != Way::None || r.check) ? r.shader : 0;
    if (pass) g_taa12_met.store(true, std::memory_order_relaxed);
    g_taa12_pass.store(pass, std::memory_order_relaxed);
    const uint32_t cycle = t.forecast.cycle() ? t.forecast.cycle() : t.shift.GetReport().cycle;
    static na::taa::ShortCycleHold hold; // g_taa12.m
    g_taa12_share.store(hold.Frame(frame, r.game_shifts ? cycle : 0) << 10 | uint32_t(way) | uint32_t(r.game_shifts) << 8 | uint32_t(r.shader && r.shader == t.finished_by) << 9 | (std::min)(cycle, 0xffffu) << 16, std::memory_order_relaxed);
    double next[2];
    g_taa12_foretold.store(t.forecast.Next(frame + 1, next), std::memory_order_relaxed);
    g_taa12_quiet.store(a.dlaa_on && t.shift.WantQuiet(frame + 1), std::memory_order_relaxed);
    na::observe::SetSceneCornerWanted(a.dlaa_on && t.shift.numbers.WantPlace(kTaaViewportPlace, frame + 1));
    switch (t.notice.Frame(way != Way::None, delivered, r.asked_before ? 0 : r.shader, a.dlaa_ready && !r.check)) {
    case na::taa::RouteNotice::Event::Adjusting:
        na::notice::Post(na::taa::kNoticeAdjusting, na::notice::kMaxMs);
        na::eventlog::Emit("taa_notice", "api=dx12 frame=%llu posted=adjusting shader=%llu", static_cast<unsigned long long>(frame),
                           static_cast<unsigned long long>(r.shader));
        break;
    case na::taa::RouteNotice::Event::Successful:
        na::notice::Post(na::taa::kNoticeSuccessful, 3000);
        na::eventlog::Emit("taa_notice", "api=dx12 frame=%llu posted=successful way=%s delivered_in_a_row=%u", static_cast<unsigned long long>(frame),
                           na::taa::WayName(way), na::taa::kNoticeDelivered);
        break;
    case na::taa::RouteNotice::Event::Ended:
        na::notice::End();
        na::eventlog::Emit("taa_notice", "api=dx12 frame=%llu ended why=\"%s\"", static_cast<unsigned long long>(frame),
                           t.plan.why && t.plan.why[0] ? t.plan.why : "DLAA let go of the game's temporal pass");
        break;
    default:
        break;
    }
}

// The scene colour in this recording: written, and not read since its last write (barriers are not reads).
bool scene_unread_since_write(ID3D12GraphicsCommandList* l, uint64_t color)
{
    std::vector<na::j2::ColorEvent> events;
    if (!na::observe::ListColorEvents(l, color, events)) return false;
    bool written = false, read_after = false;
    for (const auto& e : events) {
        if (e.write) { written = true; read_after = false; }
        else if (e.op != na::j2::Op::Barrier) read_after = true;
    }
    return written && !read_after;
}

// DLAA is handed the scene at the game's temporal pass (`place`: in or over its place; nullptr: right before it, as the
// ordinary hand-over would have done). When the pass is in a list that does not draw the scene (the scene in one list, its
// post-processing in another), DLAA works from the scene's own recording (its camera, states and sample, kept at its
// Close). The game's pass reads that same picture, so the game itself orders the scene's work before this point: a closed
// recording not yet submitted is as good as a submitted one here. True: DLAA was recorded.
bool taa12_fire(ID3D12GraphicsCommandList* l, const TaaPlace12* place, const std::shared_ptr<na::observe::NativeOperation>& op) noexcept
{
    try {
        uint64_t depth = 0, color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&depth, &color, &requires_screen);
        if (requires_screen || !color || !depth) return false;
        if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused()) return false;
        const bool local = na::observe::ListRendersTo(l, color, depth);
        const na::observe::HostWorkScope host; // our commands in the game's list are not the game's
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.dlss_ready || g.inl_frame == g.frame || g.submitted_frame == g.frame || (local && g.depth_samples > 1)) return false;
        const auto refuse = [&](const char* why) {
            if (!place) return false;
            { std::lock_guard<std::mutex> tl(g_taa12.m); taa12_refused(why); }
            char text[220];
            std::snprintf(text, sizeof text, "The game's own TAA runs this frame: %s.", why);
            reason(text);
            return false;
        };
        if (g.inl.valid) return refuse("the previous frame's DLAA recording was never submitted");
        if (l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return refuse(na::taa::RouteLedger::kComputeQueue);
        const uint64_t rec = na::observe::ListRecording(l);
        if (!rec) return refuse("the recording that holds the game's temporal pass is not known");
        SceneInput saved;
        if (!local) {
            const SceneInput* p = pick_producer_locked(color, depth, g.queue.Get(), nullptr, 0, 0, /*allow_unsubmitted=*/true);
            if (!p) return refuse("the scene's own recording was not kept at its close, so DLAA has no camera or states for it");
            if (p->frame != g.frame) return refuse("the scene's recording kept at its close belongs to another frame");
            saved = *p;
        }
        if (!na::observe::ListStateRestorable(l))
            return refuse("the list that holds the temporal pass cannot have its state restored after DLAA (a bundle ran, or inside a render pass)");
        ID3D12CommandList* one[1] = {l};
        if (local && ((g.jit.valid && g.jit.applied) || !g.inline_camera_submitted)) jitter_batch(one, 1);
        g.inline_sample_locked = true;
        const auto current = na::observe::ListInsertionDecision(l, color);
        PendingHistory pending;
        pending.referee_boundary = na::j2::BoundarySignature(current);
        ID3D12GraphicsCommandList* out = nullptr;
        bool touched = false;
        const uint32_t slot = g.slot;
        t_taa12_place = place;
        const bool ok = record(one, 0, depth, color, &out, pending, l, &touched, local ? nullptr : &saved);
        t_taa12_place = nullptr;
        if (touched && !na::observe::RestoreListState(l)) {
            g.latched = true; // checked as restorable above; this cannot normally happen
            na::capture::j2::Discard(pending.capture, true);
            reason("Stopped: the game's list state could not be restored after DLAA at its temporal pass.");
            return false;
        }
        if (!ok) { ++g.stats.inline_record_failed; na::capture::j2::Discard(pending.capture, true); return false; } // record() counted why
        if (!local) {
            pending.native_source = saved.native_origin; // this scene recording is used: never handed to DLAA a second time
            pending.native_source_serial = saved.native_serial;
        }
        g.slot = (g.slot + 1) % kRing;
        g.inl.list = l;
        g.inl.rec = rec;
        g.inl.frame = g.frame;
        g.inl.slot = slot;
        g.inl.writes = current.writes;
        g.inl.color = color;
        g.inl.history = pending;
        g.inl.boundary = {color, depth, current};
        g.inl.producer = {};
        g.inl.producer_list = g.inl.producer_rec = 0;
        g.inl.dest = 0;
        g.inl.dest_writes = 0;
        g.inl.valid = true;
        g.inl_frame = g.frame;
        g.inl_redirected = false;
        ++g.stats.inline_recorded;
        g_taa12_commit = {};
        if (place && op) {
            for (uint32_t i = 0; i < place->outs; ++i)
                if (place->out[i].descriptor != UINT32_MAX) g_taa12_commit.outs.push_back({place->out[i].descriptor, place->out[i].id});
            if (!g_taa12_commit.outs.empty()) {
                g_taa12_commit.op = op;
                g_taa12_commit.list = uint64_t(na::observe::IdOf(l));
                g_taa12_commit.recording = rec;
                g_taa12_commit.frame = g.frame;
            }
        }
        return true;
    } catch (...) {
        t_taa12_place = nullptr;
        return false;
    }
}
} // namespace

namespace dlaa12 {
// At the scene list's submission or hand-over (g.m held): this frame's constant blocks. A learning or measuring frame
// reads the 16 blocks that stay bound for the most draws, one at each place (a camera's is bound for nearly all of them);
// other frames read only the places already followed.
void taa12_camera(ID3D12CommandList* const* lists, UINT scene, na_object_id color_id)
{
    if (!lists || !lists[scene] || !color_id) return;
    const uint64_t frame = g.frame;
    std::lock_guard<std::mutex> l(g_taa12.m);
    auto& shift = g_taa12.shift;
    if (g_taa12.camera_frame == frame) return;
    g_taa12.camera_frame = frame;
    ComPtr<ID3D12Resource> colour;
    colour.Attach(na::observe::AcquireResource(color_id));
    if (!colour) { shift.Settle(frame); return; }
    const auto d = colour->GetDesc();
    uint32_t w = uint32_t(d.Width), h = d.Height;
    if (!w || !h) return;
    if (g_taa12.scene_size.Changed(w, h)) g_taa12.resized = true; // looked at again at the frame's end
    // Its shift is a share of the part of the picture the scene is drawn in (dynamic resolution), and DLSS counts pixels.
    float drawn[2] = {0, 0};
    if (na::observe::ListSceneExtent(lists[scene], drawn) && drawn[0] >= 1.f && drawn[1] >= 1.f) {
        w = (std::min)(w, uint32_t(drawn[0] + 0.5f));
        h = (std::min)(h, uint32_t(drawn[1] + 0.5f));
    }
    g_taa12.drawn[0] = w;
    g_taa12.drawn[1] = h;
    if (!shift.WantAny(frame)) { shift.Settle(frame); return; }
    LARGE_INTEGER t0{}, t1{}, hz{};
    QueryPerformanceCounter(&t0);
    // The binding place, not the buffer offset: a game writes its camera block at a new ring offset each frame.
    const auto block_of = [](const na::observe::LiveBinding& b, uint32_t n) {
        na::taa::Block k;
        k.buffer = uint64_t(b.resource);
        k.offset = b.offset;
        k.size = b.table ? b.size : 0; // a root buffer's is not known
        k.place = uint64_t(n) << 44 ^ uint64_t(b.param) << 33 ^ uint64_t(b.table) << 32 ^ (k.size ? k.size : 1024u);
        return k;
    };
    const bool all = shift.WantAll(frame);
    auto& t = g_taa12;
    na::observe::ListRootConstantBuffers(lists[scene], t.binds);
    t.rank.Clear();
    na::taa::RankBinds(t.binds, block_of, [&](uint64_t place) { return all || shift.WantPlace(place, frame); }, t.rank);
    t.rank.Top(na::taa::kBlocksRead, t.blocks, [&](uint64_t place) { return shift.FollowsCamera(place); });
    t.spots.clear();
    t.bytes.resize(na::taa::GameNumbers::kMaxBytes);
    bool read = false, whole = true;
    for (const na::taa::Block& b : t.blocks) {
        const bool numbers = !b.other && shift.numbers.WantPlace(b.place, frame), cameras = shift.cameras.WantPlace(b.place, frame);
        const uint32_t most = numbers ? 4096u : b.size ? 2048u : 1024u;
        const uint32_t n = na::observe::ReadBuffer(na_object_id(b.buffer), b.offset, t.bytes.data(), b.size ? (std::min)(b.size, most) : most);
        if (n < 8) { whole = whole && !cameras; continue; }
        read = true;
        if (numbers) shift.numbers.Constants(frame, b.place, t.bytes.data(), n, w, h);
        if (cameras) na::taa::FindSpots(t.bytes.data(), n, b.place, t.spots, b.weight);
    }
    if (shift.numbers.WantPlace(kTaaViewportPlace, frame)) { // a game may also move its viewport itself by a part of a pixel
        float corner[2] = {0, 0};
        if (na::observe::ListSceneCorner(lists[scene], corner)) {
            read = true;
            shift.numbers.Constants(frame, kTaaViewportPlace, corner, sizeof corner, w, h);
        }
    }
    if (read) ++g_taa12.camera_reads;
    // Our own sample is in the game's matrices only on the matrix route (J1 rewrites the camera block).
    const bool ours = !vpj_mode() && g.jitter_on && g.jit.valid && g.jit.applied;
    na::taa::ReadShift(shift, g_taa12.forecast, frame, g_taa12.spots, w, h, ours, ours ? g.jit.px[0] : 0.0, ours ? g.jit.px[1] : 0.0, whole);
    char text[320];
    if (g_taa12.forecast.Say(text, sizeof text)) na::eventlog::Emit("taa_pattern", "api=dx12 frame=%llu %s", static_cast<unsigned long long>(frame), text);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&hz);
    if (hz.QuadPart > 0) {
        const uint64_t us = uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / hz.QuadPart);
        g_taa12.camera_us += us;
        g_taa12.camera_us_max = (std::max)(g_taa12.camera_us_max, us);
        ++g_taa12.camera_timed;
    }
}

// Our own sample for `frame`, in pixels (core OwnSampleOf). `qx`, `qy`: this frame's place in DLSS's own pattern, in blocks.
na::taa::OwnSample taa12_own(uint64_t frame, double qx, double qy)
{
    if (g_taa12_quiet.load(std::memory_order_relaxed)) return {}; // the game's own shift is being measured without ours
    const auto ask = taa12_ask();
    const double q[2] = {qx, qy};
    if (ask.way == na::taa::Way::None) return na::taa::OwnSampleOf(ask, q, nullptr);
    std::lock_guard<std::mutex> l(g_taa12.m);
    auto& t = g_taa12;
    double next[2];
    const auto own = na::taa::OwnSampleOf(ask, q, t.forecast.Next(frame, next) ? next : nullptr);
    char text[256];
    if (t.fill.Say(text, sizeof text, ask, own.fills, t.forecast, frame))
        na::eventlog::Emit("taa_sample", "api=dx12 frame=%llu %s", static_cast<unsigned long long>(frame), text);
    return own;
}

// g_trace.m held: one present that reached the native trace. Closes a finished window with its verdict and
// returns this present's number for the observer.
uint64_t taa12_present()
{
    std::lock_guard<std::mutex> l(g_taa12.m);
    const uint64_t now = ++g_taa12.frames;
    if (taa12_off()) { g_taa12.schedule.Rest(now); return now; }
    if (g_taa12.schedule.WindowEnded(now)) {
        if (!g_taa12.passes.EndWindow(g_taa12.schedule.Hollow(now))) { g_taa12.schedule.Cut(now); return now; }
        taa12_choose(now, true);
        if (g_taa12.ledger.AnyInWindow()) {
            // Since the last window: what ran, why it did not, and the real frame interval with DLAA beside the one with
            // the game's own TAA alone.
            auto c = g_taa12.ledger.counts();
            c.blend_refused = g_taa12_hook_refused.exchange(0, std::memory_order_relaxed);
            c.blend_why = g_taa12_hook_why.load(std::memory_order_relaxed);
            char rl[1300];
            if (na::taa::RouteWindowText(rl, sizeof rl, c, g_taa12.ledger.Limit(), int(g_taa12.cam_check.holds())) > 0)
                na::eventlog::Emit("taa_route", "api=dx12 frame=%llu %s", static_cast<unsigned long long>(now), rl);
        }
        g_taa12.ledger.ClearWindow();
    }
    return now;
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

// The pictures one plain copy moves between (the DX11 route's rule, native_d3d11/shared_resources.cpp).
DXGI_FORMAT taa12_copy_family(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    default: return f;
    }
}

// record() (g.m held): the scene picture as the game drew it (our copy of it, readable), before DLAA, on the frames its
// movement is measured on. `ours`: our own shift in it.
void taa12_scene_boxes(ID3D12GraphicsCommandList* l, const double ours[2])
{
    std::lock_guard<std::mutex> lock(g_taa12.m);
    auto& numbers = g_taa12.shift.numbers;
    if (!numbers.Measuring(g.frame)) return;
    TaaShot12* s = taa12_free_shot();
    if (!s || !taa12_hold(l, *s) ||
        !taa12_take_boxes(l, g.color_in.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uint32_t(g.color_format), s->scene, *s->keep)) {
        if (s) *s = {};
        numbers.Lost(g.frame);
        return;
    }
    s->of = TaaShot12::Of::Scene;
    s->frame = g.frame;
    s->ours[0] = ours[0];
    s->ours[1] = ours[1];
}

// Submission (g.m held) of the list holding the pass DLAA took the place of: the GPU reads its tables now, not when it
// was recorded. They must still name the pictures DLAA's went into; otherwise this frame's went into others than the
// pass's, and that pass is not taken over again (RouteLedger::LateBound).
void taa12_submitted()
{
    TaaCommit12 c = std::move(g_taa12_commit);
    g_taa12_commit = {};
    if (!c.op || !na::observe::RefreshNativeOperation(*c.op)) return; // nothing written since the operation was recorded
    for (const auto& o : c.outs) {
        if (o.descriptor >= c.op->descriptors.size()) continue;
        const auto& d = c.op->descriptors[o.descriptor];
        bool same = d.view.kind == NA_DESC_UAV && uint64_t(d.view.resource) == o.id;
        if (same && d.view.explicit_view)
            same = d.view.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D && !d.view.uav.Texture2D.MipSlice && !d.view.uav.Texture2D.PlaneSlice;
        if (same) continue;
        uint64_t shader = 0;
        {
            std::lock_guard<std::mutex> l(g_taa12.m);
            g_taa12.ledger.LateBound(g_taa12.route);
            shader = g_taa12.route.shader;
        }
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu late_binding shader=%llu recorded=%llu submitted=%llu why=\"%s\"",
                           static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(shader),
                           static_cast<unsigned long long>(o.id), static_cast<unsigned long long>(d.view.resource),
                           "the game filled in the temporal pass's bindings after recording it: DLAA's picture went into another picture than the pass's on this frame");
        return;
    }
}

// End of frame `frame` (g.m held, before it advances): the pictures that came back, what DLAA did about the game's TAA on
// it, its real frame interval, and how DLAA works on the next frame.
void taa12_frame_end(uint64_t frame)
{
    using na::taa::Way;
    auto& t = g_taa12;
    std::lock_guard<std::mutex> l(t.m);
    const Way was = taa12_way();
    if (g_taa12_commit.op && g_taa12_commit.frame + 2 < frame) g_taa12_commit = {}; // its list was thrown away
    taa12_read_shots();
    taa12_read_sharpness();
    if (taa12_off()) {
        t.last_qpc = 0;
        t.seen_frames = t.frames;
        t.still = 0;
        if (t.off) return;
        t.off = true;
        taa12_engage(frame, was, false, false);
        return;
    }
    t.off = false;
    if (t.camera_frame == frame) t.shift.EndFrame(frame, t.pass_known, t.route.shader && !t.route.check);
    if (t.resized) {
        t.resized = false;
        na::taa::LookAnew(t.passes, t.schedule, t.route, t.frames, 3);
        t.book_changed = true;
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu look_anew why=\"the scene has another size: the game made its pictures anew\"",
                           static_cast<unsigned long long>(frame));
    }
    t.schedule.Seen(t.frames, t.camera_frame == frame, t.shift.Live(), 3); // the trace is armed two presents ahead (taa12_due)
    const bool under_ran = t.under_frame == frame, written = t.written_frame == frame;
    na::taa::RouteFrame f;
    f.way = was;
    f.held = t.ready_frame == frame;
    f.written = written;
    f.delivered = was == Way::Under ? under_ran
                : written && (g_taa12_replaced_frame.load(std::memory_order_relaxed) == frame || g_taa12_covered_frame.load(std::memory_order_relaxed) == frame);
    bool pass_came = false;
    {
        std::lock_guard<std::mutex> rl(g_taa12_route_m);
        pass_came = g_taa12_route.scene_frame == frame;
        f.miss_why = was == Way::Under || g.submitted_frame == frame || pass_came
                         ? (g.stats.reason[0] ? g.stats.reason : "DLAA was not handed the scene on this frame")
                   : g_taa12_route.parts_frame == frame ? "the game's temporal pass did not read the scene picture on this frame"
                                                        : "the game's temporal pass was not drawn on this frame";
    }
    {
        LARGE_INTEGER now{}, hz{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&hz);
        if (t.last_qpc && hz.QuadPart > 0)
            t.ledger.Interval(double(uint64_t(now.QuadPart) - t.last_qpc) * 1000.0 / double(hz.QuadPart), f.delivered, was != Way::None);
        t.last_qpc = uint64_t(now.QuadPart);
    }
    t.ledger.EndFrame(frame, f);
    if (t.ledger.AskRecheck()) {
        // The game changed something the way relied on (its TAA setting, its pictures, TAA turned off): a window now,
        // not at the next scheduled one. The trace is armed two presents ahead (taa12_due), hence three.
        t.schedule.Soon(t.frames, 3);
        na::eventlog::Emit("taa_route", "api=dx12 frame=%llu recheck missed=%u why=\"%s\"", static_cast<unsigned long long>(frame),
                           na::taa::RouteLedger::kStepMisses, t.ledger.LastMiss());
    }
    // The observer must still be running: its presents stop when the scene picture is not DLAA's at the screen's size.
    t.still = t.frames != t.seen_frames ? 0u : t.still + 1;
    t.seen_frames = t.frames;
    taa12_choose(t.frames, false);
    taa12_engage(frame, was, f.delivered, under_ran || !pass_came);
}

// The device goes away and the frame count starts over (g.m held): everything seen of this game's TAA is seen anew.
void taa12_reset()
{
    auto& t = g_taa12;
    std::lock_guard<std::mutex> l(t.m);
    t.rec.Clear();
    t.passes = {};
    t.shift = {};
    t.forecast = {};
    t.fill = {};
    t.schedule = na::taa::Schedule{4};
    t.scene_size = {};
    t.resized = false;
    t.route = {};
    t.plan = {};
    t.book = {};
    t.check = {};
    for (auto& s : t.shots) s = {};
    t.sharp = {};
    t.watch = {};
    std::fill(std::begin(t.motion), std::end(t.motion), TaaObserver12::Motion{});
    t.motion_frame = 0;
    t.motion_turns = false;
    na::sharpness::g_base.store(0, std::memory_order_relaxed);
    na::sharpness::g_listen.store(false, std::memory_order_relaxed);
    t.cam_check = {};
    t.ledger = {};
    t.notice.Reset();
    t.floor.Release(na::referee_ledger::GameTaa{1});
    t.book_changed = t.pass_known = t.off = false;
    t.frames = t.camera_frame = t.shift_state = t.seen_frames = 0;
    t.written_frame = t.under_frame = t.ready_frame = t.under_sig = t.last_qpc = t.finished_by = 0;
    t.still = t.under_missed = 0;
    g_taa12_commit = {};
    g_taa12_way.store(0, std::memory_order_relaxed);
    g_taa12_pass.store(0, std::memory_order_relaxed);
    g_taa12_early.store(false, std::memory_order_relaxed);
    g_taa12_share.store(0, std::memory_order_relaxed);
    g_taa12_foretold.store(false, std::memory_order_relaxed);
    g_taa12_quiet.store(false, std::memory_order_relaxed);
    g_taa12_frame.store(0, std::memory_order_relaxed);
    g_taa12_replaced_frame.store(0, std::memory_order_relaxed);
    g_taa12_covered_frame.store(0, std::memory_order_relaxed);
    na::observe::SetSceneCornerWanted(false);
    { std::lock_guard<std::mutex> rl(g_taa12_route_m); g_taa12_route = {}; }
}

// `camera`: this frame's own camera as read (nullptr: none), `ours`: our own sample in it. Returns why DLAA cannot take the
// pass's place on this frame (nullptr: it can, or it is not asked to).
const char* taa12_told(TaaTold12& t, uint64_t color_id, const na::camera::Matrix* camera, const double ours[2], uint32_t w, uint32_t h, bool place)
{
    using Holds = na::taa::CameraShiftCheck::Holds;
    std::lock_guard<std::mutex> l(g_taa12.m);
    const auto& r = g_taa12.route;
    t.way = taa12_way();
    if (g_taa12.camera_frame == g.frame && g_taa12.drawn[0]) { w = g_taa12.drawn[0]; h = g_taa12.drawn[1]; }
    const auto from = na::taa::TellShift(g_taa12.shift, g_taa12.forecast, g_taa12.cam_check, g.frame, camera, ours, w, h, t.game, t.held);
    t.read = na::taa::Sure(from);
    t.in_constants = from == na::taa::ShiftFrom::Constants;
    const auto holds = g_taa12.cam_check.holds();
    if (camera && t.read && t.way != na::taa::Way::None) t.other_camera = g_taa12.ledger.MotionCamera(t.game, t.held) && holds == Holds::Yes;
    if (!place && camera && t.read && t.way != na::taa::Way::None && r.game_shifts && holds == Holds::Unknown) t.other_camera = true; // whether it holds the shift is not told yet
    t.unread = !t.read && r.game_shifts && t.way != na::taa::Way::None;
    t.in_camera = camera && t.read && t.way != na::taa::Way::None && holds == Holds::Yes;
    t.by_viewport = !g_taa12.shift.FromCameras() && g_taa12.shift.numbers.place() == kTaaViewportPlace;
    t.resolved = !place && r.Writes(color_id);
    if (t.resolved) g_taa12.finished_by = r.shader;
    if (!t.in_constants && r.game_shifts && t.way != na::taa::Way::None) g_taa12.ledger.NoShift(from, g_taa12.shift.Why(g.frame));
    if (!place) return nullptr;
    if (t.unread && from == na::taa::ShiftFrom::Unknown) return na::taa::RouteLedger::kShiftUnread;
    if (camera && t.read && holds == Holds::Unknown) return na::taa::RouteLedger::kCameraUnsure;
    return nullptr;
}

// `picture` (in `state`, handed back in it) into every output of the game's temporal pass, each left in the state the pass
// writes it in. `b`: barriers not recorded yet, before and after.
void taa12_deliver(ID3D12GraphicsCommandList* l, std::vector<D3D12_RESOURCE_BARRIER>& b, const TaaPlace12& place, ID3D12Resource* picture, UINT state)
{
    if (place.listen) {
        flush(l, b);
        if (taa12_listen(l, picture, state)) return;
    }
    add(b, picture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (uint32_t k = 0; k < place.outs; ++k) addsub(b, place.out[k].resource.Get(), 0, place.out[k].state, D3D12_RESOURCE_STATE_COPY_DEST);
    flush(l, b);
    for (uint32_t k = 0; k < place.outs; ++k) {
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.Type = to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.pResource = picture;
        to.pResource = place.out[k].resource.Get();
        const D3D12_BOX box{0, 0, 0, place.w, place.h, 1};
        l->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        addsub(b, place.out[k].resource.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, place.out[k].state);
    }
    if (!place.listen && place.whole) {
        flush(l, b);
        taa12_watch(l, picture, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    add(b, picture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
}

// A render pass is about to begin in a list that drew the scene, and the scene has not been read since: the last point
// where DLAA can be recorded before a reader inside that pass (nothing but draws may run in a pass). Taken when a
// pass with this first attachment held the scene's first reader before (pass_readers), or, with DLAA in the place of the
// game's temporal pass, when the render pass writes one of its proven pictures alone: DLAA's picture then goes into that
// attachment, which keeps its contents through the start, and the render pass's first draw (the temporal pass) is left
// out. Any other shape of it gets DLAA's picture after the render pass has ended (taa12_before_pass).
void handover_before_pass(ID3D12GraphicsCommandList* l, na::observe::ShaderOperationHook::RenderPassStart& p) noexcept
{
    try {
        if (!p.n || !p.rt[0] || p.continues) return;
        if (!na::settings::EffectsReady() || !g.enabled.load(std::memory_order_relaxed) || Paused()) return;
        uint64_t depth = 0, color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&depth, &color, &requires_screen);
        if (requires_screen || !color || !depth || p.ds == depth) return; // a pass on the scene depth still draws the scene
        for (uint32_t i = 0; i < p.n; ++i) if (p.rt[i] == color) return; // a pass that draws into the scene picture
        if (taa12_holds()) {
            if (p.n != 1 || g_taa12_compute.load(std::memory_order_relaxed)) return;
            na::taa::RouteOne r;
            {
                std::lock_guard<std::mutex> rl(g_taa12_route_m);
                if (g_taa12_route.way != na::taa::Way::StandIn) return;
                r = g_taa12_route.route;
            }
            if (na::sharpness::g_listen.load(std::memory_order_relaxed)) return; // the pass is listened to: it runs
            // More pictures in turn than were seen, several parts, another input than the scene, or a cleared start: after
            // the pass.
            if (r.any_output || r.parts != 1 || !r.Writes(p.rt[0]) || !r.input_is_scene || !(r.slots & 1) || na::observe::ListPredication(l, nullptr, nullptr, nullptr) ||
                (p.access[0] != uint32_t(D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE) &&
                 p.access[0] != uint32_t(D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD))) return;
            na::observe::DrawInfo d;
            if (na::observe::ListDrawState(l, d) && d.pixel_count_active) return; // the game counts the pixels drawn: the pass has to run
            TaaPlace12 place;
            place.out[0].resource.Attach(na::observe::AcquireResource(na_object_id(p.rt[0])));
            place.out[0].id = p.rt[0];
            if (!place.out[0].resource || place.out[0].resource->GetDesc().DepthOrArraySize != 1) return;
            place.outs = 1;
            place.w = r.w;
            place.h = r.h;
            place.whole = true; // one part, as large as the picture
            place.format = r.format;
            const auto known = na::observe::ListStateSub(l, na_object_id(p.rt[0]), 0, &place.out[0].state);
            if (known == na::observe::StateLookup::Unavailable ||
                (known == na::observe::StateLookup::Known && place.out[0].state != uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET))) return;
            place.out[0].state = uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (!taa12_fire(l, &place, nullptr)) return;
            p.preserve[0] = true; // DLAA's picture is in the attachment: the pass begins on it
            t_taa12_pending = {uint64_t(na::observe::IdOf(l)), na::observe::ListRecording(l), p.rt[0], g_taa12_frame.load(std::memory_order_relaxed)};
            return;
        }
        if (!na::observe::ListRendersTo(l, color, depth)) return; // another list's scene: the list-boundary hand-over serves it
        if (!scene_unread_since_write(l, color)) return;
        const na::observe::HostWorkScope host; // our commands in the game's list are not the game's
        std::lock_guard<std::mutex> lock(g.m);
        if (g.latched || !g.device || !g.dlss_ready || g.inl_frame == g.frame || g.submitted_frame == g.frame || g.depth_samples > 1) return;
        const auto& pr = g.pass_readers;
        bool match = false;
        for (uint32_t i = 0; pr.color == color && pr.depth == depth && i < pr.n; ++i) match = match || pr.rt[i] == p.rt[0];
        if (!match || !g.inline_mode || verified_native_reader() || g.inl.valid) return;
        const uint64_t rec = na::observe::ListRecording(l);
        if (!rec) { reason("the recording that holds the render pass is not known"); return; }
        if (!na::observe::ListStateRestorable(l)) { reason("the list's state cannot be restored after DLAA here (a bundle ran)"); return; }
        ID3D12CommandList* one[1] = {l};
        if ((g.jit.valid && g.jit.applied) || !g.inline_camera_submitted) jitter_batch(one, 1);
        g.inline_sample_locked = true;
        const auto current = na::observe::ListInsertionDecision(l, color);
        PendingHistory pending;
        pending.referee_boundary = na::j2::BoundarySignature(current);
        ID3D12GraphicsCommandList* out = nullptr;
        bool touched = false;
        const uint32_t slot = g.slot;
        const bool ok = record(one, 0, depth, color, &out, pending, l, &touched);
        if (touched && !na::observe::RestoreListState(l)) {
            g.latched = true; // checked as restorable above; this cannot normally happen
            na::capture::j2::Discard(pending.capture, true);
            reason("Stopped: the game's list state could not be restored after DLAA before its render pass.");
            return;
        }
        if (!ok) { ++g.stats.inline_record_failed; na::capture::j2::Discard(pending.capture, true); return; } // record() counted why
        g.slot = (g.slot + 1) % kRing;
        g.inl.list = l;
        g.inl.rec = rec;
        g.inl.frame = g.frame;
        g.inl.slot = slot;
        g.inl.writes = current.writes;
        g.inl.color = color;
        g.inl.history = pending;
        g.inl.boundary = {color, depth, current};
        g.inl.producer = {};
        g.inl.producer_list = g.inl.producer_rec = 0;
        g.inl.dest = 0;
        g.inl.dest_writes = 0;
        g.inl.valid = true;
        g.inl_frame = g.frame;
        g.inl_redirected = false;
        ++g.stats.inline_recorded;
        static uint64_t before_pass = 0; // g.m held
        if (++before_pass <= 2 || (before_pass & (before_pass - 1)) == 0)
            na::eventlog::Emit("j2_pass_handover", "frame=%llu handovers=%llu pass_rt=%llu access=%u",
                               static_cast<unsigned long long>(g.frame), static_cast<unsigned long long>(before_pass),
                               static_cast<unsigned long long>(p.rt[0]), p.access[0]);
    } catch (...) {
    }
}

// The operation hook, after everything else it does for this operation: the game's temporal pass on its way to being
// recorded (only an operation with its pipeline gets past the first lines). True: DLAA's picture stands in for it, leave
// it out. What is to be done after it is left in t_taa12_now (taa12_after_pass).
bool taa12_before_pass(ID3D12GraphicsCommandList* l, const na::observe::ShaderCall& call) noexcept
{
    using na::taa::Way;
    if (!g_taa12_met.load(std::memory_order_relaxed)) return false;
    const uint64_t pipeline = g_taa12_pass.load(std::memory_order_relaxed);
    const TaaPending12 pending = t_taa12_pending;
    if (!pipeline && !pending.list) return false;
    try {
        const bool compute = call.kind == na::observe::ShaderKind::Dispatch;
        const uint32_t vertices = g_taa12_vertices.load(std::memory_order_relaxed);
        const bool is_pass = pipeline && compute == g_taa12_compute.load(std::memory_order_relaxed) &&
                             (compute || call.indirect || !vertices || uint64_t(call.args[0]) * uint64_t(call.args[1]) == vertices) &&
                             uint64_t(na::observe::ListPipelineId(l)) == pipeline;
        const uint64_t frame = g_taa12_frame.load(std::memory_order_relaxed);
        if (pending.list && pending.list == uint64_t(na::observe::IdOf(l))) { // another list: the delivery belongs to its own
            t_taa12_pending = {};
            if (pending.recording == na::observe::ListRecording(l) && pending.frame == frame) {
                na_object_id rt = 0, ds = 0;
                if (is_pass && !call.indirect && na::observe::ListCurrentTargets(l, &rt, &ds) && uint64_t(rt) == pending.target) {
                    std::lock_guard<std::mutex> rl(g_taa12_route_m);
                    g_taa12_route.scene_frame = g_taa12_route.parts_frame = frame;
                    ++g_taa12_route.parts;
                    g_taa12_replaced_frame.store(frame, std::memory_order_relaxed);
                    return true;
                }
                g_taa12_hook_why.store("another operation came between DLAA and the game's temporal pass: the pass wrote its own result", std::memory_order_relaxed);
                g_taa12_hook_refused.fetch_add(1, std::memory_order_relaxed);
            }
        }
        TaaPassNow12& now = t_taa12_now;
        if (now.cover && now.list == uint64_t(na::observe::IdOf(l))) {
            // The render pass that holds the temporal pass goes on: DLAA's picture, put over it at the end, would wipe out
            // what the game draws now.
            if (now.place.listen) { std::lock_guard<std::mutex> tl(g_taa12.m); g_taa12.watch.Stop(); }
            now = {};
            taa12_refuse("the game draws on after its temporal pass in the same render pass");
        }
        if (!is_pass) return false;
        now = {};
        // With nothing left to do after the pass, none of the game's pictures stay referenced: a resolution change
        // fails while anything still holds the screen's.
        struct Release { ~Release() { if (!t_taa12_now.list) t_taa12_now = {}; } } release;
        na::taa::RouteOne r;
        Way way;
        bool under_at_pass;
        {
            std::lock_guard<std::mutex> rl(g_taa12_route_m);
            r = g_taa12_route.route;
            way = g_taa12_route.way;
            under_at_pass = g_taa12_route.under_at_pass;
        }
        uint64_t depth = 0, color = 0;
        bool requires_screen = false;
        na::observe::GetLiveSelection(&depth, &color, &requires_screen);
        if (requires_screen || !color || !depth || r.shader != pipeline) return false;
        const bool holds = way >= Way::Cover;
        auto op = std::make_shared<na::observe::NativeOperation>();
        const char* why = nullptr;
        if (!na::observe::ListNativeOperation(l, compute, *op, &why, true))
            return holds && taa12_refuse("the temporal pass's bindings could not be read at its operation");
        if (op->heap_indexing) return holds && taa12_refuse("the temporal pass reaches its pictures through the whole descriptor heap: which one it writes is not known");
        taa12_writes(*op, now.writes);
        const bool its = std::any_of(now.writes.begin(), now.writes.end(),
                                     [&](const TaaWrite12& w) { return r.Writes(w.id, w.w, w.h, w.format); });
        if (!its) return false; // the same pipeline in another pass
        // The picture it blends: the scene picture, or one the game made from it.
        TaaPlace12& place = now.place;
        TaaObserver12::Motion motion[na::j2::game_motion::kCandidates]{};
        uint32_t motion_n = 0;
        for (const auto& d : op->descriptors) {
            if (!d.used || !d.resource || d.view.kind != NA_DESC_SRV) continue;
            const auto desc = d.resource->GetDesc();
            const auto& v = d.view.srv;
            if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                (d.view.explicit_view && v.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && v.Texture2D.MostDetailedMip)) continue;
            const uint64_t id = d.view.resource;
            const uint32_t format = d.view.explicit_view ? uint32_t(v.Format) : uint32_t(desc.Format);
            if (na::taa::FamilyOf(format) == na::taa::Family::Motion && motion_n < std::size(motion) &&
                std::none_of(motion, motion + motion_n, [&](const auto& m) { return m.id == id; }))
                motion[motion_n++] = {id, format};
            const bool is_scene = id == color && !r.Writes(color);
            if (is_scene) { now.scene = d.resource; now.scene_id = id; now.scene_format = format; }
            if ((is_scene && r.input_is_scene) || (r.Blends(id) && !now.input)) {
                now.input = d.resource;
                now.input_id = id;
                now.input_format = format;
                place.input_is_scene = is_scene;
            }
        }
        {
            std::lock_guard<std::mutex> tl(g_taa12.m);
            auto& t = g_taa12;
            if (t.motion_frame + 1 == frame && t.motion[0].id && motion[0].id) t.motion_turns = t.motion_turns || t.motion[0].id != motion[0].id;
            std::copy(std::begin(motion), std::end(motion), std::begin(t.motion));
            t.motion_frame = frame;
        }
        if (!now.input && now.scene) { now.input = now.scene; now.input_id = now.scene_id; now.input_format = now.scene_format; place.input_is_scene = true; }
        uint32_t part = 0;
        {
            std::lock_guard<std::mutex> rl(g_taa12_route_m);
            if (g_taa12_route.parts_frame != frame) { g_taa12_route.parts_frame = frame; g_taa12_route.parts = 0; }
            part = ++g_taa12_route.parts;
            // The game may fill the pass's reads in later (its writes are known): then it reads what it always does.
            if (!now.input && !r.input_is_scene) return false;
            g_taa12_route.scene_frame = frame;
        }
        if (now.input) place.input_is_scene = now.input_id == color && !r.Writes(color);
        if (place.input_is_scene) now.scene.Reset();
        else { place.input = now.input; place.input_id = now.input_id; }
        const bool last_part = part == r.parts;
        const auto remember = [&] {
            now.list = uint64_t(na::observe::IdOf(l));
            now.recording = na::observe::ListRecording(l);
        };
        if ((r.check || r.confirm) && last_part && now.input) {
            std::lock_guard<std::mutex> tl(g_taa12.m);
            if (now.input->GetDesc().SampleDesc.Count != 1)
                taa12_settle_pictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "it blends a multisampled picture"});
            else now.compare = g_taa12.check.Wants(r.picture_key, frame);
            if (now.compare) remember();
        }
        if (way == Way::Under) {
            // The ordinary hand-over never comes in this game: now is the last moment before the pass reads the scene.
            if (under_at_pass && place.input_is_scene && !na::observe::ListInRenderPass(l)) taa12_fire(l, nullptr, nullptr);
            return false;
        }
        if (!holds || !last_part) return false;
        const uint32_t kTarget = uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET), kUnordered = uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (uint32_t i = 0; i < 32; ++i) {
            const uint32_t k = r.SlotAt(i);
            if (k >= now.writes.size() || !(r.slots >> k & 1)) continue;
            const auto& w = now.writes[k];
            if (!w.id || !w.plain) return taa12_refuse(na::taa::RouteLedger::kPartOfResource);
            if (place.outs && (w.w != place.w || w.h != place.h || w.resource->GetDesc().Format != place.out[0].resource->GetDesc().Format)) continue;
            if (place.outs >= na::taa::PictureCheck::kMaxSlots) break;
            auto& o = place.out[place.outs];
            const uint32_t want = w.descriptor == UINT32_MAX ? kTarget : kUnordered;
            // No transition of it in this recording: it can only be in the state the pass writes it in.
            const auto known = na::observe::ListStateSub(l, na_object_id(w.id), 0, &o.state);
            if (known == na::observe::StateLookup::Unavailable || (known == na::observe::StateLookup::Known && o.state != want))
                return taa12_refuse("the state of the temporal pass's picture is not known in its recording");
            if (!place.outs) { place.w = w.w; place.h = w.h; place.format = w.format; }
            o.state = want;
            o.id = w.id;
            o.descriptor = w.descriptor;
            o.view_format = w.format;
            o.resource = w.resource;
            ++place.outs;
        }
        if (!place.outs) return taa12_refuse("the picture the temporal pass writes is not bound where it was");
        if (na::observe::ListPredication(l, nullptr, nullptr, nullptr)) return taa12_refuse("the game has its own predication set at the temporal pass");
        bool whole = true;
        if (!compute && op->viewports.size() == 1 && place.w != 0) {
            const auto& v = op->viewports[0];
            uint32_t scene_w = 0, scene_h = 0;
            if (now.input) { const auto d = now.input->GetDesc(); scene_w = uint32_t(d.Width); scene_h = d.Height; }
            whole = v.TopLeftX < 1.f && v.TopLeftY < 1.f && v.Width + 1.f > float(place.w) && v.Height + 1.f > float(place.h);
            if (!whole && (scene_w != place.w || scene_h != place.h))
                return taa12_refuse("the temporal pass writes a part of a picture of another size than the one it blends");
        }
        now.op = std::move(op);
        {
            std::lock_guard<std::mutex> tl(g_taa12.m);
            place.whole = whole;
            place.listen = whole && g_taa12.watch.Listening();
            if (!whole) g_taa12.watch.Stop(); // a part of its picture
        }
        // The game counts the pixels this pass draws, it writes more than one picture, its pictures are looked at on this
        // frame, or it is inside a render pass, where nothing of ours may run: it runs, and DLAA's picture goes over its own.
        na::observe::DrawInfo d;
        const bool counted = !compute && na::observe::ListDrawState(l, d) && d.pixel_count_active;
        if (way == Way::StandIn && now.writes.size() == 1 && !counted && !now.compare && !place.listen && !call.indirect && !na::observe::ListInRenderPass(l)) {
            if (!taa12_fire(l, &place, now.op)) return false;
            now = {}; // it is left out: there is nothing of its own to compare
            g_taa12_replaced_frame.store(frame, std::memory_order_relaxed);
            return true;
        }
        now.cover = place.cover = true;
        remember();
        return false;
    } catch (...) {
        t_taa12_now = {};
        return false;
    }
}

// After the pass was recorded, or after the render pass that holds it has ended.
void taa12_after_pass(ID3D12GraphicsCommandList* l) noexcept
{
    if (!g_taa12_met.load(std::memory_order_relaxed) || !t_taa12_now.list) return;
    try {
        if (t_taa12_now.list != uint64_t(na::observe::IdOf(l))) return;
        if (t_taa12_now.recording != na::observe::ListRecording(l)) { t_taa12_now = {}; return; }
        if (na::observe::ListInRenderPass(l)) return;
        TaaPassNow12 now = std::move(t_taa12_now);
        t_taa12_now = {};
        if (now.compare) taa12_compare(l, now); // before DLAA's picture goes over what it wrote
        if (now.cover && now.place.listen) taa12_take_made(l, now);
        const bool covered = now.cover && taa12_fire(l, &now.place, now.op);
        if (covered) g_taa12_covered_frame.store(g_taa12_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
    } catch (...) {
        t_taa12_now = {};
    }
}
} // namespace dlaa12

} // namespace na::j2
