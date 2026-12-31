#include "host_dx12/native11/hud_free.hpp"
#include "host_dx12/native11/full_hud.hpp"
#include "host_dx12/native11/input_provider.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "core/live_frame_gen.hpp"
#include "core/referee_belief.hpp"
#include "host_dx12/native_d3d11/shared_resources.hpp"
#include "host_dx12/capture/capture_session.hpp"
#include "host_dx12/capture/scene_blend.hpp"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace na::native11::hud_free {
namespace {

struct Out { uint64_t id; uint32_t w, h, fmt = 0; };
// What one operation wrote. Nearly always one picture, so the first four are kept in the operation
// itself: while the game's interface is being learned every draw adds an operation, and a list of
// its own for each one was a memory allocation per draw on the game's drawing thread.
struct Outs {
    Out few[4]{};
    uint32_t n = 0;
    std::vector<Out> many; // only when more than four (a deferred command list that wrote many pictures)
    void push_back(const Out& o)
    {
        if (!many.empty()) { many.push_back(o); return; }
        if (n < 4) { few[n++] = o; return; }
        many.assign(few, few + n);
        many.push_back(o);
    }
    const Out* begin() const { return many.empty() ? few : many.data(); }
    const Out* end() const { return many.empty() ? few + n : many.data() + many.size(); }
    size_t size() const { return many.empty() ? n : many.size(); }
    bool empty() const { return size() == 0; }
    const Out& operator[](size_t i) const { return begin()[i]; }
};
struct Op {
    bool compute = false, transfer = false, blend = false, depth = false;
    bool listed = false, unknown = false; // a deferred command list run here (out = what it wrote; unknown: not known)
    Outs out;
    Outs in;          // what a whole copy or a compute step read
    uint64_t pso = 0; // 1 for a draw, a compute step's shader
    uint64_t list = 0, recording = 0;
};

DXGI_FORMAT typeless_of(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default: return f;
    }
}

struct State {
    std::mutex m;
    std::atomic<bool> wanted{false};
    // Learning
    bool recording = false;            // this frame's draws are recorded
    std::vector<Op> ops;
    uint64_t frame = 0;
    na::fglive::HudTraceRetry retry;
    na::fglive::PresentPause learn_after; // a failed learning is tried again after this
    uint32_t learned = 0;
    na::fglive::HudVariant variant = na::fglive::HudVariant::None;
    uint64_t sheet = 0;
    uint32_t snap_k = 0;               // hudfree/snapshot-before-interface: draws into the shown picture before the first interface draw
    uint32_t final_k = 0;              // T2: draws into the shown picture before the final draw
    // Per frame
    uint32_t shown_draws = 0;
    bool pre_taken = false, taken = false, fresh = false;
    bool list_hit = false;             // a deferred list wrote the shown picture (or sheet) where the copy would bake it in
    na::fglive::RunEdge edge;          // hudfree/sheet-after-scene: where the interface run starts in the sheet this frame
    uint32_t pre_copies = 0;           //   copies of the sheet taken this frame
    bool pre_over = false;             //   more starts than kMaxRunCopies: no picture this frame
    na::fglive::CoverJudge cover;      //   the judgement on the picture (JudgeCover)
    na::fglive::CoverJudge watch;      // observation only for a direct backbuffer snapshot
    na::fglive::PresentPause cover_barred_until;   //   frame until which the variant is not taken again after the judgement dropped it
    na::fglive::SplitSearch split;     //   where inside the interface run the copy belongs (found on the picture)
    na::fglive::StreakCopy streak;     //   the run being drawn now
    na::fglive::SplitMemory known;     //   the points found before, tried first when their shape of frame is back
    uint32_t researches = 0;
    na::fglive::PointAfterBlur blur;   //   a point past a layer that drew the world anew, and the point of play
    uint64_t carrier = 0;              // the picture the game finishes and then copies to the shown one (0: it draws on the shown one)
    na::fglive::ComputePass pass;      // hudfree/before-compute-interface
    uint32_t pass_seen = 0;            //   steps with its shader so far this frame
    // The copy point on the shown picture is judged like a sheet's: always when it is `unsure`, and for one search when
    // a sure one goes on separating most of the screen (`judging`; `searched`: once per learning).
    bool unsure = false, judging = false, searched = false;
    bool full = false;                 // this frame's interface was also drawn at the screen's size (full_hud)
    uint64_t shown_id = 0;             // the shown picture (identity), from the last Present
    uint32_t frames_without = 0;
    na::fglive::RemadeWatch remade;    // the game may have made its pictures anew
    // GPU objects (immediate context's device)
    ComPtr<ID3D11Texture2D> picture, pre, save;
    ComPtr<ID3D12Device> effects;                                  // set: the picture is shared with D3D12
    std::shared_ptr<na::native_d3d11::SharedTexture> shared_picture;
    std::vector<std::shared_ptr<na::native_d3d11::SharedTexture>> retired; // replaced shared pictures (kept for a while)
    ComPtr<ID3D11Resource> sheet_res; // hudfree/sheet-redraw: the learned sheet, from its first draw this frame
    ComPtr<ID3D11RenderTargetView> picture_rtv;
    DXGI_FORMAT rtv_format = DXGI_FORMAT_UNKNOWN;
    // Stats
    uint64_t learn_attempts = 0, pictures = 0, skipped = 0, relearns = 0;
    char verdict[320] = "The HUD-free picture has not been looked for yet (it is learned when it is first wanted).";
    char method[128] = "none yet";
    char why[112] = "The HUD-free picture is not ready yet.";
    // F8 capture (CaptureFrames)
    std::atomic<bool> capturing{false};
    std::wstring cap_dir;
    uint32_t cap_frames = 0, cap_draws = 0;
    struct BlendSample { uint64_t color = 0, shader = 0; uint32_t height = 0; };
    std::vector<BlendSample> sampled_blends;
    struct Shot { BlendSample blend; ComPtr<ID3D11Texture2D> staging; uint64_t frame = 0; int kind = 0; uint32_t w = 0, h = 0; DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; };
    std::vector<Shot> shots;
    std::atomic<uint64_t> cap_written{0}, cap_bytes{0}; // counted by the background writer
    std::atomic<uint32_t> cap_in_flight{0};               // pictures it still holds
} g;

constexpr uint32_t kCaptureDraws = 4;

// A staging copy of `src` (immediate context, in order). Caller holds g.m.
void capture_copy(ID3D11DeviceContext* c, ID3D11Resource* src, int kind, uint64_t game_frame)
{
    ComPtr<ID3D11Texture2D> t;
    if (!src || FAILED(src->QueryInterface(IID_PPV_ARGS(&t)))) return;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.SampleDesc.Count != 1) return;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Format = typeless_of(d.Format);
    sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    State::Shot shot;
    if (!dev || FAILED(dev->CreateTexture2D(&sd, nullptr, &shot.staging))) return;
    na::native11::OwnWorkScope own;
    c->CopySubresourceRegion(shot.staging.Get(), 0, 0, 0, 0, t.Get(), 0, nullptr);
    shot.frame = game_frame; shot.kind = kind; shot.w = d.Width; shot.h = d.Height; shot.format = d.Format;
    g.shots.push_back(std::move(shot));
}

