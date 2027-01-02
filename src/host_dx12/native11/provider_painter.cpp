// Watching DirectX 11 games: the Referee's questions about which pass paints the scene, and a census of full-screen passes.
#include "host_dx12/native11/provider_parts.hpp"

namespace na::native11 {

namespace provider11 {
PainterProbe g_painter;
PassCensus g_census;
} // namespace provider11

namespace {
constexpr unsigned kPainterRuns = 3;          // frames looked at in one run of the game
constexpr uint64_t kPainterApartMs = 20000;   // and no closer together than this

UINT PainterBytes(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: return 8;
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R32_FLOAT: return 4;
    default: return 0;
    }
}

// The lines of the scene picture as they are now, into `slot`. Caller is Inside.
void PainterKeep(ID3D11DeviceContext* c, unsigned slot)
{
    auto& p = g_painter;
    if (!p.lines || !p.colour) return;
    for (unsigned r = 0; r < na::referee::painter::kRows; ++r) {
        const D3D11_BOX box{0, p.rows[r], 0, p.width, p.rows[r] + 1, 1};
        c->CopySubresourceRegion(p.lines.Get(), 0, 0, slot * na::referee::painter::kRows + r, 0, p.colour.Get(), p.colour_sub, &box);
    }
}

// The scene colour bound to this draw: the picture whose lines are followed. Caller is Inside.
void PainterColour(ID3D11DeviceContext* c)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    ComPtr<ID3D11RenderTargetView> view;
    c->OMGetRenderTargets(1, &view, nullptr);
    if (!view) { p.why_no_pixels = "the scene colour's view could not be read back from the game"; return; }
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture))) { p.why_no_pixels = "the scene colour is not a flat picture"; return; }
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    D3D11_RENDER_TARGET_VIEW_DESC vd{};
    view->GetDesc(&vd);
    UINT mip = 0, slice = 0;
    if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) mip = vd.Texture2D.MipSlice;
    else if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) { mip = vd.Texture2DArray.MipSlice; slice = vd.Texture2DArray.FirstArraySlice; }
    else { p.why_no_pixels = "the scene colour has several samples per pixel or is not a flat picture"; return; }
    if (d.SampleDesc.Count != 1 || mip != 0) { p.why_no_pixels = "the scene colour has several samples per pixel or is drawn into a smaller level"; return; }
    const UINT bpp = PainterBytes(d.Format);
    if (!bpp || d.Height < 16) { p.why_no_pixels = "the scene colour's number format is not one the probe reads"; p.format = d.Format; return; }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = d.Width;
    sd.Height = pt::kRows * pt::kMaxSlots;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!dev || FAILED(dev->CreateTexture2D(&sd, nullptr, &p.lines))) { p.why_no_pixels = "no memory for the lines of the scene picture"; p.lines.Reset(); return; }
    p.colour = resource;
    p.colour_sub = D3D11CalcSubresource(0, slice, d.MipLevels);
    p.width = d.Width;
    p.height = d.Height;
    p.bpp = bpp;
    p.format = d.Format;
    constexpr float at[pt::kRows] = {.30f, .40f, .48f, .56f, .66f}; // around the horizon, where far and near meet
    for (unsigned r = 0; r < pt::kRows; ++r) p.rows[r] = (std::min)(UINT(float(d.Height) * at[r]), d.Height - 1);
}

