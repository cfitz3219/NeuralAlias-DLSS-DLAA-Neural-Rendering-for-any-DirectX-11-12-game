// Watching DirectX 11 games: a game's own temporal anti-aliasing, and DLAA in its place.
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace provider11 {
bool g_taa_frame_covered = false;      // over what the pass wrote (it ran)
} // namespace provider11

namespace {
// The game's own temporal anti-aliasing, observed only (core/temporal_aa.hpp): nothing here changes what the
// game or NeuralAlias draws. In a window of consecutive traced frames, every draw that can be a pass over the screen
// (core MayBePass, DrawRun) and every dispatch of the immediate context is recorded with the pictures it reads and
// writes, every copy with its source and destination, and every other draw only by the target it writes. Deferred
// contexts are counted as unseen. The constant blocks of the scene draws (g_taa_blocks) are searched for a jittered and
// an unjittered matrix of the same camera.
std::mutex g_taa_m; // after g_mu when both are taken

na::taa::FrameRecord g_taa_rec;
na::taa::TemporalPasses g_taa_passes;
na::taa::Schedule g_taa_schedule{4};
na::taa::SceneSize g_taa_scene_size;
std::atomic<bool> g_taa_tracing{false};
uint64_t g_taa_said_key = 0;
uint32_t g_taa_said = 0;
std::vector<na::taa::MatrixSpot> g_taa_spots;
constexpr uint64_t kTaaViewportPlace = 1; // the game's scene viewport, given to the number search as if it were a buffer
uint64_t g_taa_camera_reads = 0, g_taa_camera_us = 0, g_taa_camera_us_max = 0; // the camera search's own cost
uint64_t g_taa_camera_frame = 0; // the last frame whose camera bytes were searched (g_mu)

// The constant blocks the search looks at, seen as the game writes them. Its own, not the camera search's records: that
// one may be narrowed to one buffer, asleep or off.
std::mutex g_taa_blocks_m; // a leaf: no other lock is taken while it is held

std::vector<na::taa::Block> g_taa_blocks_read; // g_mu
bool g_taa_bytes_kept = true;                  // of every buffer this frame drew with where a camera is followed
na::taa::BlockWatch::Lost g_taa_bytes_lost{};   // why not
uint64_t g_taa_lost[4] = {};                    // of the window's pictures whose shift was not read, by that reason

// DLAA working with the game's own TAA (core/temporal_aa.hpp Way: under it, over it or in its place; the game keeps its
// history and its own sample shift). No switch: engaged by itself whenever the game's sample shift is known, decided at
// Present for the next frame. All g_mu, except g_taa_way (also read by the draw hooks) and the thread_local marks.
na::taa::RouteOne g_taa_route;

na::taa::RoutePlan g_taa_plan;
na::taa::PictureBook g_taa_book;       // what the pictures of the game's temporal passes were found to hold
na::taa::CameraShiftCheck g_taa_cam_check;
uint64_t g_taa_finished_by = 0;        // the pass whose own output DLAA was given (SampleAsk::finished), until another is found
uint64_t g_taa_shift_state = 0;        // what was known of the game's shift when the route was chosen: chosen again when that changes
bool g_taa_pass_known = false;         // the last window saw a pass that blends the game's frames
bool g_taa_off = false;                // DLAA is switched off, and all of this rests (TaaRest)
na::taa::RouteNotice g_taa_notice;     // the two pop-ups, the same as DX12's
na::taa::RefereeFloor g_taa_floor;     // taking the pass's place is a change of the picture: the Referee allows, keeps or takes it back
bool g_taa_book_changed = false;       // a comparison was settled: the route is chosen again at Present
std::atomic<bool> g_taa_replaced{false}; // the pass was left out (set at the operation itself, read at Present)
uint64_t g_taa_last_qpc = 0; // the last present, for the real frame interval (the five-FPS limit)

// g_mu held, this frame: the operations of the pass seen so far, and whether the scene was handed over at it. A frame
// with neither delivery nor refusal says which of these it lacked (the window line's last_no_handover).
uint32_t g_taa_parts_seen = 0;

bool g_taa_pass_read = false, g_taa_pass_fired = false;

// Small boxes of the game's pictures on their way back from the graphics card (core/temporal_aa_pictures.hpp): of a
// temporal pass, to see that it holds the picture, or of the scene picture, to measure how far it moved. Only while there
// is something to find out; read when ready, never waited for.
struct TaaBoxes {
    ComPtr<ID3D11Texture2D> copy;
    DXGI_FORMAT made = DXGI_FORMAT_UNKNOWN;
    uint32_t format = 0, w = 0, h = 0; // of the picture; w 0: not taken
};

struct TaaShot {
    enum class Of : uint8_t { Nothing, Pass, Scene } of = Of::Nothing;
    uint64_t frame = 0, key = 0;
    double ours[2] = {0, 0};
    uint64_t doubt = 0; // sharpness: Doubt before it was taken
    TaaBoxes input, scene, out[na::taa::PictureCheck::kMaxSlots];
};

std::array<TaaShot, 8> g_taa_shots;
TaaShot g_taa_sharp; // apart: how sharp the pass's picture is
na::taa::SharpnessWatch g_taa_watch;
std::array<ComPtr<ID3D11Texture2D>, na::taa::PictureCheck::kMaxSlots> g_taa_kept; // the pass's own pictures while it is listened to
na::taa::PictureCheck g_taa_check;
// The motion picture the game's temporal pass reads, kept from picture to picture: a hand-over before the pass uses the one
// the last pass read, which the game has written again by then.
struct TaaMotion {
    ComPtr<ID3D11Resource> picture;
    uint32_t view_format = 0, seat = 0;
    uint64_t shader = 0;
    bool in_turn = false; // the pass read another one the picture before: which one is written next is not known before it
};
TaaMotion g_taa_motion; // g_mu

uint64_t TaaShaderId(ID3D11DeviceChild* shader)
{
    // Pointer and lifetime id together: a shader created at a freed shader's address is another shader.
    return shader ? (reinterpret_cast<uint64_t>(shader) ^ (IncarnationOf(shader) << 40)) : 0;
}

// How many unordered views compute can bind on `c`'s device (64 from feature level 11.1, else 8).
UINT TaaUavSlots(ID3D11DeviceContext* c)
{
    ComPtr<ID3D11Device> d;
    c->GetDevice(&d);
    return d && d->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
}

na::taa::Surface TaaSurface(ID3D11Resource* r, uint32_t view_format, char binding)
{
    na::taa::Surface s;
    if (!r) return s;
    const ResourceInfo i = InfoOf(r, false);
    s.id = uint64_t(IdOf(r));
    s.w = i.width;
    s.h = i.height;
    s.format = view_format ? view_format : i.format;
    s.binding = binding;
    return s;
}

na::taa::Surface TaaSurface(ID3D11ShaderResourceView* v)
{
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    v->GetDesc(&d);
    const auto s = TaaSurface(r, uint32_t(d.Format), 's');
    if (r) r->Release();
    return s;
}

na::taa::Surface TaaSurface(ID3D11RenderTargetView* v)
{
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    v->GetDesc(&d);
    const auto s = TaaSurface(r, uint32_t(d.Format), 'r');
    if (r) r->Release();
    return s;
}

na::taa::Surface TaaSurface(ID3D11UnorderedAccessView* v)
{
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
    v->GetDesc(&d);
    const auto s = TaaSurface(r, uint32_t(d.Format), 'u');
    if (r) r->Release();
    return s;
}

void TaaWrites(ID3D11DeviceContext* c, Ctx* x, bool compute, std::vector<TaaBound>& out)
{
    out.clear();
    const auto unordered = [&](ID3D11UnorderedAccessView* v) {
        if (!v) return;
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        v->GetDesc(&d);
        TaaBound b;
        if (d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D) {
            b.surface = TaaSurface(v);
            v->GetResource(&b.resource);
            b.plain = d.Texture2D.MipSlice == 0 && InfoOf(b.resource.Get(), false).samples == 1;
        }
        out.push_back(std::move(b));
        v->Release();
    };
    if (compute) {
        ID3D11UnorderedAccessView* uav[D3D11_1_UAV_SLOT_COUNT] = {};
        c->CSGetUnorderedAccessViews(0, TaaUavSlots(c), uav);
        for (auto* v : uav) unordered(v);
        return;
    }
    ID3D11RenderTargetView* rtv[8] = {};
    O(c, x).om_get_rt(c, 8, rtv, nullptr); // the real call: the game-facing one gives back world bindings
    for (auto* v : rtv) {
        if (!v) continue;
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        v->GetDesc(&d);
        TaaBound b;
        b.surface = TaaSurface(v);
        v->GetResource(&b.resource);
        b.plain = d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice == 0 && InfoOf(b.resource.Get(), false).samples == 1;
        out.push_back(std::move(b));
        v->Release();
    }
    ID3D11UnorderedAccessView* uav[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uav);
    for (auto* v : uav) unordered(v);
}

void TaaRecordWrites(ID3D11DeviceContext* c, Ctx* x, bool compute) // g_taa_m held, inside a begun operation
{
    static thread_local std::vector<TaaBound> writes;
    TaaWrites(c, x, compute, writes);
    for (const auto& w : writes) {
        if (w.surface.id) g_taa_rec.Write(w.surface); // pictures as pictures
        else g_taa_rec.OtherWrites(1);                // buffers only counted
    }
    writes.clear();
}

uint64_t TaaContext(const Ctx* x) { return x->deferred ? reinterpret_cast<uintptr_t>(x) : 0; }

// Whether the next draw of the scene on this context is one that is looked at (TaaBlocksAtDraw).
bool TaaNextSampled(const Ctx* x)
{
    return x->taa_looks.Next(g_exact_frame.load(std::memory_order_relaxed));
}

// The range bound at slot `s` of a buffer the game fills bit by bit, read now: later in the frame it may hold something
// else. Once for as long as the same range stays bound.
na::taa::Block::Bytes TaaRangeAtDraw(ID3D11DeviceContext* c, Ctx* x, int s, uint32_t frame)
{
    const Id id = x->cb[s];
    const uint32_t first = x->cb_first[s], count = x->cb_num[s];
    if (!count || x->taa_mapped.count(id) || x->mapped.count(id)) return {};
    const auto ring = std::find_if(x->taa_rings.begin(), x->taa_rings.end(), [&](const Ctx::TaaRing& k) { return k.id == id; });
    if (ring == x->taa_rings.end() || (uint64_t(first) + count) * 16 > ring->size) return {};
    Ctx::TaaRange& k = x->taa_ranges[s];
    if (k.bytes && k.id == id && k.first == first && k.count == count && k.epoch == ring->epoch && k.frame == frame) return k.bytes;
    k = {id, first, count, ring->epoch, frame, {}};
    auto* buffer = reinterpret_cast<ID3D11Buffer*>(id); // bound on this context now, so alive
    Inside in;
    D3D11_BUFFER_DESC d{};
    buffer->GetDesc(&d); // the object at this address must still be the buffer the game mapped
    D3D11_MAPPED_SUBRESOURCE m{};
    if (d.Usage != D3D11_USAGE_DYNAMIC || !(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || d.ByteWidth != ring->size ||
        FAILED(O(c, x).map(c, buffer, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)) || !m.pData) {
        x->taa_rings.erase(ring); // not until the game maps it this way again
        return {};
    }
    const auto* from = static_cast<const uint8_t*>(m.pData) + size_t(first) * 16;
    k.bytes = std::make_shared<const std::vector<uint8_t>>(from, from + std::min<size_t>(size_t(count) * 16, na::taa::GameNumbers::kMaxBytes));
    O(c, x).unmap(c, buffer, 0);
    return k.bytes;
}

// The game's shift for `frame` from the constant blocks this frame's scene draws used so far (g_mu held). Once per
// frame: at the hand-over, or at Present when there was none.
void TaaCamera(uint64_t frame)
{
    if (g_taa_camera_frame == frame || g_eval_paused.load(std::memory_order_relaxed)) return;
    g_taa_camera_frame = frame;
    const Selection& sel = g_model.Current();
    // Its shift is a share of the part of the picture the scene is drawn in (dynamic resolution), and DLSS counts pixels.
    const uint32_t w = g_scene_vp_w >= 1.f ? static_cast<uint32_t>(g_scene_vp_w + 0.5f) : sel.color_info.width;
    const uint32_t h = g_scene_vp_h >= 1.f ? static_cast<uint32_t>(g_scene_vp_h + 0.5f) : sel.color_info.height;
    if (!w || !h) return;
    if (!g_taa_shift.WantAny(frame)) { g_taa_shift.Settle(frame); return; }
    LARGE_INTEGER t0{}, t1{}, hz{};
    QueryPerformanceCounter(&t0);
    g_taa_spots.clear();
    bool whole = false;
    {
        std::lock_guard<std::mutex> l(g_taa_blocks_m);
        g_taa_blocks.Blocks(g_taa_blocks_read);
        g_taa_bytes_kept = !g_taa_blocks.Unheld();
        g_taa_bytes_lost = g_taa_blocks.WhyUnheld();
        whole = g_taa_blocks.Whole();
    }
    for (const auto& b : g_taa_blocks_read) {
        const uint8_t* bytes = b.bytes->data() + b.offset;
        if (!b.other && g_taa_shift.numbers.WantPlace(b.place, frame)) g_taa_shift.numbers.Constants(frame, b.place, bytes, b.size, w, h);
        if (g_taa_shift.cameras.WantPlace(b.place, frame)) na::taa::FindSpots(bytes, std::min<size_t>(b.size, na::taa::GameNumbers::kMaxBytes), b.place, g_taa_spots, b.weight);
    }
    g_taa_blocks_read.clear(); // the bytes are the game's; none are held for longer than this
    {   // A game may also move its viewport itself by a part of a pixel.
        const float corner[2] = {g_scene_vp_x, g_scene_vp_y};
        if (g_taa_shift.numbers.WantPlace(kTaaViewportPlace, frame)) g_taa_shift.numbers.Constants(frame, kTaaViewportPlace, corner, sizeof corner, w, h);
    }
    // Our own shift is in the game's matrices only on the matrix route (JitterUpload rewrites the camera upload).
    const bool ours = g_jitter_active && g_jitter_written && !g_vpj_route.load(std::memory_order_relaxed);
    na::taa::ReadShift(g_taa_shift, g_taa_forecast, frame, g_taa_spots, w, h, ours, ours ? g_jitter.x_pixels : 0.0, ours ? g_jitter.y_pixels : 0.0, whole);
    char text[320];
    if (g_taa_forecast.Say(text, sizeof text)) na::eventlog::Emit("taa_pattern", "api=dx11 frame=%llu %s", static_cast<unsigned long long>(frame), text);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&hz);
    if (hz.QuadPart > 0) {
        const uint64_t us = uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / hz.QuadPart);
        g_taa_camera_us += us;
        g_taa_camera_us_max = std::max(g_taa_camera_us_max, us);
        ++g_taa_camera_reads;
    }
}