// Hands the staging copies the GPU has finished to a background thread, which compresses and writes them.
// This runs at Present: it never waits for the GPU, the disk or another writer. Caller holds g.m.
void capture_write(ID3D11DeviceContext* c)
{
    constexpr uint32_t kInFlight = 4; // pictures copied out and not yet on disk; the rest stay in their staging copies
    static std::mutex lists; // the two description files
    for (size_t i = 0; i < g.shots.size() && g.cap_in_flight.load() < kInFlight;) {
        auto& s = g.shots[i];
        D3D11_MAPPED_SUBRESOURCE m{};
        if (c->Map(s.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) == DXGI_ERROR_WAS_STILL_DRAWING) { ++i; continue; }
        if (m.pData) {
            // The shared HDR picture uses a typeless texture with an FP16 view.
            const uint32_t bpp = typeless_of(s.format) == DXGI_FORMAT_R16G16B16A16_TYPELESS ? 8u : 4u;
            const uint32_t row_bytes = s.w * bpp;
            char line[400];
            const int n = s.blend.color ? snprintf(line, sizeof line,
                "{\"api\":\"DX11\",\"frame\":%llu,\"color\":%llu,\"shader\":%llu,\"width\":%u,\"height\":%u,\"format\":%u,\"band_rows\":%u}\r\n",
                s.frame, s.blend.color, s.blend.shader, s.w, s.blend.height, unsigned(s.format), s.h / 8) : snprintf(line, sizeof line, "{\"frame\": %llu, \"kind\": \"%s%d\", \"width\": %u, \"height\": %u, \"format\": %u, \"method\": \"%s\"}\r\n",
                                   static_cast<unsigned long long>(s.frame), s.kind < 0 ? "hudfree" : "before-draw", s.kind < 0 ? 0 : s.kind, s.w, s.h,
                                   static_cast<unsigned>(s.format), g.method);
            wchar_t name[96];
            if (s.blend.color) swprintf_s(name, L"scene-blend-%llu-%llu-%llu", s.frame, s.blend.color, s.blend.shader);
            else if (s.kind < 0) swprintf_s(name, L"pre-interface-%05llu-hudfree", static_cast<unsigned long long>(s.frame));
            else swprintf_s(name, L"pre-interface-%05llu-before-draw%d", static_cast<unsigned long long>(s.frame), s.kind);
            std::vector<uint8_t> pixels(size_t(row_bytes) * s.h);
            for (uint32_t y = 0; y < s.h; ++y)
                std::memcpy(pixels.data() + size_t(y) * row_bytes, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, row_bytes);
            c->Unmap(s.staging.Get(), 0);
            const capture::codec::Plane plane{static_cast<uint32_t>(s.format), s.w, s.h, row_bytes, pixels.size()};
            // Blends are worked out from two nearly equal pictures, so those bands are kept exactly.
            const auto content = s.blend.color ? capture::codec::Content::Data : capture::codec::Content::Picture;
            auto job = [dir = g.cap_dir, picture = std::wstring(name), pixels = std::move(pixels), plane, content,
                        text = std::string(line, n > 0 && n < int(sizeof line) ? size_t(n) : 0),
                        list = std::wstring(s.blend.color ? L"\\scene-blends.jsonl" : L"\\pre-interface.json")] {
                const auto saved = capture::SavePicture(dir, picture, plane, content, pixels.data());
                if (saved) {
                    g.cap_written.fetch_add(1);
                    g.cap_bytes.fetch_add(saved.bytes);
                    std::lock_guard<std::mutex> lock(lists);
                    FILE* f = nullptr;
                    if (!text.empty() && _wfopen_s(&f, (dir + list).c_str(), L"ab") == 0 && f) {
                        std::fwrite(text.data(), 1, text.size(), f);
                        std::fclose(f);
                    }
                }
                g.cap_in_flight.fetch_sub(1);
            };
            g.cap_in_flight.fetch_add(1);
            if (!background::Submit(std::move(job))) {
                g.cap_in_flight.fetch_sub(1);
                return; // the staging copy is still there: next Present
            }
        }
        g.shots.erase(g.shots.begin() + std::ptrdiff_t(i));
    }
}

void skip(const char* why) // caller holds g.m
{
    ++g.skipped;
    if (std::strcmp(g.why, why)) {
        strncpy_s(g.why, why, _TRUNCATE);
        na::eventlog::Emit("hud_free11", "HUD-free picture skipped: %s", why);
    }
}

// A texture like `like` (size, format family), render-target capable, on its device.
bool ensure(ComPtr<ID3D11Texture2D>& t, ID3D11Texture2D* like, bool rt)
{
    D3D11_TEXTURE2D_DESC d{};
    like->GetDesc(&d);
    if (t) {
        D3D11_TEXTURE2D_DESC c{};
        t->GetDesc(&c);
        if (c.Width == d.Width && c.Height == d.Height && typeless_of(c.Format) == typeless_of(d.Format)) return true;
        t.Reset();
    }
    ComPtr<ID3D11Device> dev;
    like->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC n{};
    n.Width = d.Width; n.Height = d.Height; n.MipLevels = 1; n.ArraySize = 1;
    n.Format = typeless_of(d.Format);
    n.SampleDesc = {1, 0};
    n.Usage = D3D11_USAGE_DEFAULT;
    n.BindFlags = D3D11_BIND_SHADER_RESOURCE | (rt ? D3D11_BIND_RENDER_TARGET : 0u);
    return dev && SUCCEEDED(dev->CreateTexture2D(&n, nullptr, &t));
}

// Our picture, like `like`: an image shared with the presenter's D3D12 device when one is set.
bool ensure_picture(ID3D11Texture2D* like) // caller holds g.m
{
    if (!g.effects) return ensure(g.picture, like, true);
    D3D11_TEXTURE2D_DESC d{};
    like->GetDesc(&d);
    if (g.shared_picture) {
        const auto& c = g.shared_picture->Description();
        if (c.width == d.Width && c.height == d.Height && c.format == typeless_of(d.Format)) return true;
        g.retired.push_back(g.shared_picture); // the presenter may still read it this frame
        if (g.retired.size() > 4) g.retired.erase(g.retired.begin());
        g.shared_picture.reset(); g.picture.Reset(); g.picture_rtv.Reset(); g.rtv_format = DXGI_FORMAT_UNKNOWN;
    }
    ComPtr<ID3D11Device> dev;
    like->GetDevice(&dev);
    auto t = std::make_shared<na::native_d3d11::SharedTexture>();
    na::native_d3d11::ImageDesc id{d.Width, d.Height, typeless_of(d.Format), false};
    if (!dev || FAILED(t->Create(dev.Get(), g.effects.Get(), id))) return false;
    g.shared_picture = t;
    g.picture = t->Native();
    return true;
}

ComPtr<ID3D11Resource> bound_rt0(ID3D11DeviceContext* c, DXGI_FORMAT* view_format = nullptr)
{
    ComPtr<ID3D11RenderTargetView> v;
    c->OMGetRenderTargets(1, &v, nullptr);
    ComPtr<ID3D11Resource> r;
    if (v) {
        v->GetResource(&r);
        if (view_format) { D3D11_RENDER_TARGET_VIEW_DESC d{}; v->GetDesc(&d); *view_format = d.Format; }
    }
    return r;
}

bool blend_enabled(ID3D11DeviceContext* c)
{
    ComPtr<ID3D11BlendState> b;
    FLOAT f[4];
    UINT mask = 0;
    c->OMGetBlendState(&b, f, &mask);
    if (!b) return false;
    D3D11_BLEND_DESC d{};
    b->GetDesc(&d);
    return d.RenderTarget[0].BlendEnable != FALSE;
}