// The depth on the followed lines, as the scene left it. Caller is Inside. Empty when it cannot be read.
std::vector<float> PainterDepthLines(ID3D11DeviceContext* c, DXGI_FORMAT& format)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    std::vector<float> out;
    ComPtr<ID3D11Texture2D> texture;
    if (!p.depth || !p.width || FAILED(p.depth.As(&texture))) return out;
    D3D11_TEXTURE2D_DESC d{};
    texture->GetDesc(&d);
    format = d.Format;
    UINT stride = 0;
    enum { Float32, Unorm24, Unorm16 } kind = Float32;
    switch (d.Format) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: stride = 4; break;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: stride = 8; break;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: stride = 4; kind = Unorm24; break;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: stride = 2; kind = Unorm16; break;
    default: return out;
    }
    if (d.SampleDesc.Count != 1 || !d.Width || !d.Height) return out;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.MiscFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> copy;
    if (!dev || FAILED(dev->CreateTexture2D(&sd, nullptr, &copy))) return out;
    c->CopyResource(copy.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return out;
    out.resize(size_t(pt::kRows) * p.width);
    for (unsigned r = 0; r < pt::kRows; ++r) {
        const UINT y = (std::min)(UINT(uint64_t(p.rows[r]) * d.Height / p.height), d.Height - 1);
        const auto* row = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        for (UINT i = 0; i < p.width; ++i) {
            const UINT sx = (std::min)(UINT(uint64_t(i) * d.Width / p.width), d.Width - 1);
            const uint8_t* at = row + size_t(sx) * stride;
            float v = 0;
            if (kind == Float32) std::memcpy(&v, at, 4);
            else if (kind == Unorm24) { uint32_t u = 0; std::memcpy(&u, at, 4); v = float(u & 0xffffffu) / 16777215.f; }
            else { uint16_t u = 0; std::memcpy(&u, at, 2); v = float(u) / 65535.f; }
            out[size_t(r) * p.width + i] = v;
        }
    }
    c->Unmap(copy.Get(), 0);
    return out;
}

constexpr unsigned kCensusRuns = 60;          // frames timed in one run of the game
constexpr uint64_t kCensusFirstMs = 15000;    // the first one this long after the scene is first known
constexpr uint64_t kCensusApartMs = 30000;

uint8_t CensusReads(ID3D11DeviceContext* c, uint8_t& discards)
{
    discards = 0;
    Inside in;
    ComPtr<ID3D11PixelShader> shader;
    c->PSGetShader(&shader, nullptr, nullptr);
    if (!shader) return PassCensus::ReadsNone;
    PsFacts facts;
    UINT size = sizeof facts;
    if (FAILED(shader->GetPrivateData(kPsFactsGuid, &size, &facts)) || size != sizeof facts || !facts.known) return PassCensus::ReadsUnknown;
    discards = facts.discards;
    const UINT scene_w = g_sel_depth_w.load(std::memory_order_relaxed), scene_h = g_sel_depth_h.load(std::memory_order_relaxed);
    constexpr UINT kSlots = 64;
    ID3D11ShaderResourceView* views[kSlots] = {};
    c->PSGetShaderResources(0, kSlots, views);
    bool fetched = false, sampled = false;
    for (UINT i = 0; i < kSlots; ++i) {
        if (!views[i]) continue;
        ComPtr<ID3D11Resource> r;
        views[i]->GetResource(&r);
        views[i]->Release();
        ComPtr<ID3D11Texture2D> t;
        if (!r || FAILED(r.As(&t))) continue;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        if (d.Width != scene_w || d.Height != scene_h) continue; // only the scene's own pictures decide
        const uint64_t bit = uint64_t{1} << i;
        if (facts.sampled[0] & bit) sampled = true;
        if (facts.fetched[0] & bit) fetched = true;
    }
    return sampled ? PassCensus::ReadsSampled : fetched ? PassCensus::ReadsFetched : PassCensus::ReadsNone;
}
} // namespace