// What the pictures of a temporal pass hold is known: the route is chosen again at the present (g_mu held).
void TaaSettlePictures(uint64_t key, const na::taa::PictureAnswer& a)
{
    if (g_taa_book.Set(key, a, g_taa_frame)) g_taa_book_changed = true;
    na::eventlog::Emit("taa_pictures", "api=dx11 frame=%llu pass=%llu pictures=%s slots=%x frames=%u middle_difference=%.3f why=\"%s\"",
                       static_cast<unsigned long long>(g_taa_frame), static_cast<unsigned long long>(g_taa_route.shader),
                       a.kind == na::taa::PictureAnswer::Kind::Same ? "same" : "different", a.slots, g_taa_check.samples(), g_taa_check.last().median, a.why);
}

// The boxes of one picture to CPU-readable memory (our own calls: under Inside).
bool TaaTakeBoxes(ID3D11DeviceContext* c, ID3D11Resource* r, uint32_t view_format, TaaBoxes& b)
{
    b.w = b.h = 0;
    ComPtr<ID3D11Texture2D> picture;
    if (!c || !r || FAILED(r->QueryInterface(IID_PPV_ARGS(&picture)))) return false;
    D3D11_TEXTURE2D_DESC d{};
    picture->GetDesc(&d);
    if (d.SampleDesc.Count != 1 || !na::taa::TexelBytes(view_format) || !na::taa::PicturesFit(d.Width, d.Height)) return false;
    ComPtr<ID3D11Device> device, owner;
    c->GetDevice(&device);
    if (b.copy) b.copy->GetDevice(&owner);
    if (!b.copy || b.made != d.Format || owner.Get() != device.Get()) {
        D3D11_TEXTURE2D_DESC atlas{};
        atlas.Width = na::taa::kAtlasW;
        atlas.Height = na::taa::kAtlasH;
        atlas.MipLevels = atlas.ArraySize = atlas.SampleDesc.Count = 1;
        atlas.Format = d.Format;
        atlas.Usage = D3D11_USAGE_STAGING;
        atlas.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        b.copy.Reset();
        if (FAILED(device->CreateTexture2D(&atlas, nullptr, &b.copy))) return false;
        b.made = d.Format;
    }
    for (uint32_t i = 0; i < na::taa::kBoxes; ++i) {
        const auto p = na::taa::PlaceOf(i, d.Width, d.Height);
        const D3D11_BOX box{p.x, p.y, 0, p.x + na::taa::kBoxSize, p.y + na::taa::kBoxSize, 1};
        c->CopySubresourceRegion(b.copy.Get(), 0, p.ax, p.ay, 0, r, 0, &box);
    }
    b.format = view_format;
    b.w = d.Width;
    b.h = d.Height;
    return true;
}

TaaShot* TaaFreeShot()
{
    for (auto& s : g_taa_shots) if (s.of == TaaShot::Of::Nothing) return &s;
    return nullptr;
}