// hudfree/sheet-redraw's second draw: the sheet's contents swapped for the pre-HUD copy, the same draw into our picture.
void redraw(ID3D11DeviceContext* c, const draw_replay::DrawArgs& a, IssueDraw issue, void* user) // caller holds g.m
{
    if (a.indirect) { skip("the game's final draw takes its arguments from the graphics card (indirect), so it cannot be run again"); return; }
    if (g.pre_over) { skip("the picture switches between scene and interface draws too often in one frame to copy it each time"); return; }
    if (!g.pre_taken) { skip("the HUD sheet was not copied before its first HUD draw this frame"); return; }
    ComPtr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ComPtr<ID3D11DepthStencilView> dsv;
    ID3D11RenderTargetView* raw[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, raw, dsv.GetAddressOf());
    UINT count = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) { rtvs[i].Attach(raw[i]); if (raw[i]) count = i + 1; }
    if (count != 1 || !raw[0]) { skip("the final draw writes more than one picture"); return; }
    ComPtr<ID3D11Resource> shown;
    raw[0]->GetResource(&shown);
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    raw[0]->GetDesc(&vd);
    ComPtr<ID3D11Texture2D> shown_t;
    if (FAILED(shown.As(&shown_t))) { skip("the shown picture is not a 2D texture"); return; }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (!ensure_picture(shown_t.Get())) { skip("the HUD-free picture could not be made"); return; }
    if (!g.picture_rtv || g.rtv_format != vd.Format) {
        g.picture_rtv.Reset();
        D3D11_RENDER_TARGET_VIEW_DESC pv{};
        pv.Format = vd.Format;
        pv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateRenderTargetView(g.picture.Get(), &pv, &g.picture_rtv))) { skip("no render-target view for the HUD-free picture"); return; }
        g.rtv_format = vd.Format;
    }
    if (!g.sheet_res || !g.save) { skip("the HUD sheet has gone"); return; }
    na::native11::OwnWorkScope own;
    c->CopyResource(g.save.Get(), g.sheet_res.Get());        // the sheet as the HUD left it
    c->CopyResource(g.sheet_res.Get(), g.pre.Get());         // the sheet before any HUD draw
    if (blend_enabled(c)) c->CopyResource(g.picture.Get(), shown.Get()); // the same background under a blended draw
    ID3D11RenderTargetView* ours = g.picture_rtv.Get();
    c->OMSetRenderTargets(1, &ours, dsv.Get());
    issue(c, a, user);
    c->OMSetRenderTargets(count, raw, dsv.Get());                 // the game's own targets back
    c->CopyResource(g.sheet_res.Get(), g.save.Get());        // and its sheet, before its own draw reads it
    full_hud::Finish(c, g.effects.Get(), g.sheet_res.Get(), a, issue, user);
    g.taken = true;
}

} // namespace

void SetWanted(bool on) { g.wanted.store(on, std::memory_order_release); }
// Also while Frame Generation is Off because this picture was missing: the menu unlocks it once one is made.
bool Wanted() { return na::present::FrameGenLooking() || g.wanted.load(std::memory_order_acquire) || g.capturing.load(std::memory_order_acquire); }

void CaptureFrames(const wchar_t* dir, uint32_t frames)
{
    if (!dir || !*dir || !frames) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.capturing.load(std::memory_order_relaxed)) return;
    g.sampled_blends.clear();
    g.cap_dir = dir;
    g.cap_frames = frames > 8 ? 8 : frames;
    g.cap_draws = 0;
    g.capturing.store(true, std::memory_order_release);
    na::eventlog::Emit("hud_free11", "capture: the shown picture before its first %u draws and the HUD-free picture, for %u frames, to the capture folder",
                       kCaptureDraws, g.cap_frames);
}

bool CapturingSceneDraws() { return g.capturing.load(std::memory_order_acquire); }

void CaptureSceneDraw(ID3D11DeviceContext* c, uint64_t frame, uint64_t expected_color,
                      uint64_t (*identity)(ID3D11DeviceChild*), void (*draw)(void*), void* user)
{
    State::Shot shot;
    ComPtr<ID3D11Texture2D> target;
    auto copy_bands = [&](UINT half) {
        na::native11::OwnWorkScope own;
        const UINT rows = shot.h / 8;
        for (UINT i = 0; i < 4; ++i) {
            const UINT y = capture::scene_blend::BandStart(shot.blend.height, rows, i);
            const D3D11_BOX box{0, y, 0, shot.w, y + rows, 1};
            c->CopySubresourceRegion(shot.staging.Get(), 0, 0, (half * 4 + i) * rows, 0, target.Get(), 0, &box);
        }
    };
    auto prepare = [&] {
        std::lock_guard<std::mutex> lock(g.m);
        if (!g.cap_frames || g.sampled_blends.size() >= capture::scene_blend::kMaxPairs) return false;
        if (!blend_enabled(c)) return false;
        ComPtr<ID3D11RenderTargetView> view;
        c->OMGetRenderTargets(1, &view, nullptr);
        D3D11_RENDER_TARGET_VIEW_DESC v{};
        if (!view) return false;
        view->GetDesc(&v);
        if (v.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || v.Texture2D.MipSlice) return false;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        if (reinterpret_cast<uint64_t>(resource.Get()) != expected_color || FAILED(resource.As(&target))) return false;
        ComPtr<ID3D11PixelShader> ps;
        c->PSGetShader(&ps, nullptr, nullptr);
        if (!ps) return false;
        const uint64_t color = identity(resource.Get()), shader = identity(ps.Get());
        if (!color || !shader) return false;
        for (const auto& old : g.sampled_blends) if (old.color == color && old.shader == shader) return false;
        D3D11_TEXTURE2D_DESC d{};
        target->GetDesc(&d);
        switch (typeless_of(v.Format)) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: break;
        default: return false;
        }
        if (d.SampleDesc.Count != 1 || d.Height < 8) return false;
        shot.blend = {color, shader, d.Height};
        shot.w = d.Width; shot.h = capture::scene_blend::BandRows(d.Height) * 8;
        shot.format = v.Format; shot.frame = frame;
        d.Height = shot.h;
        d.MipLevels = d.ArraySize = 1;
        d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.BindFlags = d.MiscFlags = 0;
        ComPtr<ID3D11Device> device;
        c->GetDevice(&device);
        na::native11::OwnWorkScope own;
        if (FAILED(device->CreateTexture2D(&d, nullptr, &shot.staging))) return false;
        g.sampled_blends.push_back(shot.blend);
        return true;
    };
    const bool sample = prepare();
    if (sample) copy_bands(0);
    draw(user);
    if (sample) {
        copy_bands(1);
        std::lock_guard<std::mutex> lock(g.m);
        g.shots.push_back(std::move(shot));
    }
}