namespace provider11 {
// Called where a frame's sample is set (Present).
void PainterFrame(bool sample_live)
{
    auto& p = g_painter;
    if (p.active) { // the frame before never handed its scene over: say what was seen
        ComPtr<ID3D11DeviceContext> immediate;
        if (ID3D11Device* dev = g_device_raw.load(std::memory_order_acquire)) dev->GetImmediateContext(&immediate);
        PainterFinish(immediate.Get());
    }
    if (!sample_live || p.runs >= kPainterRuns || !p.asked.load(std::memory_order_relaxed)) return;
    const uint64_t tick = GetTickCount64();
    if (p.runs && tick - p.last_tick < kPainterApartMs) return;
    p.asked.store(false, std::memory_order_relaxed);
    p.last_tick = tick;
    ++p.runs;
    p.frame = g_frame;
    p.rec.Begin();
    p.colour.Reset();
    p.depth.Reset();
    p.lines.Reset();
    p.width = p.height = p.bpp = 0;
    p.why_no_pixels = nullptr;
    p.active = true;
}

void PainterBeforeDraw(ID3D11DeviceContext* c, Ctx* x, uint64_t vertices)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    if (!p.active || !x || x->deferred || t_inside) return;
    const Id colour = g_sel_color.load(std::memory_order_relaxed), depth = g_sel_depth.load(std::memory_order_relaxed);
    const Id second = g_sel_depth2.load(std::memory_order_relaxed);
    pt::PassKey k;
    k.target = x->rt0;
    k.depth = x->depth;
    k.target_w = x->target_width;
    k.target_h = x->target_height;
    if (x->vp_n) {
        const auto& v = x->vps[0];
        const float own[6] = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth};
        std::memcpy(k.viewport, own, sizeof own);
    }
    k.target_kind = !x->rt0 ? pt::Target::None : colour && x->rt0 == colour ? pt::Target::SceneColour : pt::Target::Other;
    k.depth_kind = !x->depth ? pt::Depth::None : depth && x->depth == depth ? pt::Depth::Scene
                 : second && x->depth == second ? pt::Depth::Second : pt::Depth::Other;
    k.targets = x->rt_count;
    k.still_class = x->vpj_still_class;
    k.depth_test = x->depth_test;
    k.depth_read_only = x->depth_read_only;
    k.depth_write = x->depth_test && x->depth_writes && !x->depth_read_only;
    k.mesh = vertices > kFullScreenPassVertices;
    k.on_sample = x->vpj_applied;
    k.sample_live = g_vpj_sample.load(std::memory_order_relaxed) != 0;
    Inside in;
    const pt::Step step = p.rec.Note(k, vertices);
    if (k.target_kind == pt::Target::SceneColour && !p.colour && !p.why_no_pixels) PainterColour(c);
    if (k.depth_kind == pt::Depth::Scene && !p.depth) {
        ComPtr<ID3D11DepthStencilView> view;
        c->OMGetRenderTargets(0, nullptr, &view);
        if (view) view->GetResource(&p.depth);
    }
    if (step.keep) PainterKeep(c, step.slot);
    // The pictures this draw's pixel shader reads that something draws into.
    constexpr UINT kSlots = 24;
    ID3D11ShaderResourceView* views[kSlots] = {};
    c->PSGetShaderResources(0, kSlots, views);
    for (auto* view : views) {
        if (!view) continue;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        view->Release();
        ComPtr<ID3D11Texture2D> texture;
        if (!resource || FAILED(resource.As(&texture))) continue;
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        if (!(d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))) continue;
        p.rec.AddRead({IdOf(resource.Get()), d.Width, d.Height, (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0});
    }
}