// The pictures of a shot: input, scene, the outputs (an empty one was not taken). Under Inside.
struct TaaArrived {
    na::taa::Boxes read[2 + na::taa::PictureCheck::kMaxSlots];
    bool waiting = false, lost = false;
};
void TaaRead(TaaShot& s, TaaArrived& a)
{
    ComPtr<ID3D11DeviceContext> c;
    TaaBoxes* const all[] = {&s.input, &s.scene, &s.out[0], &s.out[1], &s.out[2], &s.out[3]};
    static_assert(na::taa::PictureCheck::kMaxSlots == 4);
    for (size_t i = 0; i < 6; ++i) {
        if (!all[i]->w) continue;
        if (!c) {
            ComPtr<ID3D11Device> device;
            all[i]->copy->GetDevice(&device);
            device->GetImmediateContext(&c);
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = c->Map(all[i]->copy.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) { a.waiting = true; return; }
        if (FAILED(hr)) { a.lost = true; return; }
        if (!na::taa::ReadBoxes(a.read[i], m.pData, m.RowPitch, all[i]->format, all[i]->w, all[i]->h)) a.lost = true;
        c->Unmap(all[i]->copy.Get(), 0);
    }
}
void TaaDrop(TaaShot& s)
{
    s.of = TaaShot::Of::Nothing;
    s.input.w = s.input.h = s.scene.w = s.scene.h = 0;
    for (auto& o : s.out) o.w = o.h = 0;
}

// At present: how sharp the game's temporal pass made its picture, beside ours (core/taa_sharpness.hpp; g_mu held).
void TaaReadSharpness()
{
    TaaShot& s = g_taa_sharp;
    if (s.of == TaaShot::Of::Nothing) return;
    Inside own;
    TaaArrived a;
    TaaRead(s, a);
    if (a.waiting && g_taa_frame < s.frame + 120) return;
    if (a.waiting || a.lost || !a.read[0].ok()) g_taa_watch.Lost();
    else {
        const na::taa::Boxes* made[na::taa::PictureCheck::kMaxSlots] = {};
        for (size_t k = 0; k < std::size(made); ++k) if (a.read[2 + k].ok()) made[k] = &a.read[2 + k];
        if (g_taa_watch.Answer(s.key, s.doubt, sharpness::g_doubt.load(std::memory_order_relaxed), a.read[0], made, std::size(made)))
            na::eventlog::Emit("taa_sharpness", "api=dx11 frame=%llu pass=%llu strength=%u game_adds=%.3f boxes=%u",
                               static_cast<unsigned long long>(g_taa_frame), static_cast<unsigned long long>(s.key), g_taa_watch.Base(),
                               g_taa_watch.last().game_adds, g_taa_watch.last().boxes);
    }
    TaaDrop(s);
}

// At present: what has arrived, oldest first (g_mu held).
void TaaReadShots()
{
    using Of = TaaShot::Of;
    if (std::none_of(g_taa_shots.begin(), g_taa_shots.end(), [](const TaaShot& s) { return s.of != Of::Nothing; })) return;
    Inside own;
    for (;;) {
        TaaShot* s = nullptr;
        for (auto& x : g_taa_shots) if (x.of != Of::Nothing && (!s || x.frame < s->frame)) s = &x;
        if (!s) return;
        TaaArrived arrived;
        TaaRead(*s, arrived);
        auto& read = arrived.read;
        const bool waiting = arrived.waiting, lost = arrived.lost;
        if (waiting && g_taa_frame < s->frame + 120) return;
        if (s->of == Of::Scene) {
            if (lost || waiting || !read[1].ok()) g_taa_shift.numbers.Lost(s->frame);
            else g_taa_shift.numbers.Picture(s->frame, std::move(read[1]), s->ours[0], s->ours[1]);
        } else if (lost || waiting || !read[0].ok()) g_taa_check.Lost();
        else {
            const na::taa::Boxes* outs[na::taa::PictureCheck::kMaxSlots] = {};
            for (uint32_t k = 0; k < na::taa::PictureCheck::kMaxSlots; ++k) if (read[2 + k].ok()) outs[k] = &read[2 + k];
            na::taa::PictureAnswer a;
            if (g_taa_check.Add(s->key, read[0], outs, na::taa::PictureCheck::kMaxSlots, read[1].ok() ? &read[1] : nullptr, a))
                TaaSettlePictures(s->key, a);
        }
        TaaDrop(*s);
    }
}

// What of ours could still be in the game's calls: resting must not leave it there. Caller holds g_mu.
const char* RestBlocker()
{
    if (g_comparison_epoch.load(std::memory_order_acquire)) return "a before/after comparison is running";
    if (SamplerPolicyKey()) return "texture sampling is still changed";
    if (MaterialTexturesReplaced()) return "material textures are replaced";
    if (g_world_level.load(std::memory_order_relaxed)) return "the world is drawn small";
    if (g_coarse.load(std::memory_order_relaxed) || g_coarse_open.load(std::memory_order_relaxed)) return "the scene is shaded in blocks";
    if (game_msaa::InForce()) return "the game's own anti-aliasing is held off";
    if (g_visibility_tagged.load(std::memory_order_relaxed)) return "visibility answers are being corrected";
    if (hud_free::CapturingSceneDraws()) return "a capture is running";
    if (g_one_any.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> one(g_one_m);
        if (!g_one.empty()) return "a multisampled picture still has one drawn sample";
    }
    for (const auto& entry : g_ctx) { // the immediate context: this thread's
        const auto& x = *entry.second;
        if (!x.game || x.deferred || x.gen != g_device_gen.load(std::memory_order_relaxed)) continue;
        if (x.vpj_applied || x.coarse_rate || x.centred || x.one_samples || x.world || x.world_bound.on || !x.open_checks.empty())
            return "our own state is still bound";
    }
    return nullptr;
}

// How sharp the pass makes its picture: whether the next frame is one of listening (g_mu held).
void TaaListen(uint64_t frame, uint64_t pass, bool covering)
{
    g_taa_watch.Frame(frame, pass, sharpness::g_doubt.load(std::memory_order_relaxed), covering);
    const bool listening = g_taa_watch.Listening();
    // Before the pass, or without it, the game's TAA sharpens the picture itself.
    sharpness::g_base.store(covering ? g_taa_watch.Base() : 0u, std::memory_order_relaxed);
    sharpness::g_listen.store(listening, std::memory_order_relaxed);
    if (!listening) g_taa_kept = {};
    if (g_taa_watch.Turned())
        na::eventlog::Emit("taa_sharpness", "api=dx11 frame=%llu pass=%llu listening=%d known=%d strength=%u",
                           static_cast<unsigned long long>(frame), static_cast<unsigned long long>(pass), int(listening), int(g_taa_watch.Known()), g_taa_watch.Base());
}

// How DLAA works with the game's TAA on the next frame (g_mu held): the same questions as on DX12 (RouteLedger::Decide).
// Our own sample follows from the frame after.
// `delivered`: DLAA did so on the frame that just ended (for the pop-ups).
void TaaEngage(uint64_t frame, bool delivered)
{
    using na::taa::Way;
    na::taa::EngageAsk a;
    a.dlaa_on = !g_taa_off;
    a.shift_live = g_taa_shift.Live();
    a.shift_quiet = g_taa_shift.Quiet();
    a.shift_stands = g_taa_shift.Stands();
    a.dlaa_ready = g_taa_dlaa_frame && frame < g_taa_dlaa_frame + 120;
    const Way was = Way(g_taa_way.load(std::memory_order_relaxed));
    g_taa_plan = g_taa_floor.Ask(g_taa_ledger.Decide(a, g_taa_route, frame), g_taa_route, delivered && was >= Way::Cover, referee_ledger::GameTaa{0});
    const Way way = g_taa_plan.way;
    const auto& r = g_taa_route;
    if (g_taa_ledger.Settle(g_taa_plan, was, r))
        na::eventlog::Emit("taa_route", "api=dx11 frame=%llu way=%s why=\"%s\" shader=%llu %s outputs=%u{%llu,%llu,%llu,%llu}%s slots=%x parts=%u in=%ux%u/%u out=%ux%u/%u role=%u camera_holds_shift=%d",
                           static_cast<unsigned long long>(frame), way == Way::None ? "none" : na::taa::WayName(way), g_taa_plan.why ? g_taa_plan.why : "",
                           static_cast<unsigned long long>(r.shader), r.compute ? "cs" : "draw", r.output_count,
                           static_cast<unsigned long long>(r.outputs[0]), static_cast<unsigned long long>(r.outputs[1]),
                           static_cast<unsigned long long>(r.outputs[2]), static_cast<unsigned long long>(r.outputs[3]), r.any_output ? "+" : "",
                           r.slots, r.parts, r.in_w, r.in_h, r.in_format, r.w, r.h, r.format, unsigned(r.role), int(g_taa_cam_check.holds()));
    g_taa_way.store(uint8_t(way), std::memory_order_relaxed);
    TaaListen(frame, r.shader, way >= Way::Cover);
    // The pass is met at its own operation while there is something to do there.
    const uint64_t pass = r.shader && a.dlaa_on && (way != Way::None || r.check) ? r.shader : 0;
    g_taa_pass_ps.store(r.compute ? 0 : pass, std::memory_order_relaxed);
    g_taa_pass_cs.store(r.compute ? pass : 0, std::memory_order_relaxed);
    const uint32_t cycle = std::min(g_taa_forecast.cycle() ? g_taa_forecast.cycle() : g_taa_shift.GetReport().cycle, 0xffffu);
    g_taa_share.store(uint32_t(way) | uint32_t(r.game_shifts) << 8 | uint32_t(r.shader && r.shader == g_taa_finished_by) << 9 | cycle << 16, std::memory_order_relaxed);
    switch (g_taa_notice.Frame(way != Way::None, delivered, r.asked_before ? 0 : r.shader, a.dlaa_ready && !r.check)) {
    case na::taa::RouteNotice::Event::Adjusting:
        na::notice::Post(na::taa::kNoticeAdjusting, na::notice::kMaxMs);
        na::eventlog::Emit("taa_notice", "api=dx11 frame=%llu posted=adjusting shader=%llu", static_cast<unsigned long long>(frame),
                           static_cast<unsigned long long>(r.shader));
        break;
    case na::taa::RouteNotice::Event::Successful:
        na::notice::Post(na::taa::kNoticeSuccessful, 3000);
        na::eventlog::Emit("taa_notice", "api=dx11 frame=%llu posted=successful way=%s delivered_in_a_row=%u", static_cast<unsigned long long>(frame),
                           na::taa::WayName(way), na::taa::kNoticeDelivered);
        break;
    case na::taa::RouteNotice::Event::Ended:
        na::notice::End();
        na::eventlog::Emit("taa_notice", "api=dx11 frame=%llu ended why=\"%s\"", static_cast<unsigned long long>(frame),
                           g_taa_plan.why && g_taa_plan.why[0] ? g_taa_plan.why : "DLAA let go of the game's temporal pass");
        break;
    default:
        break;
    }
}

// End of a frame with DLAA switched off (in the menu, or for the Loupe's picture without it; g_mu held): the game runs as
// it is, and nothing is searched, traced or left out. What was learned stays for when DLAA is on again.
void TaaRest(uint64_t done)
{
    g_taa_frame = done;
    TaaReadShots();
    TaaReadSharpness();
    if (g_taa_tracing.exchange(false, std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> l(g_taa_m);
        g_taa_rec.Clear();
    }
    g_taa_schedule.Rest(done);
    g_taa_frame_written = g_taa_frame_covered = g_taa_frame_under = g_taa_scene_ready = false;
    g_taa_pass_read = g_taa_pass_fired = false;
    g_taa_parts_seen = 0;
    g_taa_replaced.store(false, std::memory_order_relaxed);
    g_taa_last_qpc = 0;
    if (g_taa_off) return;
    g_taa_off = true;
    g_taa_motion = {};
    {
        std::lock_guard<std::mutex> bl(g_taa_blocks_m);
        g_taa_blocks.Rest();
    }
    TaaEngage(done, false);
}
} // namespace

namespace provider11 {
// `vertices` 0: an indirect draw, whose size is unknown.
void TaaDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices)
{
    if (!x || !g_taa_tracing.load(std::memory_order_relaxed)) return;
    using Take = na::taa::DrawRun::Take;
    const Take take = x->taa_run.Draw({g_exact_frame.load(std::memory_order_relaxed), 0, 0, uint64_t(x->rt0), uint64_t(x->depth), x->rt_count},
                                      na::taa::MayBePass(vertices, x->depth && x->depth_test));
    if (take == Take::Skip || (x->deferred && take == Take::Target)) return;
    std::lock_guard<std::mutex> l(g_taa_m);
    if (!g_taa_tracing.load(std::memory_order_relaxed)) return;
    if (x->deferred) { ++g_taa_rec.unseen; return; }
    if (take == Take::Target) {
        na::taa::Surface t;
        t.id = uint64_t(x->rt0);
        g_taa_rec.TargetWritten(t);
        return;
    }
    ID3D11PixelShader* ps = nullptr;
    c->PSGetShader(&ps, nullptr, nullptr);
    const uint64_t shader = TaaShaderId(ps);
    if (ps) ps->Release();
    if (!g_taa_rec.Begin(na::taa::OpKind::Draw, shader, SceneHanded())) return;
    g_taa_rec.Vertices(vertices);
    ID3D11ShaderResourceView* srv[32] = {};
    c->PSGetShaderResources(0, 32, srv);
    for (auto* v : srv)
        if (v) { g_taa_rec.Read(TaaSurface(v)); v->Release(); }
    TaaRecordWrites(c, x, false);
}

void TaaDispatch(ID3D11DeviceContext* c)
{
    if (!g_taa_tracing.load(std::memory_order_relaxed) || t_inside) return;
    Ctx* x = Get(c);
    if (!x) return;
    x->taa_run.End();
    std::lock_guard<std::mutex> l(g_taa_m);
    if (!g_taa_tracing.load(std::memory_order_relaxed)) return;
    if (x->deferred) { ++g_taa_rec.unseen; return; }
    ID3D11ComputeShader* cs = nullptr;
    c->CSGetShader(&cs, nullptr, nullptr);
    const uint64_t shader = TaaShaderId(cs);
    if (cs) cs->Release();
    if (!g_taa_rec.Begin(na::taa::OpKind::Dispatch, shader, SceneHanded())) return;
    ID3D11ShaderResourceView* srv[32] = {};
    c->CSGetShaderResources(0, 32, srv);
    for (auto* v : srv)
        if (v) { g_taa_rec.Read(TaaSurface(v)); v->Release(); }
    TaaRecordWrites(c, x, true);
}

void TaaCopy(Ctx* x, ID3D11Resource* dst, ID3D11Resource* src)
{
    if (!x || t_inside || !g_taa_tracing.load(std::memory_order_relaxed)) return;
    x->taa_run.End();
    std::lock_guard<std::mutex> l(g_taa_m);
    if (!g_taa_tracing.load(std::memory_order_relaxed)) return;
    if (x->deferred) { ++g_taa_rec.unseen; return; }
    if (!g_taa_rec.Begin(na::taa::OpKind::Copy, 0, SceneHanded())) return;
    g_taa_rec.Read(TaaSurface(src, 0, 'c'));
    g_taa_rec.Write(TaaSurface(dst, 0, 'c'));
}

// The game maps a buffer: noted when the search wants to see what it writes. Mapped without overwriting, it fills the
// buffer bit by bit: the range a draw uses is then read at the draw.
void TaaMap(Ctx* x, ID3D11Resource* r, D3D11_MAP type, void* data)
{
    const Id id = IdOf(r);
    UINT size = 0;
    if (type == D3D11_MAP_READ || !data || !g_taa_blocks.MayKeep(id) || !IsConstantBuffer(r, &size)) {
        if (!x->taa_mapped.empty()) x->taa_mapped.erase(id);
        return;
    }
    const bool adds = type == D3D11_MAP_WRITE_NO_OVERWRITE;
    x->taa_mapped.put(id, adds ? nullptr : data, size);
    auto ring = std::find_if(x->taa_rings.begin(), x->taa_rings.end(), [&](const Ctx::TaaRing& k) { return k.id == id; });
    if (ring == x->taa_rings.end()) {
        if (!adds) return;
        if (x->taa_rings.size() >= 16) x->taa_rings.clear();
        ring = x->taa_rings.insert(x->taa_rings.end(), Ctx::TaaRing{id, size, 0});
    }
    ring->size = size;
    if (!adds) ++ring->epoch; // what was in it is gone
}

// Before the unmap reaches the driver, after our own shift went in: what the game wrote.
void TaaUnmap(Ctx* x, Id id)
{
    const auto* m = x->taa_mapped.find(id);
    if (!m) return;
    x->taa_looks.Changed();
    if (m->data) {
        std::lock_guard<std::mutex> l(g_taa_blocks_m);
        g_taa_blocks.Upload(TaaContext(x), id, m->data, m->size, TaaNextSampled(x));
    }
    x->taa_mapped.erase(id);
}

// The game updates a buffer from its own memory, whole or a part of it.
void TaaUpdate(Ctx* x, ID3D11Resource* r, const D3D11_BOX* box, const void* src)
{
    if (!x || !r || !src || !g_taa_blocks.On()) return;
    const Id id = IdOf(r);
    UINT size = 0;
    if (!g_taa_blocks.MayKeep(id) || !IsConstantBuffer(r, &size)) return;
    const UINT from = box ? std::min(box->left, size) : 0, to = box ? std::min(box->right, size) : size;
    if (from >= to) return;
    x->taa_looks.Changed();
    std::lock_guard<std::mutex> l(g_taa_blocks_m);
    g_taa_blocks.Upload(TaaContext(x), id, src, to - from, TaaNextSampled(x), from);
}

// A draw of the scene, on the frames the search looks at: which constant buffers it has bound (a few draws of a frame
// tell: a camera's is bound for nearly all of them).
void TaaBlocksAtDraw(ID3D11DeviceContext* c, Ctx* x)
{
    const uint32_t frame = g_exact_frame.load(std::memory_order_relaxed);
    bool missed;
    const uint32_t stands_for = x->taa_looks.Draw(frame, missed);
    if (!stands_for) {
        if (missed) g_taa_blocks.Missed();
        return;
    }
    const uint64_t wanted = g_taa_blocks.Slots();
    const bool reading = g_taa_blocks.Reading();
    na::taa::BlockWatch::Bind binds[kCbBindSlots];
    static_assert(kCbBindSlots <= 64);
    size_t n = 0;
    for (int s = 0; s < kCbBindSlots; ++s) {
        if (!x->cb[s] || !(wanted >> s & 1)) continue;
        auto& b = binds[n++];
        b.buffer = uint64_t(x->cb[s]);
        b.slot = uint32_t(s);
        b.first = x->cb_first[s];
        b.count = x->cb_num[s];
        if (reading) b.exact = TaaRangeAtDraw(c, x, s, frame);
    }
    if (!n) return;
    std::lock_guard<std::mutex> l(g_taa_blocks_m);
    g_taa_blocks.Draw(TaaContext(x), binds, n, stands_for);
}

// The scene picture as the game drew it, before DLAA, on the frames its movement is measured on (g_mu held).
void TaaSceneBoxes(ID3D11DeviceContext* c, ID3D11Resource* color, const TextureFacts& facts, const RasterFacts& raster)
{
    const uint64_t frame = g_taa_frame + 1;
    if (!g_taa_shift.numbers.Measuring(frame)) return;
    TaaShot* s = facts.mip || facts.array_slice ? nullptr : TaaFreeShot();
    Inside own;
    if (!s || !TaaTakeBoxes(c, color, facts.view_format, s->scene)) { g_taa_shift.numbers.Lost(frame); return; }
    s->of = TaaShot::Of::Scene;
    s->frame = frame;
    s->ours[0] = raster.applied ? raster.jitter_px[0] : 0.0;
    s->ours[1] = raster.applied ? raster.jitter_px[1] : 0.0;
}

// The game's own TAA at the hand-over (g_mu held). Every frame with a camera also tells the camera check whether the
// camera the motion path reads holds the game's shift. On an engaged frame `f` is told the whole of the sample shift that
// is in the picture, the game's with what there is of ours, and at the game's temporal pass (t_taa_place) the picture that
// pass blends and the one it writes. Returns why not (nullptr: this frame is handed over that way).
const char* TaaAtFire(SceneFrame& f, const CameraPick* cam, bool cam_kept) // cam_kept: from a picture before
{
    using na::taa::Way;
    const uint64_t frame = g_taa_frame + 1;
    TaaCamera(frame);
    double shift[2] = {0, 0}, ours[2] = {0, 0}, held[2] = {0, 0};
    // The camera's matrix as read holds our own sample only on the matrix route, when it was written this frame.
    if (g_jitter_written && !g_vpj_route.load(std::memory_order_relaxed)) { ours[0] = g_jitter.x_pixels; ours[1] = g_jitter.y_pixels; }
    const auto from = na::taa::TellShift(g_taa_shift, g_taa_forecast, g_taa_cam_check, frame, cam ? &cam->vp : nullptr, ours,
                                         f.color.active_w, f.color.active_h, shift, held, !cam_kept);
    const bool known = na::taa::Sure(from); // `shift` is what the game drew this picture with
    const Way way = Way(g_taa_way.load(std::memory_order_relaxed));
    if (way == Way::None) return "not engaged";
    const TaaPlace* const place = t_taa_place;
    if (!place && way != Way::Under) return "the scene was handed over before the game's temporal pass";
    if (place && way == Way::Under) return "the way changed";
    // Really drawn small on this frame (as on DX12), not merely a level asked for: the levels are shown in other ways too,
    // and every hand-over at the pass was refused at Quality and Performance.
    if (place && g_world_live.load(std::memory_order_relaxed)) return "the game's 3D picture is drawn small";
    if (g_taa_route.game_shifts && from != na::taa::ShiftFrom::Constants) {
        const auto why = g_taa_shift.Why(frame, g_taa_bytes_kept);
        g_taa_ledger.NoShift(from, why);
        g_taa_lost[size_t(g_taa_bytes_lost)] += why == na::taa::Unread::NotKept;
        if (place && from == na::taa::ShiftFrom::Unknown) return na::taa::RouteLedger::kShiftUnread;
    }
    const auto holds = g_taa_cam_check.holds();
    if (cam && known && g_taa_ledger.MotionCamera(shift, held) && holds == na::taa::CameraShiftCheck::Holds::Yes && CameraSetting() == CameraUse::Optional)
        f.camera_known = false; // counted as camera_of_another_picture
    // Whether the camera's matrix holds the game's shift takes a few pictures to tell. Until then its motion could be a
    // shift out of step: the pictures are measured. (In the pass's place such a picture is refused below.)
    if (!place && cam && known && g_taa_route.game_shifts && holds == na::taa::CameraShiftCheck::Holds::Unknown && CameraSetting() == CameraUse::Optional)
        f.camera_known = false;
    if (place) {
        if (cam && known && holds == na::taa::CameraShiftCheck::Holds::Unknown) return na::taa::RouteLedger::kCameraUnsure;
        const Selection& sel = g_model.Current();
        const auto facts = [](TextureFacts& t, ID3D11Resource* r, const ResourceInfo& info, uint32_t format) {
            {
                Inside in;
                t.incarnation = IncarnationOf(r);
            }
            t.resource = IdOf(r);
            t.d3d11_resource = r;
            t.width = info.width;
            t.height = info.height;
            t.format = info.format;
            t.view_format = format ? format : info.format;
            t.samples = info.samples;
            t.mip = t.array_slice = 0;
        };
        if (!place->input_is_scene) {
            // The pass blends a picture made from the scene picture: DLAA takes that one. Whose history it is stays the
            // scene's (its object ids are kept: a game may use another picture each frame).
            const ResourceInfo info = InfoOf(place->input.Get(), false);
            if (info.samples != 1 || info.width != sel.color_info.width || info.height != sel.color_info.height)
                return "the picture the temporal pass blends has another size than the scene picture";
            const auto id = f.color.resource;
            const auto incarnation = f.color.incarnation;
            facts(f.color, place->input.Get(), info, place->in_format);
            f.color.resource = id;
            f.color.incarnation = incarnation;
        }
        if (!na::taa::DlssWrites(place->out_format)) return na::taa::RouteLedger::kNoSuchFormat;
        facts(f.taa_output, place->out[0].Get(), InfoOf(place->out[0].Get(), false), place->out_format);
        f.taa_output.active_x = place->x;
        f.taa_output.active_y = place->y;
        f.taa_output.active_w = place->w;
        f.taa_output.active_h = place->h;
        if (!na::taa::SizesFit(f.color.active_w, f.color.active_h, place->w, place->h))
            return "the temporal pass writes a picture of a size DLSS cannot make from the scene picture";
        if (f.taa_output.width == f.color.width && f.taa_output.height == f.color.height && (place->w != f.color.active_w || place->h != f.color.active_h))
            return "the temporal pass writes another part of the picture than the scene is drawn in";
    }
    f.taa_way = uint32_t(way);
    // One shift for the picture, ours and the game's together. The camera path takes out of the camera only what its
    // matrix holds (correct motion once). A picture that comes out of the game's pass has the shift resolved already.
    const bool resolved = !place && g_taa_route.Writes(uint64_t(f.color.resource));
    if (resolved) g_taa_finished_by = g_taa_route.shader;
    auto& r = f.raster;
    const float game[2] = {resolved ? 0.f : static_cast<float>(shift[0]), resolved ? 0.f : static_cast<float>(shift[1])};
    if (g_taa_own.fills && g_taa_own.frame == frame && from == na::taa::ShiftFrom::Constants && r.applied && !resolved) // where the two came out together, beside the place ours was chosen for
        g_taa_forecast.Landed(frame, (std::max)(std::fabs(double(r.jitter_px[0] - g_taa_own.x) + game[0] - g_taa_own.game[0]),
                                                std::fabs(double(r.jitter_px[1] - g_taa_own.y) + game[1] - g_taa_own.game[1])));
    const bool in_camera = known && f.camera_known && holds == na::taa::CameraShiftCheck::Holds::Yes;
    for (int k = 0; k < 2; ++k) {
        r.game_px[k] = game[k];
        r.jitter_px[k] = (r.applied ? r.jitter_px[k] : 0.f) + game[k];
        if (in_camera) r.camera_px[k] += static_cast<float>(held[k]);
    }
    // The replayed positions of its draws hold the game's shift, unless it moves its viewport instead.
    const bool by_viewport = !g_taa_shift.FromCameras() && g_taa_shift.numbers.place() == kTaaViewportPlace;
    if (known)
        for (int k = 0; k < 2; ++k) (by_viewport ? r.viewport_px : r.held_px)[k] += static_cast<float>(shift[k]);
    if (!known && g_taa_route.game_shifts) r.in_positions = true; // and what they hold is not known on this frame
    r.applied = r.applied || (known && !resolved); // also on a frame whose sample sits on the pixel centre
    f.camera.jitter_applied = r.applied;
    std::memcpy(f.camera.jitter_px, r.jitter_px, sizeof(f.camera.jitter_px));
    return nullptr;
}

// Before the pass is listened to, DLAA's own picture has to rest (core/taa_sharpness.hpp): its boxes, when it is time. Under Inside.
void TaaWatchOurs(ID3D11DeviceContext* c, const TaaPlace& place, uint64_t doubt)
{
    TaaShot& s = g_taa_sharp;
    const uint64_t frame = g_taa_frame + 1;
    if (!g_taa_watch.Watching() || s.of != TaaShot::Of::Nothing || !g_taa_watch.Due(frame)) return;
    if (sharpness::g_used.load(std::memory_order_relaxed) == sharpness::kUnknown) return; // DLSS comes later, or another picture is shown
    const ResourceInfo out = InfoOf(place.out[0].Get(), false);
    if (place.x || place.y || place.w != out.width || place.h != out.height) return; // a part of its picture
    if (!TaaTakeBoxes(c, place.out[0].Get(), place.out_format, s.input)) { // looked at again later
        TaaDrop(s);
        g_taa_watch.Sent(frame);
        g_taa_watch.Lost();
        return;
    }
    s.of = TaaShot::Of::Pass;
    s.frame = frame;
    s.key = g_taa_watch.pass();
    s.doubt = doubt;
    g_taa_watch.Sent(frame);
}

// DLAA is handed the scene here, whatever reader the screen check learned (to that check, a pass writing its pictures in
// turn is another reader every frame). g_mu held. True: DLAA's picture is in the pass's output.
bool TaaFireAtPass(ID3D11DeviceContext* c, std::unique_lock<ModelMutex>& lock, TaaPlace* place)
{
    g_model.MarkFired();
    g_taa_pass_fired = true;
    PainterFinish(c); // the Referee's question ends with the scene: its last pass is kept before the picture is taken
    t_taa_delivered = false;
    const uint64_t doubt = sharpness::g_doubt.load(std::memory_order_relaxed);
    {
        struct AtPlace {
            explicit AtPlace(TaaPlace* p) { t_taa_place = p; }
            ~AtPlace() { t_taa_place = nullptr; } // also when Fire throws: the next hand-over is not at this pass
        } at(place);
        Fire(c, lock, Boundary::BeforeRead);
    }
    StopViewportJitterAfterScene();
    if (!place || !t_taa_delivered) return false;
    Inside own;
    const D3D11_BOX part{place->x, place->y, 0, place->x + place->w, place->y + place->h, 1};
    for (uint32_t i = 1; i < place->outs; ++i) c->CopySubresourceRegion(place->out[i].Get(), 0, place->x, place->y, 0, place->out[0].Get(), 0, &part);
    TaaWatchOurs(c, *place, doubt);
    return true;
}

bool TaaMotionFits(ID3D11ShaderResourceView* v, const na::taa::Surface& t, const ResourceInfo& scene)
{
    // The ones the check can read (float, 0..1, -1..1).
    if (t.format != DXGI_FORMAT_R16G16_FLOAT && t.format != DXGI_FORMAT_R32G32_FLOAT && t.format != DXGI_FORMAT_R16G16_UNORM && t.format != DXGI_FORMAT_R16G16_SNORM) return false;
    if (!t.id || t.w != scene.width || t.h != scene.height) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    v->GetDesc(&d);
    return d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && d.Texture2D.MostDetailedMip == 0;
}
// The game's motion picture for this hand-over. The resource stays alive with g_taa_motion or `keep`.
void TaaGiveMotion(SceneFrame& f, ComPtr<ID3D11Resource>& keep)
{
    f.game_motion = {};
    f.game_motion_seat = 0;
    if (!g_taa_motion.picture || !g_taa_route.shader || g_taa_motion.shader != g_taa_route.shader) { g_taa_motion = {}; return; }
    if (g_taa_motion.in_turn && !t_taa_place) return; // before the pass, the kept one may be a picture old
    const ResourceInfo i = InfoOf(g_taa_motion.picture.Get(), false);
    if (i.width != f.color.width || i.height != f.color.height || f.color.mip || f.color.array_slice) return;
    keep = g_taa_motion.picture;
    auto& m = f.game_motion;
    m.resource = IdOf(keep.Get());
    m.d3d11_resource = keep.Get();
    m.width = i.width; m.height = i.height;
    m.active_x = f.color.active_x; m.active_y = f.color.active_y;
    m.active_w = f.color.active_w; m.active_h = f.color.active_h;
    m.format = i.format;
    m.view_format = g_taa_motion.view_format;
    f.game_motion_seat = g_taa_motion.seat;
}

// True: DLAA's picture stands in for this operation, leave it out.
bool TaaBeforePass(ID3D11DeviceContext* c, Ctx* x, const void* shader, bool compute, TaaPassNow& now)
{
    using na::taa::Way;
    if (!x || x->deferred || !shader || t_inside) return false;
    std::unique_lock<ModelMutex> lock(g_mu);
    const auto& r = g_taa_route;
    if (!r.shader || r.compute != compute) return false;
    const Way way = Way(g_taa_way.load(std::memory_order_relaxed));
    const auto& sel = g_model.Current();
    const uint64_t scene = uint64_t(sel.color), frame = g_taa_frame + 1;
    TaaPlace& place = now.place;
    bool its = false, multisampled = false;
    {
        Inside own;
        if (TaaShaderId(static_cast<ID3D11DeviceChild*>(const_cast<void*>(shader))) != r.shader) return false;
        TaaWrites(c, x, compute, now.writes);
        for (const auto& w : now.writes) its = its || r.Writes(w.surface.id, w.surface.w, w.surface.h, w.surface.format);
        if (!its) return false;
        ID3D11ShaderResourceView* srv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
        if (compute) c->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srv);
        else c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srv);
        struct { ComPtr<ID3D11Resource> picture; uint32_t format; } motions[4];
        uint32_t motion_n = 0;
        for (auto* v : srv) {
            if (!v) continue;
            const auto t = TaaSurface(v);
            if (motion_n < 4 && na::taa::FamilyOf(t.format) == na::taa::Family::Motion && TaaMotionFits(v, t, sel.color_info)) {
                ComPtr<ID3D11Resource> picture;
                v->GetResource(&picture);
                if (std::none_of(motions, motions + motion_n, [&](const auto& m) { return m.picture == picture; }))
                    motions[motion_n++] = {std::move(picture), t.format};
            }
            const bool is_scene = scene && t.id == scene && !r.Writes(scene);
            if (is_scene) { now.scene.Reset(); v->GetResource(&now.scene); now.scene_format = t.format; }
            if ((is_scene && r.input_is_scene) || (r.Blends(t.id) && !place.input)) {
                place.input.Reset();
                v->GetResource(&place.input);
                place.in_format = t.format;
                place.input_is_scene = is_scene;
                multisampled = InfoOf(place.input.Get(), false).samples != 1;
            }
            v->Release();
        }
        if (!place.input && now.scene) { place.input = now.scene; place.in_format = now.scene_format; place.input_is_scene = true; }
        if (place.input_is_scene) now.scene.Reset();
        if (motion_n) {
            const uint32_t seat = g_game_motion_turn.load(std::memory_order_relaxed) % motion_n;
            const bool same_seat = g_taa_motion.shader == r.shader && g_taa_motion.seat == seat;
            const bool in_turn = same_seat && (g_taa_motion.in_turn || (g_taa_motion.picture && g_taa_motion.picture != motions[seat].picture));
            g_taa_motion = {std::move(motions[seat].picture), motions[seat].format, seat, r.shader, in_turn};
        } else g_taa_motion = {}; // the pass reads none now: an old one is not this picture's
    }
    ++g_taa_parts_seen;
    if (!place.input) return false;
    g_taa_pass_read = true;
    const bool last_part = g_taa_parts_seen == r.parts;
    const bool waiting = !g_model.FiredThisFrame() && sel.valid() && g_model.SceneDrawsThisFrame() && IdOf(g_color_ref.Get()) == sel.color;
    g_taa_scene_ready = g_taa_scene_ready || waiting;
    if ((r.check || r.confirm) && last_part) {
        if (multisampled) TaaSettlePictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "it blends a multisampled picture"});
        else now.compare = g_taa_check.Wants(r.picture_key, frame);
    }
    if (way == Way::Under) {
        // The pass is about to read the scene picture and DLAA has not had it yet: now is the last moment.
        if (waiting && place.input_is_scene && !sel.screen_region) TaaFireAtPass(c, lock, nullptr);
        return false;
    }
    if (way < Way::Cover || !last_part || g_model.FiredThisFrame()) return false;
    const auto refuse = [&](const char* why) { g_taa_ledger.Refused(frame, why); return false; };
    if (!sel.valid()) return refuse("the scene picture is not known on this frame");
    for (uint32_t i = 0; i < 32; ++i) {
        const uint32_t k = r.SlotAt(i);
        if (k >= now.writes.size() || !(r.slots >> k & 1)) continue;
        const auto& w = now.writes[k];
        if (!w.surface.id || !w.plain) return refuse(na::taa::RouteLedger::kPartOfResource);
        if (place.outs && (w.surface.w != InfoOf(place.out[0].Get(), false).width || w.surface.h != InfoOf(place.out[0].Get(), false).height ||
                           InfoOf(w.resource.Get(), false).format != InfoOf(place.out[0].Get(), false).format)) continue;
        if (place.outs >= na::taa::PictureCheck::kMaxSlots) break;
        if (!place.outs) place.out_format = w.surface.format;
        place.view_format[place.outs] = w.surface.format;
        place.out[place.outs++] = w.resource;
    }
    if (!place.outs) return refuse("the picture the temporal pass writes is not bound where it was");
    const ResourceInfo out = InfoOf(place.out[0].Get(), false);
    place.w = out.width;
    place.h = out.height;
    if (!compute && x->vp_n) {
        const auto whole = [](float v) { return static_cast<uint32_t>(v > 0.f ? v + 0.5f : 0.f); };
        place.x = std::min(whole(x->vp_x), out.width - 1);
        place.y = std::min(whole(x->vp_y), out.height - 1);
        place.w = std::min(std::max(1u, whole(x->vp_w)), out.width - place.x);
        place.h = std::min(std::max(1u, whole(x->vp_h)), out.height - place.y);
    } else if (compute && out.width == sel.color_info.width && out.height == sel.color_info.height && g_scene_vp_w >= 1.f && g_scene_vp_h >= 1.f) {
        // A dispatch has no viewport: of a picture the scene's size it writes the part the scene is drawn in.
        place.x = std::min(uint32_t(std::max(0.f, g_scene_vp_x) + 0.5f), out.width - 1);
        place.y = std::min(uint32_t(std::max(0.f, g_scene_vp_y) + 0.5f), out.height - 1);
        place.w = std::min(uint32_t(g_scene_vp_w + 0.5f), out.width - place.x);
        place.h = std::min(uint32_t(g_scene_vp_h + 0.5f), out.height - place.y);
    }
    // The game counts the pixels this pass draws, or it writes more than was seen, or its pictures are looked at on this
    // frame: it has to run.
    const bool counted = std::any_of(x->open_checks.begin(), x->open_checks.end(), [](const Ctx::OpenCheck& q) { return q.kind != 3; });
    if (g_taa_watch.Listening()) {
        now.listen = !place.x && !place.y && place.w == out.width && place.h == out.height;
        if (!now.listen) g_taa_watch.Stop(); // a part of its picture
    }
    if (way == Way::Cover || counted || now.compare || now.listen || now.writes.size() != 1) {
        now.cover = place.cover = true;
        return false;
    }
    if (!TaaFireAtPass(c, lock, &place)) return false;
    g_taa_replaced.store(true, std::memory_order_relaxed);
    return true;
}