void BeforeDraw(ID3D11DeviceContext* c, const DrawFacts& f, const draw_replay::DrawArgs& a, IssueDraw issue, void* user)
{
    if (!Wanted() || !c || !f.rt0) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (g.capturing.load(std::memory_order_relaxed) && g.cap_frames && f.rt0 == f.shown && g.cap_draws < kCaptureDraws) {
        ComPtr<ID3D11Resource> shown = bound_rt0(c);
        capture_copy(c, shown.Get(), int(g.cap_draws), f.game_frame);
        ++g.cap_draws;
    }
    if (g.recording) {
        Op op;
        op.blend = blend_enabled(c);
        op.depth = f.depth;
        op.out.push_back({f.rt0, f.rt_w, f.rt_h});
        op.pso = 1;
        op.recording = g.frame;
        g.ops.push_back(std::move(op));
        if (g.ops.size() > 200000) { g.recording = false; g.ops.clear(); } // a runaway frame is not learned
    }
    if (!g.learned) return;
    const uint64_t target = g.carrier ? g.carrier : f.shown;
    if (g.variant == na::fglive::HudVariant::Snapshot) {
        if (f.rt0 != target) return;
        if (g.shown_draws++ != g.snap_k + g.split.skip || g.taken) {
            if (g.taken && !f.depth) full_hud::Draw(c, a, issue, user);
            return;
        }
        ComPtr<ID3D11Resource> shown = bound_rt0(c);
        ComPtr<ID3D11Texture2D> t;
        if (!shown || FAILED(shown.As(&t))) { skip("the shown picture is not a 2D texture"); return; }
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.SampleDesc.Count != 1) { skip("the shown picture is multisampled"); return; }
        if (!ensure_picture(t.Get())) { skip("the HUD-free picture could not be made"); return; }
        na::native11::OwnWorkScope own;
        c->CopyResource(g.picture.Get(), shown.Get());
        g.taken = true;
        if (!g.carrier) full_hud::Begin(c, g.picture.Get());
        if (!f.depth) full_hud::Draw(c, a, issue, user);
        return;
    }
    if (na::fglive::UsesSheet(g.variant) && f.rt0 == g.sheet) {
        // The sheet also carries the scene: the copy is taken wherever an interface-like draw follows a write
        // that was not one, so the last copy before the final draw is the picture without its interface.
        if (g.taken) return;
        const bool interface_like = !f.depth && blend_enabled(c);
        if (g.edge.Draw(interface_like)) { g.streak.Begin(); g.pre_taken = false; full_hud::Dropped(); } // a new run: an older copy is not this run's
        if (!interface_like || !g.streak.Draw(g.split.skip)) {                       // the copy is taken `skip` draws into the run
            if (g.pre_taken && !f.depth) full_hud::Draw(c, a, issue, user);
            return;
        }
        if (g.pre_copies >= na::fglive::kMaxRunCopies) { g.pre_over = true; g.pre_taken = false; return; }
        ComPtr<ID3D11Resource> sheet = bound_rt0(c);
        ComPtr<ID3D11Texture2D> t;
        if (!sheet || FAILED(sheet.As(&t)) || !ensure(g.pre, t.Get(), false) || !ensure(g.save, t.Get(), false)) {
            skip("the HUD sheet's copies could not be made"); return;
        }
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.SampleDesc.Count != 1) { skip("the picture that holds scene and interface is multisampled"); return; }
        g.sheet_res = sheet;
        na::native11::OwnWorkScope own;
        c->CopyResource(g.pre.Get(), sheet.Get());
        g.pre_taken = true;
        ++g.pre_copies;
        full_hud::Begin(c, g.pre.Get());
        full_hud::Draw(c, a, issue, user);
        return;
    }
    if (na::fglive::UsesSheet(g.variant)) {
        if (f.rt0 != target) return;
        if (g.shown_draws++ != g.final_k || g.taken) return;
        if (f.depth) { skip("the final draw uses a depth buffer"); return; }
        redraw(c, a, issue, user);
    }
}

// A compute step on the immediate context: noted while a frame is learned, and the copy before the one that lays the interface on.
void BeforeDispatch(ID3D11DeviceContext* c)
{
    if (!Wanted() || !c) return;
    std::lock_guard<std::mutex> lock(g.m);
    const bool here = g.learned && g.variant == na::fglive::HudVariant::BeforePass && !g.taken;
    if (!g.recording && !here) return;
    ComPtr<ID3D11ComputeShader> shader;
    c->CSGetShader(&shader, nullptr, nullptr);
    const uint64_t pso = reinterpret_cast<uint64_t>(shader.Get());
    if (!pso || (here && !g.recording && (pso != g.pass.pso || g.pass_seen++ != g.pass.ordinal))) return;
    constexpr UINT kWrites = D3D11_PS_CS_UAV_REGISTER_COUNT, kReads = 32;
    ID3D11UnorderedAccessView* writes[kWrites]{};
    ID3D11ShaderResourceView* reads[kReads]{};
    c->CSGetUnorderedAccessViews(0, kWrites, writes);
    c->CSGetShaderResources(0, kReads, reads);
    Op op;
    ComPtr<ID3D11Texture2D> under, laid;
    const uint64_t wanted = here && g.split.skip < g.pass.count ? g.pass.sources[g.split.skip] : 0;
    const auto look = [&](ID3D11View* v, Outs& list, bool write) {
        if (!v) return;
        ComPtr<ID3D11Resource> r;
        ComPtr<ID3D11Texture2D> t;
        v->GetResource(&r);
        v->Release();
        if (!r || FAILED(r.As(&t))) return;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        const uint64_t id = reinterpret_cast<uint64_t>(r.Get());
        list.push_back({id, d.Width, d.Height, static_cast<uint32_t>(typeless_of(d.Format))});
        if (write && id == g.carrier) laid = t;
        if (!write && wanted && id == wanted) under = t;
    };
    for (auto* v : writes) look(v, op.out, true);
    for (auto* v : reads) look(v, op.in, false);
    if (g.recording) {
        op.compute = true;
        op.pso = pso;
        op.recording = g.frame;
        g.ops.push_back(std::move(op));
        return;
    }
    if (g.split.skip >= g.pass.count || !laid) return;
    if (!wanted) under = laid;
    if (!under) { skip("the picture under the interface is not read by the compute step this frame"); return; }
    D3D11_TEXTURE2D_DESC a{}, b{};
    under->GetDesc(&a);
    laid->GetDesc(&b);
    if (a.SampleDesc.Count != 1 || a.Width != b.Width || a.Height != b.Height || typeless_of(a.Format) != typeless_of(b.Format)) { skip("the picture under the interface changed since it was learned"); return; }
    if (!ensure_picture(under.Get())) { skip("the HUD-free picture could not be made"); return; }
    na::native11::OwnWorkScope own;
    c->CopySubresourceRegion(g.picture.Get(), 0, 0, 0, 0, under.Get(), 0, nullptr);
    g.taken = true;
}

void BeforeCopy(ID3D11Resource* into, ID3D11Resource* whole_source)
{
    if (!Wanted() || !into) return;
    const uint64_t dst = reinterpret_cast<uint64_t>(into);
    std::lock_guard<std::mutex> lock(g.m);
    if (g.learned && na::fglive::UsesSheet(g.variant) && dst == g.sheet && !g.taken) {
        g.edge.Other();      // a copy into the picture: what was copied from it before is no longer its scene
        g.pre_taken = false;
        full_hud::Dropped();
    }
    if (!g.recording) return;
    Op op;
    op.transfer = true;
    ComPtr<ID3D11Texture2D> to, from;
    D3D11_TEXTURE2D_DESC a{}, b{};
    if (SUCCEEDED(into->QueryInterface(IID_PPV_ARGS(&to)))) to->GetDesc(&a);
    if (whole_source && SUCCEEDED(whole_source->QueryInterface(IID_PPV_ARGS(&from)))) from->GetDesc(&b);
    if (from && a.Width == b.Width && a.Height == b.Height) op.in.push_back({reinterpret_cast<uint64_t>(whole_source), b.Width, b.Height, static_cast<uint32_t>(typeless_of(b.Format))});
    op.out.push_back({dst, a.Width, a.Height, static_cast<uint32_t>(typeless_of(a.Format))});
    op.recording = g.frame;
    g.ops.push_back(std::move(op));
}