void PainterFinish(ID3D11DeviceContext* c)
{
    namespace pt = na::referee::painter;
    auto& p = g_painter;
    if (!p.active) return;
    diag::handover::PainterScope timed;
    p.active = false;
    Inside in;
    const bool immediate = c && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
    const pt::Step step = p.rec.End();
    if (!immediate && !p.why_no_pixels) p.why_no_pixels = "the scene was handed over from a recorded list";
    if (immediate && step.keep) PainterKeep(c, step.slot);
    const auto& passes = p.rec.Passes();
    const unsigned slots = p.rec.Slots();
    std::vector<uint8_t> lines;
    std::vector<float> depth;
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    if (immediate && p.lines && slots > 1) {
        depth = PainterDepthLines(c, depth_format);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(c->Map(p.lines.Get(), 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
            const size_t row_bytes = size_t(p.width) * p.bpp;
            lines.resize(size_t(slots) * pt::kRows * row_bytes);
            for (size_t row = 0; row < size_t(slots) * pt::kRows; ++row)
                std::memcpy(lines.data() + row * row_bytes, static_cast<const uint8_t*>(m.pData) + row * m.RowPitch, row_bytes);
            c->Unmap(p.lines.Get(), 0);
        } else if (!p.why_no_pixels) p.why_no_pixels = "the lines of the scene picture could not be read back";
    } else if (!p.why_no_pixels) p.why_no_pixels = "nothing was drawn into the scene colour on the game's own context while the sample was live";
    const pt::Report rep = pt::Analyse(passes, lines.empty() ? nullptr : lines.data(), slots, p.width, p.bpp, depth.empty() ? nullptr : depth.data());
    const auto tag = [](uint64_t id) { return unsigned((id >> 4) & 0xffffffu); };
    const unsigned long long frame = static_cast<unsigned long long>(p.frame);
    na::eventlog::Emit("native11_painter",
        "frame=%llu look=%u_of_%u passes=%zu more_passes=%d kept_pictures=%u colour=%06x %ux%u format=%u depth_format=%u depth_known=%d reversed=%d "
        "lines_y=%u,%u,%u,%u,%u pixels{background=%u farthest=%u far=%u middle=%u near=%u} pixels_followed=%d why=\"%s\"",
        frame, p.runs, kPainterRuns, passes.size(), p.rec.Overflow() ? 1 : 0, slots, tag(g_sel_color.load(std::memory_order_relaxed)), p.width, p.height,
        unsigned(p.format), unsigned(depth_format), rep.depth_known ? 1 : 0, rep.reversed ? 1 : 0, p.rows[0], p.rows[1], p.rows[2], p.rows[3], p.rows[4],
        rep.band_pixels[0], rep.band_pixels[1], rep.band_pixels[2], rep.band_pixels[3], rep.band_pixels[4], lines.empty() ? 0 : 1,
        lines.empty() ? (p.why_no_pixels ? p.why_no_pixels : "no pixels") :
        "the Referee's coverage trial has edges that ignore the jitter and no class of draws left to try: this frame's passes in draw order, "
        "and who painted the far and the near pixels");
    const auto pct = [&](uint32_t n, unsigned band) { return rep.band_pixels[band] ? 100.f * float(n) / float(rep.band_pixels[band]) : 0.f; };
    for (size_t i = 0; i < passes.size(); ++i) {
        const pt::Pass& a = passes[i];
        const pt::PassKey& k = a.key;
        char reads[320] = "";
        int at = 0;
        for (unsigned r = 0; r < a.n_reads && at < int(sizeof reads) - 40; ++r)
            at += std::snprintf(reads + at, sizeof reads - size_t(at), "%s%06x:%ux%u%s%s", r ? "," : "", tag(a.reads[r].id), a.reads[r].w, a.reads[r].h,
                                a.reads[r].depth ? ":depth" : "", a.reads[r].id == g_sel_depth.load(std::memory_order_relaxed) ? ":scene_depth"
                                : a.reads[r].id == g_sel_color.load(std::memory_order_relaxed) ? ":scene_colour" : "");
        char share[320] = "not_followed";
        if (a.slot >= 1 && !lines.empty()) {
            const auto& s = rep.shares[i];
            std::snprintf(share, sizeof share, "painted_pct{background=%.1f farthest=%.1f far=%.1f middle=%.1f near=%.1f} "
                          "last_pct{background=%.1f farthest=%.1f far=%.1f middle=%.1f near=%.1f}",
                          pct(s.painted[0], 0), pct(s.painted[1], 1), pct(s.painted[2], 2), pct(s.painted[3], 3), pct(s.painted[4], 4),
                          pct(s.last[0], 0), pct(s.last[1], 1), pct(s.last[2], 2), pct(s.last[3], 3), pct(s.last[4], 4));
        }
        na::eventlog::Emit("native11_painter_pass",
            "frame=%llu pass=%zu target=%s:%06x %ux%u targets=%u depth=%s:%06x test=%d write=%d read_only=%d kind=%s draws=%u vertices=%llu "
            "jitter=%s class=%s viewport=%.1f,%.1f,%.1f,%.1f depth_range=%.4f,%.4f reads=[%s%s] %s",
            frame, i, k.target_kind == pt::Target::SceneColour ? "scene_colour" : k.target_kind == pt::Target::Other ? "other" : "none", tag(k.target),
            k.target_w, k.target_h, unsigned(k.targets),
            k.depth_kind == pt::Depth::Scene ? "scene" : k.depth_kind == pt::Depth::Second ? "second" : k.depth_kind == pt::Depth::Other ? "other" : "none",
            tag(k.depth), k.depth_test ? 1 : 0, k.depth_write ? 1 : 0, k.depth_read_only ? 1 : 0, k.mesh ? "mesh" : "screen", a.draws,
            static_cast<unsigned long long>(a.vertices), k.on_sample ? "on_sample" : k.sample_live ? "game_grid" : "after_handover",
            k.still_class ? StillClassName(k.still_class) : "none", k.viewport[0], k.viewport[1], k.viewport[2], k.viewport[3], k.viewport[4], k.viewport[5],
            reads, a.more_reads ? ",more" : "", share);
    }
    // In one line: the pass that most often had the last word on each distance.
    if (!lines.empty()) {
        char last[400] = "";
        int at = 0;
        for (unsigned b = 0; b < pt::kBands && at < int(sizeof last) - 60; ++b) {
            size_t best = 0;
            uint32_t most = 0;
            for (size_t i = 0; i < passes.size(); ++i) if (rep.shares[i].last[b] > most) { most = rep.shares[i].last[b]; best = i; }
            if (!most) continue;
            at += std::snprintf(last + at, sizeof last - size_t(at), "%s%s=pass_%zu(%.0f%%,%s)", at ? " " : "", pt::BandName(b), best, pct(most, b),
                                passes[best].key.on_sample ? "on_sample" : "game_grid");
        }
        na::eventlog::Emit("native11_painter", "frame=%llu last_word{%s}", frame, last);
    }
    p.colour.Reset();
    p.depth.Reset();
    p.lines.Reset();
}

void CensusFrame(bool sample_live)
{
    auto& s = g_census;
    s.seq.fetch_add(1, std::memory_order_relaxed);
    const uint8_t st = s.state.load(std::memory_order_relaxed);
    if (st == PassCensus::Active) { s.want_close.store(true, std::memory_order_relaxed); return; }
    if (st != PassCensus::Idle || !sample_live || s.runs >= kCensusRuns) return;
    const uint64_t now = GetTickCount64();
    if (!s.next_tick) { s.next_tick = now + kCensusFirstMs; return; }
    if (now < s.next_tick) return;
    s.next_tick = now + kCensusApartMs;
    s.want_start.store(true, std::memory_order_relaxed);
}

// Once per draw on the game's own context: starts, closes and reads a timed frame.
void CensusTick(ID3D11DeviceContext* c, Ctx* x)
{
    auto& s = g_census;
    if (x->deferred) return;
    const uint8_t st = s.state.load(std::memory_order_relaxed);
    if (st == PassCensus::Idle) {
        if (!s.want_start.load(std::memory_order_relaxed) || !s.want_start.exchange(false, std::memory_order_relaxed)) return;
        ID3D11Device* dev = g_device_raw.load(std::memory_order_acquire);
        if (!dev) return;
        Inside in;
        if (!s.disjoint) {
            D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            if (FAILED(dev->CreateQuery(&d, &s.disjoint))) { s.runs = kCensusRuns; return; }
            d.Query = D3D11_QUERY_TIMESTAMP;
            for (auto& q : s.stamp) if (FAILED(dev->CreateQuery(&d, &q))) { s.disjoint.Reset(); s.runs = kCensusRuns; return; }
        }
        c->Begin(s.disjoint.Get());
        s.n = 0; s.skipped = 0;
        s.level = g_coarse.load(std::memory_order_relaxed);
        s.frame = g_frame;
        s.state.store(PassCensus::Active, std::memory_order_relaxed);
        return;
    }
    if (st == PassCensus::Active) {
        if (!s.want_close.load(std::memory_order_relaxed) || !s.want_close.exchange(false, std::memory_order_relaxed)) return;
        Inside in;
        c->End(s.disjoint.Get());
        s.polls = 0;
        s.state.store(PassCensus::Waiting, std::memory_order_relaxed);
        return;
    }
    const uint32_t seq = s.seq.load(std::memory_order_relaxed);
    if (seq == s.polled_seq) return; // once a frame
    s.polled_seq = seq;
    Inside in;
    const auto give_up = [&](const char* why) {
        na::eventlog::Emit("native11_screen_passes", "frame=%llu not measured: %s", static_cast<unsigned long long>(s.frame), why);
        s.state.store(PassCensus::Idle, std::memory_order_relaxed);
    };
    if (++s.polls > 600) { give_up("the graphics card did not return the timestamps"); return; }
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (c->GetData(s.disjoint.Get(), &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    uint64_t t[PassCensus::kMax * 2] = {};
    for (unsigned i = 0; i < s.n * 2; ++i)
        if (c->GetData(s.stamp[i].Get(), &t[i], sizeof(uint64_t), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    ++s.runs;
    if (dj.Disjoint || !dj.Frequency) { give_up("the card's clock was interrupted during the frame"); return; }
    // Sums by how the pass reads the scene's pictures (targets of the scene's size), and the rest.
    double all = 0, by_reads[4] = {}, smaller = 0, tested = 0, in_blocks = 0, discarding = 0;
    unsigned count_reads[4] = {}, count_smaller = 0;
    struct Top { double ms = 0; unsigned i = 0; } top[3];
    for (unsigned i = 0; i < s.n; ++i) {
        const auto& r = s.rec[i];
        const double ms = t[2 * i + 1] > t[2 * i] ? double(t[2 * i + 1] - t[2 * i]) * 1000.0 / double(dj.Frequency) : 0.0;
        all += ms;
        if (r.area < 0.99f) { smaller += ms; ++count_smaller; }
        else {
            by_reads[r.reads & 3] += ms; ++count_reads[r.reads & 3];
            if (r.depth_tested) tested += ms;
            if (r.discards) discarding += ms;
        }
        if (r.in_blocks) in_blocks += ms;
        Top cand{ms, i};
        for (auto& k : top) if (cand.ms > k.ms) std::swap(cand, k);
    }
    char tops[420] = "";
    int at = 0;
    static const char* const kReads[4] = {"unknown_program", "fetched", "sampled", "no_scene_picture"};
    for (const auto& k : top) {
        if (k.ms <= 0 || at > int(sizeof tops) - 130) continue;
        const auto& r = s.rec[k.i];
        at += std::snprintf(tops + at, sizeof tops - size_t(at), "%s{ms=%.3f reads=%s target=%s size=%.0f%% depth_tested=%u discards=%u in_blocks=%u order=%u}",
                            at ? " " : "", k.ms, kReads[r.reads & 3], r.scene_colour ? "scene_colour" : "side_picture", r.area * 100.f,
                            unsigned(r.depth_tested), unsigned(r.discards), unsigned(r.in_blocks), k.i);
    }
    na::eventlog::Emit("native11_screen_passes",
        "frame=%llu block_rate=%u passes=%u not_counted=%llu ms_all=%.3f scene_size{fetched=%.3f/%u sampled=%.3f/%u no_scene_picture=%.3f/%u unknown_program=%.3f/%u "
        "of_which_depth_tested=%.3f of_which_discarding=%.3f} smaller_targets=%.3f/%u already_in_blocks=%.3f biggest %s "
        "(why: fetched passes are exact when shaded in blocks, sampled ones land a pixel off; ms is what each kind costs per pixel now)",
        static_cast<unsigned long long>(s.frame), s.level, s.n, static_cast<unsigned long long>(s.skipped), all,
        by_reads[PassCensus::ReadsFetched], count_reads[PassCensus::ReadsFetched], by_reads[PassCensus::ReadsSampled], count_reads[PassCensus::ReadsSampled],
        by_reads[PassCensus::ReadsNone], count_reads[PassCensus::ReadsNone], by_reads[PassCensus::ReadsUnknown], count_reads[PassCensus::ReadsUnknown],
        tested, discarding, smaller, count_smaller, in_blocks, tops);
    s.state.store(PassCensus::Idle, std::memory_order_relaxed);
}

// Around one game draw: -1, or the place of its pair of timestamps.
int CensusBefore(ID3D11DeviceContext* c, Ctx* x)
{
    auto& s = g_census;
    if (s.state.load(std::memory_order_relaxed) != PassCensus::Active || !x || x->deferred) return -1;
    if (!g_vpj_sample.load(std::memory_order_relaxed)) return -1; // the scene has been handed over
    if (!x->draw_vertices || x->draw_vertices > kFullScreenPassVertices || !x->rt0) return -1;
    if (s.n >= PassCensus::kMax) { ++s.skipped; return -1; }
    const uint32_t scene_w = g_sel_depth_w.load(std::memory_order_relaxed), scene_h = g_sel_depth_h.load(std::memory_order_relaxed);
    if (!scene_w || !scene_h) return -1;
    auto& r = s.rec[s.n];
    r = {};
    r.reads = CensusReads(c, r.discards);
    const Id scene_depth = g_sel_depth.load(std::memory_order_relaxed), colour = g_sel_color.load(std::memory_order_relaxed);
    r.depth_tested = scene_depth && x->depth == scene_depth && x->depth_test;
    r.scene_colour = colour && x->rt0 == colour;
    r.in_blocks = x->coarse_rate != 0;
    r.vertices = static_cast<uint8_t>(x->draw_vertices);
    r.area = float(double(x->target_width) * double(x->target_height) / (double(scene_w) * double(scene_h)));
    Inside in;
    c->End(s.stamp[s.n * 2].Get());
    return static_cast<int>(s.n++);
}
} // namespace provider11

} // namespace na::native11