// The pictures the pass read and wrote on this frame, for the comparison (g_mu held).
void TaaSendPictures(ID3D11DeviceContext* c, TaaPassNow& now)
{
    TaaShot* s = TaaFreeShot();
    if (!s) return;
    const auto& r = g_taa_route;
    Inside own;
    const bool taken = TaaTakeBoxes(c, now.place.input.Get(), now.place.in_format, s->input) && (!now.scene || TaaTakeBoxes(c, now.scene.Get(), now.scene_format, s->scene));
    uint32_t outs = 0;
    for (uint32_t k = 0; taken && k < now.writes.size() && k < na::taa::PictureCheck::kMaxSlots; ++k) {
        const auto& w = now.writes[k];
        if (w.plain && w.surface.w == r.w && w.surface.h == r.h && TaaTakeBoxes(c, w.resource.Get(), w.surface.format, s->out[k])) ++outs;
    }
    if (!outs) {
        s->input.w = s->scene.w = 0;
        if (g_taa_check.Unread(r.picture_key, g_taa_frame + 1))
            TaaSettlePictures(r.picture_key, {na::taa::PictureAnswer::Kind::Different, 0, "its pictures could not be read (their size, colour format or memory)", true});
        return;
    }
    s->of = TaaShot::Of::Pass;
    s->frame = g_taa_frame + 1;
    s->key = r.picture_key;
    g_taa_check.Sent(s->key, s->frame);
}