void OnExecuteList(const uint64_t* writes, size_t count, bool known)
{
    if (!Wanted()) return;
    std::lock_guard<std::mutex> lock(g.m);
    auto hits = [&](uint64_t id) {
        if (!known) return true;
        for (size_t i = 0; i < count; ++i) if (writes[i] == id) return true;
        return false;
    };
    if (g.recording) {
        Op op;
        op.listed = true;
        op.unknown = !known;
        op.recording = g.frame;
        for (size_t i = 0; i < count; ++i) op.out.push_back({writes[i], 0, 0});
        g.ops.push_back(std::move(op));
    }
    if (!g.learned || g.taken) return; // after the copy, anything drawn counts as interface (the paste rule keeps it)
    if (g.variant == na::fglive::HudVariant::Snapshot) {
        const uint64_t target = g.carrier ? g.carrier : g.shown_id;
        if (g.shown_draws >= g.snap_k && target && hits(target)) g.list_hit = true; // after the scene, before the copy point
    } else if (g.variant == na::fglive::HudVariant::SheetRedraw) {
        if (g.sheet && hits(g.sheet)) g.list_hit = true;
    } else if (g.variant == na::fglive::HudVariant::SheetAfterScene) {
        if (g.sheet && hits(g.sheet)) { g.edge.Other(); g.pre_taken = false; full_hud::Dropped(); } // scene work from a list: the next interface run is copied afresh
    }
}

namespace {
constexpr const char* kDeferredVerdict =
    "The shown picture is also drawn from deferred command lists (multithreaded DX11), which the HUD-free methods cannot follow: real frames only";

// Learning with the deferred command lists of the recorded frame: the variant from the immediate
// context's own ops, then refused when a list writes where the copy would bake it in. Caller holds g.m.
na::fglive::Interface learn(const uint64_t frame_id, uint32_t shown_w, uint32_t shown_h, bool* deferred)
{
    std::vector<Op> plain;
    std::vector<size_t> at;
    const auto take = [&](bool compute) {
        plain.clear(); at.clear();
        plain.reserve(g.ops.size());
        for (size_t i = 0; i < g.ops.size(); ++i)
            if (!g.ops[i].listed && (compute || !g.ops[i].compute)) { plain.push_back(g.ops[i]); at.push_back(i); }
    };
    auto list_writes = [&](size_t from, size_t to, uint64_t id) { // a list in g.ops[from, to) writes `id` (or its writes are unknown)
        for (size_t i = from; i < to && i < g.ops.size(); ++i) {
            const Op& o = g.ops[i];
            if (!o.listed) continue;
            if (o.unknown) return true;
            for (const auto& w : o.out) if (w.id == id) return true;
        }
        return false;
    };
    const bool again = g.cover_barred_until.Over(g.frame, GetTickCount64());
    take(false);
    auto r = na::fglive::FindInterface(plain, frame_id, shown_w, shown_h, again);
    if (r.variant == na::fglive::HudVariant::None && again) { // with the compute steps in it: one of them may lay the interface on
        take(true);
        auto with = na::fglive::FindInterface(plain, frame_id, shown_w, shown_h, true);
        if (with.variant == na::fglive::HudVariant::BeforePass) r = with; else take(false);
    }
    const uint64_t shown = r.target;
    const auto v = r.variant;
    *deferred = false;
    if (v == na::fglive::HudVariant::SheetRedraw) {
        *deferred = list_writes(0, at[r.sheet.final_op], r.sheet.sheet);
    } else if (v == na::fglive::HudVariant::SheetAfterScene) {
        *deferred = list_writes(at[r.sheet.run_start], at[r.sheet.final_op], r.sheet.sheet); // a list inside the interface run
    } else if (v == na::fglive::HudVariant::Snapshot) {
        size_t scene = r.snap.first_hud_op; // the scene's write: the last write to the shown picture before the interface
        while (scene-- > 0) {
            bool hit = false;
            for (const auto& o : plain[scene].out) if (o.id == shown) hit = true;
            if (hit) break;
        }
        const size_t from = scene < plain.size() ? at[scene] + 1 : 0;
        *deferred = list_writes(from, at[r.snap.first_hud_op], shown);
    } else if (v == na::fglive::HudVariant::BeforePass) {
        *deferred = list_writes(at[r.pass.op], g.ops.size(), shown); // drawn on after the compute step
    } else {
        *deferred = list_writes(0, g.ops.size(), shown);
    }
    if (*deferred) {
        na::eventlog::Emit("hud_free11", "deferred command lists write the shown picture or its sheet where the copy would keep them; from the immediate "
                           "context's draws alone the frame would have been learned as: %s", na::fglive::HudVariantName(v));
        r.variant = na::fglive::HudVariant::None;
    }
    return r;
}
} // namespace