// The pass is listened to: what it wrote is kept before DLAA's picture goes over it (g_mu held). False: it is not
// listened to any more, and DLAA's picture stays.
bool TaaKeepMade(ID3D11DeviceContext* c, TaaPassNow& now)
{
    Inside own;
    ComPtr<ID3D11Device> device;
    c->GetDevice(&device);
    for (uint32_t k = 0; k < now.place.outs; ++k) {
        ComPtr<ID3D11Texture2D> made;
        D3D11_TEXTURE2D_DESC d{}, have{};
        if (SUCCEEDED(now.place.out[k].As(&made))) made->GetDesc(&d);
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MipLevels = d.ArraySize = 1; // the pass writes the first of them
        d.MiscFlags = d.CPUAccessFlags = 0;
        d.Usage = D3D11_USAGE_DEFAULT;
        auto& kept = g_taa_kept[k];
        if (kept) kept->GetDesc(&have);
        ComPtr<ID3D11Device> owner;
        if (kept) kept->GetDevice(&owner);
        if (!made || d.SampleDesc.Count != 1 ||
            ((!kept || owner.Get() != device.Get() || have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) &&
             (memory_watch::Crowded() || FAILED(device->CreateTexture2D(&d, nullptr, &kept))))) {
            g_taa_kept = {};
            g_taa_watch.Stop();
            return false;
        }
        c->CopySubresourceRegion(kept.Get(), 0, 0, 0, 0, made.Get(), 0, nullptr);
    }
    now.doubt = sharpness::g_doubt.load(std::memory_order_relaxed);
    return true;
}
// Both pictures are taken for the comparison when it is time, and the pass's own goes back in its place.
void TaaPutBack(ID3D11DeviceContext* c, TaaPassNow& now, bool covered)
{
    if (!covered) return;
    if (sharpness::g_used.load(std::memory_order_relaxed) == sharpness::kUnknown) { // DLSS comes later, or another picture is shown
        g_taa_watch.Stop();
        return;
    }
    Inside own;
    TaaShot& s = g_taa_sharp;
    if (s.of == TaaShot::Of::Nothing && g_taa_watch.Due(g_taa_frame + 1)) {
        bool taken = TaaTakeBoxes(c, now.place.out[0].Get(), now.place.out_format, s.input);
        for (uint32_t k = 0; taken && k < now.place.outs; ++k) taken = TaaTakeBoxes(c, g_taa_kept[k].Get(), now.place.view_format[k], s.out[k]);
        if (taken) {
            s.of = TaaShot::Of::Pass;
            s.frame = g_taa_frame + 1;
            s.key = g_taa_watch.pass();
            s.doubt = now.doubt;
            g_taa_watch.Sent(s.frame);
        } else {
            TaaDrop(s);
            g_taa_watch.Stop(); // a format or size the boxes cannot be read from
        }
    }
    for (uint32_t k = 0; k < now.place.outs; ++k) c->CopySubresourceRegion(now.place.out[k].Get(), 0, 0, 0, 0, g_taa_kept[k].Get(), 0, nullptr);
}