void OnPresent(ID3D11DeviceContext* immediate, uint64_t shown, uint32_t shown_w, uint32_t shown_h, uint64_t game_frame)
{
    if (g.capturing.load(std::memory_order_acquire) && immediate) {
        std::lock_guard<std::mutex> lock(g.m);
        if (g.cap_frames) {
            if (g.learned && g.taken && !g.list_hit && g.picture) capture_copy(immediate, g.picture.Get(), -1, game_frame);
            --g.cap_frames;
            g.cap_draws = 0;
        }
        capture_write(immediate);
        if (!g.cap_frames && g.shots.empty() && !g.cap_in_flight.load()) {
            g.capturing.store(false, std::memory_order_release);
            na::eventlog::Emit("hud_free11", "capture written: %llu pictures, %.1f MB", static_cast<unsigned long long>(g.cap_written.exchange(0)), double(g.cap_bytes.exchange(0)) / 1048576.0);
        }
    }
    if (!Wanted()) {
        std::lock_guard<std::mutex> lock(g.m);
        g.retry.playing = false;
        g.remade.Unwatched();
        g.fresh = false; g.recording = false; g.ops.clear();
        g.shown_draws = g.pass_seen = 0; g.taken = g.pre_taken = g.list_hit = g.pre_over = false;
        g.pre_copies = 0; g.edge.Reset();
        full_hud::Dropped(); full_hud::EndFrame();
        return;
    }
    std::lock_guard<std::mutex> lock(g.m);
    ++g.frame;
    g.retry.Observe(na::present::HudGameplayRequested(), g.learn_after);
    g.shown_id = shown;
    g.remade.Size(shown_w, shown_h, GetTickCount64());
    if (g.recording) { // the recorded frame ends here: learn it
        g.recording = false;
        ++g.learn_attempts;
        bool deferred = false;
        const auto found = learn(shown, shown_w, shown_h, &deferred);
        const na::fglive::Sheet& sheet = found.sheet;
        const na::fglive::Snapshot& snap = found.snap;
        g.variant = found.variant;
        g.carrier = g.variant == na::fglive::HudVariant::BeforePass || found.target != shown ? found.target : 0;
        g.unsure = found.unsure;
        g.judging = g.unsure;
        g.searched = false;
        if (found.target != shown)
            na::eventlog::Emit("hud_free11", "the game finishes its picture elsewhere and copies it to the screen: the interface is looked for there (hudfree/carried-by-a-copy)");
        const auto start_direct = [&](uint32_t places) { // where the copy belongs is searched as in a sheet when it is not sure
            na::referee_ledger::EndHudSearch(g.split, false);
            g.split.Start(places, 0, na::fglive::CoverLimit(.25f, na::referee::belief::InterfaceShare()));
            g.blur.Reset();
            g.researches = 0;
            g.cover.Reset();
            g.watch.Reset();
        };
        const bool barred = g.variant == na::fglive::HudVariant::None && !g.cover_barred_until.Over(g.frame, GetTickCount64()) &&
            (sheet.verdict == na::fglive::SheetVerdict::Found || na::fglive::SheetAfterSceneFits(sheet));
        if (deferred) {
            snprintf(g.verdict, sizeof g.verdict, "%s", kDeferredVerdict);
            g.learn_after.Set(g.frame, g.retry.Next(), GetTickCount64()); // a loading screen's layout: play is looked at at once
        } else if (na::fglive::UsesSheet(g.variant)) {
            g.sheet = sheet.sheet;
            g.final_k = 0;
            size_t plain_index = 0; // sheet.final_op counts the immediate context's own operations (command lists left out)
            for (size_t i = 0; i < g.ops.size() && plain_index < sheet.final_op; ++i) {
                if (g.ops[i].listed || g.ops[i].compute) continue;
                ++plain_index;
                if (!g.ops[i].compute && !g.ops[i].transfer && !g.ops[i].out.empty() && g.ops[i].out[0].id == found.target) ++g.final_k;
            }
            g.cover.Reset();
            {   // the split found before is tried first when the run looks the same
                const auto* const before = g.known.Find(sheet.run);
                na::referee_ledger::EndHudSearch(g.split, false);
                g.split.Start(sheet.run, before ? before->skip : 0, na::fglive::CoverLimit(.25f, na::referee::belief::InterfaceShare()), before && before->proven, before != nullptr);
                g.blur.Reset();
                if (before && before->run == sheet.run && g.split.SettleAtProven()) {
                    g.cover.StartAgain();
                    na::eventlog::Emit("hud_split", "api=dx11 the same frame is back: the proven copy point is used at once (%u draws into the run of %u)", g.split.skip, g.split.run);
                }
                g.researches = 0;
            }
            const char* shape = g.variant == na::fglive::HudVariant::SheetRedraw ?
                na::fglive::SheetWhy(sheet.verdict) : na::fglive::SheetAfterSceneWhy(sheet);
            snprintf(g.verdict, sizeof g.verdict, "%s (%u interface draws)", shape, sheet.run);
        } else if (barred) {
            snprintf(g.verdict, sizeof g.verdict, "No generated pictures: what was separated as interface covered most of the screen (%.0f%%), so it is not an interface; "
                     "looked for again later", double(g.cover.last_share) * 100.0);
            g.retry.Reset();
            g.learn_after.Set(g.frame, 600, GetTickCount64());
        } else if (g.variant == na::fglive::HudVariant::Snapshot) {
            g.snap_k = snap.draws_before;
            start_direct(snap.run);
            snprintf(g.verdict, sizeof g.verdict, "%s (sheet: %s)", na::fglive::SnapshotWhy(snap.verdict), na::fglive::SheetWhy(sheet.verdict));
        } else if (g.variant == na::fglive::HudVariant::BeforePass) {
            g.pass = found.pass;
            start_direct(found.pass.count);
            snprintf(g.verdict, sizeof g.verdict, "the interface is laid on by a compute step: the picture under it is copied just before (%u places to look)", found.pass.count);
        } else {
            snprintf(g.verdict, sizeof g.verdict, "No generated pictures: the HUD could not be separated (sheet: %s; interface on the shown picture: %s; over the scene: %s)",
                     na::fglive::SheetWhy(sheet.verdict), na::fglive::SnapshotWhy(snap.verdict), na::fglive::SheetAfterSceneWhy(sheet));
            g.learn_after.Set(g.frame, g.retry.Next(), GetTickCount64());
        }
        g.learned = g.variant != na::fglive::HudVariant::None ? 1u : 0u;
        if (g.learned) { g.retry.Reset(); na::present::NoteHudRelearn(); }
        snprintf(g.method, sizeof g.method, "%s", na::fglive::HudVariantName(g.variant));
        na::eventlog::Emit("hud_free11", "learn attempt %llu over %zu ops: %s -> %s", static_cast<unsigned long long>(g.learn_attempts), g.ops.size(),
                           g.method, g.verdict);
        if (!g.learned && !deferred && (g.learn_attempts <= 3 || g.learn_attempts % 10 == 0)) { // the shape that fitted no variant, in full
            char shape[300];
            na::fglive::ShapeSheet(g.ops, sheet, shown, shape, sizeof shape);
            char* order = std::strstr(shape, " order{"); // two lines: the event log cuts long ones
            if (order) *order++ = 0;
            na::eventlog::Emit("hud_shape", "attempt=%llu sheet_verdict=%d snapshot_verdict=%d %s", static_cast<unsigned long long>(g.learn_attempts),
                               int(sheet.verdict), int(snap.verdict), shape);
            if (order) na::eventlog::Emit("hud_shape", "attempt=%llu %s", static_cast<unsigned long long>(g.learn_attempts), order);
            na::fglive::ShapeTail(g.ops, shown, sheet.sheet, 9, shape, sizeof shape);
            na::eventlog::Emit("hud_shape", "attempt=%llu shown=%ux%u last_writes: %s", static_cast<unsigned long long>(g.learn_attempts), shown_w, shown_h, shape);
        }
        g.ops.clear();
        g.frames_without = 0;
    } else if (g.learned) { // a learned frame: was the picture taken?
        g.fresh = g.taken && !g.list_hit;
        if (!g.fresh) full_hud::Dropped();
        else if (g.variant == na::fglive::HudVariant::Snapshot) full_hud::FinishDirect(immediate, g.effects.Get());
        if (g.fresh) { ++g.pictures; g.frames_without = 0; g.remade.Missed(true); }
        else {
            skip(g.list_hit ? "a deferred command list drew into the shown picture (or the HUD sheet) before the copy point this frame"
                 : g.pre_over ? "the picture switches between scene and interface draws too often in one frame to copy it each time"
                 : g.variant == na::fglive::HudVariant::BeforePass ? "the compute step that lays the interface on was not seen this frame"
                 : g.variant != na::fglive::HudVariant::Snapshot ? "no HUD sheet or final draw was seen this frame (menu, loading or cutscene)"
                                                                     : "the interface's first draw on the shown picture was not seen this frame");
            ++g.frames_without;
            if (g.remade.Missed(false) || g.frames_without >= (g.retry.playing ? 12u : 120u)) {
                na::referee_ledger::EndHudSearch(g.split, false);
                na::present::NoteHudRelearn();
                ++g.relearns;
                g.learned = 0;
                g.variant = na::fglive::HudVariant::None;
                g.sheet_res.Reset();
                g.learn_after.Clear(g.frame);
                snprintf(g.verdict, sizeof g.verdict, "The HUD is being learned again (the frame's shape changed).");
                na::eventlog::Emit("hud_free11", "relearning (%llu): no HUD-free picture for %u frames", static_cast<unsigned long long>(g.relearns), g.frames_without);
            }
        }
    }
    g.full = full_hud::EndFrame() && g.fresh;
    g.shown_draws = g.pass_seen = 0;
    g.taken = g.pre_taken = g.list_hit = g.pre_over = false;
    g.pre_copies = 0;
    g.edge.Reset();
    if (!g.learned && g.learn_after.Over(g.frame, GetTickCount64())) { g.recording = true; g.ops.clear(); }
}

void BeforeHandOver()
{
    if (!Wanted()) return;
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.learned || g.recording || g.variant != na::fglive::HudVariant::Snapshot || !g.taken || g.list_hit || !g.picture) return;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> immediate;
    g.picture->GetDevice(&device);
    device->GetImmediateContext(&immediate);
    full_hud::FinishDirect(immediate.Get(), g.effects.Get()); // OnPresent finds it done
}

ID3D11Texture2D* Picture(const char** why)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (g.fresh && g.picture) { g.fresh = false; return g.picture.Get(); }
    thread_local char t_why[320];
    strncpy_s(t_why, g.learned ? g.why : g.verdict, _TRUNCATE);
    if (why) *why = t_why;
    return nullptr;
}

bool EffectsFullSize(ID3D12Resource** drawn, ID3D12Resource** keep)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (!g.full) return false;
    g.full = false;
    return full_hud::Pair(drawn, keep);
}

void SetEffectsDevice(ID3D12Device* device)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (g.effects.Get() == device) return;
    g.effects = device;
    full_hud::Release(); // its pictures are shared with the device before
    if (g.shared_picture) g.retired.push_back(g.shared_picture);
    g.shared_picture.reset(); g.picture.Reset(); g.picture_rtv.Reset(); g.rtv_format = DXGI_FORMAT_UNKNOWN;
}

ID3D12Resource* EffectsPicture(const char** why)
{
    std::lock_guard<std::mutex> lock(g.m);
    if (g.fresh && g.shared_picture) { g.fresh = false; return g.shared_picture->Effects(); }
    thread_local char t_why[320];
    strncpy_s(t_why, !g.effects ? "the HUD-free picture is not shared with the presenter (no DX11 proxy chain)" : g.learned ? g.why : g.verdict, _TRUNCATE);
    if (why) *why = t_why;
    return nullptr;
}

namespace {
// The variant is dropped by the picture. Caller holds g.m.
void drop_by_picture(const char* what)
{
    na::eventlog::Emit("hud_free11", "%s dropped by the picture: %s", g.method, what);
    g.learned = 0;
    g.variant = na::fglive::HudVariant::None;
    g.sheet_res.Reset();
    const bool covered = g.split.ScreenCovered() || g.cover.last_share > .9f; // an effect over the whole screen: no verdict on the interface, asked again soon
    g.cover_barred_until.Set(g.frame, covered ? 120 : 1800, GetTickCount64()); // not taken again for a while: a full-screen map or pause screen ends, a wrong reading does not
    g.learn_after.Set(g.frame, covered ? 120 : 600, GetTickCount64());
    snprintf(g.verdict, sizeof g.verdict, "No generated pictures: what was separated as interface covered most of the screen (%.0f%%), so it is not an interface; "
             "looked for again later", double(g.cover.last_share > g.split.last_share ? g.cover.last_share : g.split.last_share) * 100.0);
    snprintf(g.method, sizeof g.method, "%s", na::fglive::HudVariantName(g.variant));
}
} // namespace

uint32_t JudgeCover(uint64_t interface_px, uint64_t total_px, uint32_t frames)
{
    using na::fglive::SplitSearch;
    using na::fglive::kCoverShow; using na::fglive::kCoverDropped; using na::fglive::kCoverHold; using na::fglive::kCoverLeak;
    std::lock_guard<std::mutex> lock(g.m);
    const bool world_remade = na::present::TakeHudWorldRemade(); // taken on every measurement, used where a point is settled
    // How much of the screen the Referee sees staying as it was while the picture under it changes: a game with
    // big panels may have that much separated as interface (core/live_frame_gen.hpp CoverLimit).
    const float screen_static = na::referee::belief::InterfaceShare();
    if (!g.learned) return kCoverShow;
    const bool sheet = na::fglive::UsesSheet(g.variant);
    const bool sure_direct = !sheet && !g.unsure;
    if (!sheet && !g.judging) {
        // An interface of four draws or more on the shown picture is taken at its first draw. When that goes on separating
        // most of the screen (a full-screen layer drawn before the interface), the copy point is searched once; with
        // nothing better, it stays.
        g.watch.limit = na::fglive::CoverLimit(.5f, screen_static);
        if (!world_remade) {
            if (g.watch.Feed(interface_px, total_px, frames)) {}
            else if (total_px && frames && g.blur.Back(g.split.skip, g.watch.last_share)) {
                g.split.skip = g.blur.play;
                g.watch.Reset();
                na::present::NoteHudRelearn();
                na::eventlog::Emit("hud_split", "api=dx11 the layer over the world has gone: back to the copy point of play (%u draws into the run)", g.split.skip);
                return kCoverHold;
            } else return kCoverShow;
        }
        if (world_remade) {
            if (const uint32_t again = g.blur.Again(g.split.skip); again < g.split.run) { // the pause's point, used again at once
                g.blur.Searching(g.split.skip);
                g.split.skip = again;
                g.blur.Settled(again);
                g.watch.Reset();
                na::present::NoteHudRelearn();
                na::eventlog::Emit("hud_split", "api=dx11 a layer over the world again: the copy point of the last pause is used at once (%u draws into the run)", again);
                return kCoverHold;
            }
        }
        const bool search = (world_remade || !g.searched) && g.split.HasOtherCopy() && na::referee_ledger::BeginHudSearch(g.split, false);
        if (search || g.watch.dropped % 20 == 1)
            na::eventlog::Emit("hud_cover", "variant=\"%s\" separated_pct=%.0f limit_pct=%.0f screen_static_pct=%.0f frames_in_a_row=%u times=%llu acted=%d "
                               "why=\"what is separated as interface covers more of the screen than the screen explains; %s\"",
                               g.method, double(g.watch.last_share) * 100.0, double(g.watch.limit) * 100.0, double(screen_static) * 100.0, g.watch.need,
                               static_cast<unsigned long long>(g.watch.dropped), search ? 1 : 0, search ? "another copy point is looked for" : "no other copy point is left to try");
        if (!search) return kCoverShow;
        g.searched = g.judging = true;
        if (world_remade) g.blur.Searching(g.split.skip);
        g.split.state = SplitSearch::State::Settled;
        g.split.RestartAfterLeak(g.watch.limit, false, world_remade);
        g.split.holds_permit = true;
        g.cover.Reset();
        na::present::NoteHudRelearn();
        return kCoverHold;
    }
    g.cover.limit = na::fglive::CoverLimit(sure_direct ? .5f : .25f, screen_static);
    const auto measurement = g.split.ObserveMeasurement(g.frame, total_px && frames);

    if (measurement == SplitSearch::Measurement::Lost) na::referee_ledger::EndHudSearch(g.split, false);
    if (measurement == SplitSearch::Measurement::Lost)
        na::eventlog::Emit("hud_split", "api=dx11 coverage measurements stopped; showing real pictures and retaining the copy point");
    if (measurement == SplitSearch::Measurement::Lost || measurement == SplitSearch::Measurement::Missing) return kCoverHold;
    if (measurement == SplitSearch::Measurement::Resumed) {
        na::eventlog::Emit("hud_split", "api=dx11 coverage measurements resumed");
        if (g.split.state == SplitSearch::State::Settled) g.cover.clean_needed = 2;
    }
    if (g.split.state == SplitSearch::State::Trying) {
        if (!total_px || !frames || !na::referee_ledger::BeginHudSearch(g.split, false)) return kCoverHold;
        bool decided = false;
        const uint32_t tried = g.split.skip;
        const auto step = g.split.Feed(interface_px, total_px, frames, &decided, true);
        if (g.split.skip != tried) na::present::NoteHudRelearn();
        if (step != SplitSearch::Step::Hold) na::referee_ledger::EndHudSearch(g.split, false);
        if (sure_direct && step != SplitSearch::Step::Hold) { // the one search is over: a better point is kept, else the first draw again
            if (step == SplitSearch::Step::Fail) { g.split.skip = 0; g.split.state = SplitSearch::State::Settled; }
            g.blur.Settled(g.split.skip);
            na::eventlog::Emit("hud_split", "api=dx11 the copy point on the shown picture stays %u draws into the run of %u", g.split.skip, g.split.run);
            g.judging = false;
            g.watch.Reset();
            na::present::NoteHudRelearn();
            return kCoverHold;
        }
        if (decided)
            na::eventlog::Emit("hud_split", "trial %u: copy taken %u draws into the run of %u, separated as interface %.1f%% of the screen (limit %.0f%%) -> %s %u",
                               g.split.trials, tried, g.split.run, double(g.split.last_share) * 100.0, double(g.split.limit) * 100.0,
                               step == SplitSearch::Step::Show ? "settled at" : step == SplitSearch::Step::Fail ? "no split fits, run of" : "next try", g.split.skip);
        if (step == SplitSearch::Step::Fail && g.split.ReturnToProven()) {
            g.cover.KeepWatching(g.split.skip == g.split.proven);
            na::present::NoteHudRelearn();
            na::eventlog::Emit("hud_split", "api=dx11 no other copy point does better: back to the proven one (%u draws into the run) until the effect over the screen has passed", g.split.skip);
            return kCoverLeak;
        }
        if (step == SplitSearch::Step::Fail) {
            ++g.cover.dropped;
            char what[160];
            snprintf(what, sizeof what, "no copy point inside the run of %u draws leaves an interface over less than %.0f%% of the screen", g.split.run, double(g.split.limit) * 100.0);
            drop_by_picture(what);
            return kCoverDropped;
        }
        if (step == SplitSearch::Step::Show) {
            g.blur.Settled(g.split.skip);
            if (sheet && !g.blur.active) g.known.Note(g.split.run, g.split.skip, false); // a pause's point is not remembered as play's
            g.cover.Reset();
        }
        return kCoverHold; // also on the frame it settles: that frame's picture was taken at the last trial's point
    }
    if (!g.cover.RecheckSplit(interface_px, total_px, frames, world_remade)) {
        // Limit consecutive failures, not the number of HUD changes in a session.
        if (g.cover.clean_run >= 24) { g.researches = 0; if (sheet && !g.blur.active) g.known.Note(g.split.run, g.split.skip, true); }
        if (total_px && frames && !g.cover.clean_needed && g.blur.Back(g.split.skip, g.cover.last_share)) {
            g.split.skip = g.blur.play;
            g.cover.Reset();
            if (sheet) g.known.Note(g.split.run, g.split.skip, true);
            na::present::NoteHudRelearn();
            na::eventlog::Emit("hud_split", "api=dx11 the layer over the world has gone: back to the copy point of play (%u draws into the run)", g.split.skip);
            return kCoverHold;
        }
        return g.cover.clean_needed ? kCoverLeak : kCoverShow;
    }
    if (world_remade) {
        if (const uint32_t again = g.blur.Again(g.split.skip); again < g.split.run) { // the pause's point, used again at once
            g.blur.Searching(g.split.skip);
            g.split.skip = again;
            g.blur.Settled(again);
            g.cover.Reset();
            na::present::NoteHudRelearn();
            na::eventlog::Emit("hud_split", "api=dx11 a layer over the world again: the copy point of the last pause is used at once (%u draws into the run)", again);
            return kCoverHold;
        }
    }
    if (g.split.HasOtherCopy() && g.researches < 2) {
        if (!na::referee_ledger::BeginHudSearch(g.split, false)) return kCoverHold;
        ++g.researches;
        if (world_remade) g.blur.Searching(g.split.skip);
        na::eventlog::Emit("hud_split", "the settled copy point (%u draws into the run) now separates %.0f%% of the screen: searching again (%u)",
                           g.split.skip, double(g.cover.last_share) * 100.0, g.researches);
        g.split.RestartAfterLeak(na::fglive::CoverLimit(.25f, screen_static), g.cover.proven, world_remade);
        na::present::NoteHudRelearn();
        g.split.holds_permit = true;
        return kCoverHold;
    }
    char what[160];
    snprintf(what, sizeof what, "the separated layer covered %.0f%% of the screen for %u frames in a row, after %u searches for a copy point", double(g.cover.last_share) * 100.0,
             g.cover.need, g.researches);
    drop_by_picture(what);
    return kCoverDropped;
}