// At the end of every present. Caller holds g_mu.
void RestAtPresent()
{
    constexpr uint32_t kAfter = 120; // presents switched off in a row: everything put back has been through whole frames
    static uint32_t off = 0;
    static const char* said = nullptr;
    const bool may = g_rest_enabled.load(std::memory_order_relaxed) && g_rest_allowed.load(std::memory_order_relaxed) &&
                     g_eval_paused.load(std::memory_order_relaxed);
    if (!may) { off = 0; said = nullptr; WakeLocked("resting is no longer allowed"); return; }
    if (off < kAfter) { ++off; return; }
    const char* const blocker = RestBlocker();
    if (blocker) {
        WakeLocked(blocker);
        if (blocker != said) na::eventlog::Emit("native11_rest", "state=watching frame=%llu why=\"switched off, but %s\"", static_cast<unsigned long long>(g_frame), blocker);
        said = blocker;
        return;
    }
    said = nullptr;
    if (g_resting.load(std::memory_order_relaxed)) return;
    g_resting.store(true, std::memory_order_release);
    na::eventlog::Emit("native11_rest", "state=resting frame=%llu why=\"switched off by the player: the game's calls go straight on\"", static_cast<unsigned long long>(g_frame));
}

// The provider goes away and another device may follow (g_mu held): everything seen of this game's TAA is seen anew, and
// the Referee gets back what it allowed. The same as DX12's taa12_reset.
void TaaReset()
{
    std::lock_guard<std::mutex> l(g_taa_m);
    g_taa_tracing.store(false, std::memory_order_relaxed);
    g_taa_rec.Clear();
    g_taa_passes = {};
    g_taa_motion = {};
    g_taa_shift = {};
    g_taa_forecast = {};
    g_taa_fill = {};
    g_taa_own = {};
    g_taa_schedule = na::taa::Schedule{4};
    g_taa_scene_size = {};
    g_taa_route = {};
    g_taa_plan = {};
    g_taa_book = {};
    g_taa_check = {};
    for (auto& s : g_taa_shots) s = {};
    g_taa_sharp = {};
    g_taa_watch = {};
    g_taa_kept = {};
    sharpness::g_base.store(0, std::memory_order_relaxed);
    sharpness::g_listen.store(false, std::memory_order_relaxed);
    g_taa_cam_check = {};
    g_taa_ledger = {};
    g_taa_notice.Reset();
    g_taa_floor.Release(na::referee_ledger::GameTaa{0});
    g_taa_book_changed = g_taa_pass_known = g_taa_off = false;
    g_taa_frame_written = g_taa_frame_covered = g_taa_frame_under = g_taa_scene_ready = false;
    g_taa_pass_read = g_taa_pass_fired = false;
    g_taa_parts_seen = 0;
    g_taa_frame = g_taa_camera_frame = g_taa_dlaa_frame = g_taa_shift_state = g_taa_last_qpc = g_taa_finished_by = 0;
    g_taa_way.store(0, std::memory_order_relaxed);
    g_taa_share.store(0, std::memory_order_relaxed);
    g_taa_pass_ps.store(0, std::memory_order_relaxed);
    g_taa_pass_cs.store(0, std::memory_order_relaxed);
    g_taa_replaced.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> bl(g_taa_blocks_m);
        g_taa_blocks.Reset();
    }
}

// End of a frame for the game's TAA (g_mu held): the camera bytes of this frame's scene draws (unless the hand-over
// already read them), the traced operations if this frame was traced, the pictures that came back, the frame interval,
// the verdict at the end of a window, whether the next frame is traced and how DLAA works on it.
void TaaPresent()
{
    using na::taa::Way;
    const uint64_t done = g_taa_frame + 1;
    if (g_eval_paused.load(std::memory_order_relaxed)) { TaaRest(done); return; }
    g_taa_off = false;
    const bool scene_drawn = g_model.GetStats().last_scene_draws != 0;
    if (scene_drawn) TaaCamera(done);
    g_taa_frame = done;
    const Selection& sel = g_model.Current();
    const uint32_t w = sel.color_info.width, h = sel.color_info.height;
    TaaReadShots();
    TaaReadSharpness();
    if (scene_drawn) g_taa_shift.EndFrame(done, g_taa_pass_known, g_taa_route.shader && !g_taa_route.check);
    bool recheck = false;   // the pass stopped arriving: look at the frame again now
    bool delivered = false; // DLAA worked with the game's TAA on this frame
    {
        na::taa::RouteFrame f;
        f.way = Way(g_taa_way.load(std::memory_order_relaxed));
        f.held = g_taa_scene_ready;
        f.written = g_taa_frame_written;
        const bool left_out = g_taa_replaced.exchange(false, std::memory_order_relaxed);
        delivered = f.delivered = f.way == Way::Under ? g_taa_frame_under : f.written && (left_out || g_taa_frame_covered);
        f.miss_why = f.way == Way::Under || g_taa_pass_fired ? g_reason
                   : g_taa_pass_read ? "the game's temporal pass came with DLAA already handed the scene, or in fewer parts than before"
                   : g_taa_parts_seen ? "the game's temporal pass did not read the scene picture on this frame"
                                      : "the game's temporal pass was not drawn on this frame";
        LARGE_INTEGER now{}, hz{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&hz);
        if (g_taa_last_qpc && hz.QuadPart > 0)
            g_taa_ledger.Interval(double(uint64_t(now.QuadPart) - g_taa_last_qpc) * 1000.0 / double(hz.QuadPart), delivered, f.way != Way::None);
        g_taa_last_qpc = uint64_t(now.QuadPart);
        g_taa_ledger.EndFrame(done, f);
        g_taa_frame_written = g_taa_frame_covered = g_taa_frame_under = g_taa_scene_ready = false;
        g_taa_pass_read = g_taa_pass_fired = false;
        g_taa_parts_seen = 0;
        recheck = g_taa_ledger.AskRecheck();
    }
    std::lock_guard<std::mutex> l(g_taa_m);
    if (g_taa_tracing.load(std::memory_order_relaxed)) {
        na::taa::FrameFacts f;
        f.frame = done;
        f.scene_color = uint64_t(sel.color);
        f.scene_depth = uint64_t(sel.depth);
        f.presented = uint64_t(g_backbuffer);
        f.scene_w = w;
        f.scene_h = h;
        g_taa_passes.Frame(f, g_taa_rec);
        g_taa_rec.Clear();
    }
    g_taa_schedule.Seen(done, scene_drawn, g_taa_shift.Live());
    bool window_ended = g_taa_schedule.WindowEnded(done);
    if (window_ended && !g_taa_passes.EndWindow(g_taa_schedule.Hollow(done))) {
        g_taa_schedule.Cut(done);
        window_ended = false;
    }
    if (scene_drawn && g_taa_scene_size.Changed(w, h)) {
        g_taa_motion = {};
        na::taa::LookAnew(g_taa_passes, g_taa_schedule, g_taa_route, done, 1);
        g_taa_book_changed = true;
        window_ended = recheck = false;
        na::eventlog::Emit("taa_route", "api=dx11 frame=%llu look_anew scene=%ux%u why=\"the scene has another size: the game made its pictures anew\"",
                           static_cast<unsigned long long>(done), w, h);
    }
    const bool shifting = g_taa_shift.Proven();
    const uint64_t shift_state = shifting ? 2 : g_taa_shift.numbers.Still() ? 1 : 0;
    if (window_ended || g_taa_book_changed || shift_state != g_taa_shift_state) {
        g_taa_book_changed = false;
        g_taa_shift_state = shift_state;
        const auto shift = g_taa_shift.GetReport();
        const na::taa::RouteOne before = g_taa_route;
        if (window_ended) g_taa_book.Refresh(done, g_taa_book.For(before.picture_key).kind == na::taa::PictureAnswer::Kind::Same);
        g_taa_route = na::taa::RouteOneOf(g_taa_passes, shift, g_taa_book);
        g_taa_pass_known = g_taa_route.shader || g_taa_passes.Best(false) || (g_taa_pass_known && !window_ended);
        const auto v = na::taa::Judge(g_taa_passes, shift, g_taa_route);
        if (window_ended) {
            g_taa_schedule.Verdict(v.key);
            na::taa::WatchAfterWindow(g_taa_schedule, before, g_taa_route, done);
            g_taa_ledger.NewWindow(); // a fresh window: a way that missed its pass may try again
        }
        if (v.key != g_taa_said_key || (window_ended && g_taa_said < 2)) {
            g_taa_said_key = v.key;
            ++g_taa_said;
            char line[1600];
            if (na::taa::Describe(line, sizeof line, "dx11", done, v, g_taa_passes, shift, g_taa_book) > 0)
                na::eventlog::Emit("taa_observe", "%s camera_reads=%llu camera_cost_us{avg=%llu max=%llu} numbers{windows=%u found=%d fit=%.3f unit=%s unrest=%.3f}", line,
                                   static_cast<unsigned long long>(g_taa_camera_reads),
                                   static_cast<unsigned long long>(g_taa_camera_reads ? g_taa_camera_us / g_taa_camera_reads : 0),
                                   static_cast<unsigned long long>(g_taa_camera_us_max), g_taa_shift.numbers.windows(), int(g_taa_shift.numbers.Proven()),
                                   g_taa_shift.numbers.fit(), g_taa_shift.numbers.unit(), g_taa_shift.numbers.unrest());
        }
    }
    if (window_ended) {
        if (g_taa_ledger.AnyInWindow()) {
            // Since the last window: what ran, why it did not, and the real frame interval with DLAA beside the one with
            // the game's own TAA alone.
            char rl[1300];
            if (na::taa::RouteWindowText(rl, sizeof rl, g_taa_ledger.counts(), g_taa_ledger.Limit(), int(g_taa_cam_check.holds())) > 0)
                na::eventlog::Emit("taa_route", "api=dx11 frame=%llu %s", static_cast<unsigned long long>(done), rl);
            if (g_taa_lost[0] | g_taa_lost[1] | g_taa_lost[2] | g_taa_lost[3]) {
                std::lock_guard<std::mutex> bl(g_taa_blocks_m);
                na::eventlog::Emit("taa_bytes", "api=dx11 frame=%llu bytes_not_kept{new_buffer=%llu not_written_since_known=%llu written_too_often=%llu "
                                   "picture_wrote_too_much=%llu} buffers=%zu held=%zu copied_bytes=%zu keep_all=%d",
                                   static_cast<unsigned long long>(done), static_cast<unsigned long long>(g_taa_lost[0]),
                                   static_cast<unsigned long long>(g_taa_lost[1]), static_cast<unsigned long long>(g_taa_lost[2]),
                                   static_cast<unsigned long long>(g_taa_lost[3]), g_taa_blocks.kept(), g_taa_blocks.remembered(),
                                   g_taa_blocks.written(), int(g_taa_blocks.everything()));
            }
        }
        std::fill(std::begin(g_taa_lost), std::end(g_taa_lost), 0);
        g_taa_ledger.ClearWindow();
    }
    if (recheck) {
        // The game changed something the way relied on (its TAA setting, its pictures, TAA turned off): a window now,
        // not at the next scheduled one; it proves the pass drawn now, or none.
        g_taa_schedule.Soon(done);
        na::eventlog::Emit("taa_route", "api=dx11 frame=%llu recheck missed=%u why=\"%s\"", static_cast<unsigned long long>(done),
                           na::taa::RouteLedger::kStepMisses, g_taa_ledger.LastMiss());
    }
    g_taa_tracing.store(g_taa_schedule.Trace(done + 1), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> bl(g_taa_blocks_m);
        g_taa_blocks.Next(g_taa_shift, done + 1); // which constant buffers the next frame's hooks look at
    }
    TaaEngage(done, delivered);
}
} // namespace provider11

} // namespace na::native11