Stats GetStats()
{
    Stats s;
    std::lock_guard<std::mutex> lock(g.m);
    s.wanted = Wanted() ? 1u : 0u;
    s.learned = g.learned;
    s.variant = static_cast<uint32_t>(g.variant);
    s.learn_attempts = g.learn_attempts;
    s.pictures = g.pictures;
    s.skipped = g.skipped;
    s.relearns = g.relearns;
    s.cover_judged = g.cover.judged; s.cover_dropped = g.cover.dropped; s.cover_share = g.cover.last_share;
    s.split_state = static_cast<uint32_t>(g.split.state); s.split_skip = g.split.skip; s.split_run = g.split.run; s.split_trials = g.split.trials;
    strncpy_s(s.verdict, g.verdict, _TRUNCATE);
    strncpy_s(s.method, g.method, _TRUNCATE);
    strncpy_s(s.last_skip, g.why, _TRUNCATE);
    return s;
}

int FormatStatus(char* out, size_t capacity)
{
    const Stats s = GetStats();
    const int n = std::snprintf(out, capacity, "hud_free11{wanted=%u learned=%u method=\"%s\" pictures=%llu skipped=%llu learn_attempts=%llu relearns=%llu "
                         "cover{judged=%llu share_pct=%.1f dropped=%llu} split{state=%u skip=%u run=%u trials=%u} verdict=\"%s\" last_skip=\"%s\"}",
                         s.wanted, s.learned, s.method, static_cast<unsigned long long>(s.pictures), static_cast<unsigned long long>(s.skipped),
                         static_cast<unsigned long long>(s.learn_attempts), static_cast<unsigned long long>(s.relearns),
                         static_cast<unsigned long long>(s.cover_judged), double(s.cover_share) * 100.0, static_cast<unsigned long long>(s.cover_dropped),
                         s.split_state, s.split_skip, s.split_run, s.split_trials, s.verdict, s.last_skip);
    if (n < 0 || size_t(n) >= capacity) return n;
    std::lock_guard<std::mutex> lock(g.m);
    return n + full_hud::FormatStatus(out + n, capacity - size_t(n));
}

void Reset()
{
    std::lock_guard<std::mutex> lock(g.m);
    g.recording = false; g.ops.clear(); g.learned = 0; g.variant = na::fglive::HudVariant::None;
    g.picture.Reset(); g.pre.Reset(); g.save.Reset(); g.picture_rtv.Reset(); g.sheet_res.Reset(); g.shared_picture.reset();
    full_hud::Release(); g.full = false; g.carrier = 0; g.pass = {}; g.pass_seen = 0; g.unsure = g.judging = g.searched = false;
    g.fresh = g.taken = g.pre_taken = g.list_hit = g.pre_over = false; g.shown_draws = 0; g.learn_after.Clear(g.frame);
    g.pre_copies = 0; g.edge.Reset(); g.cover = {}; g.cover_barred_until.Clear();
    na::referee_ledger::EndHudSearch(g.split, false);
    g.split = {}; g.streak = {}; g.known = {}; g.researches = 0; g.blur.Reset(); g.retry.Reset();
}

} // namespace na::native11::hud_free
