// DLAA for DirectX 12 games: the last steps before the screen, where the small picture and the interface are put together.
#include "core/picture_handover.hpp"
#include "host_dx12/j2/live_dlaa_parts.hpp"
#include "host_dx12/j2/full_hud12.hpp"
#include "core/switch_gap.hpp"

namespace na::j2 {

namespace dlaa12 {
SmallRing g_small;
} // namespace dlaa12

namespace {
// core/world_depth.hpp. A picture's first clear of the scene's depth begins it; at the second, with the scene drawn into it
// in this recording or the one that cleared it before, the world is in it and is kept.
void keep_world_depth(ID3D12GraphicsCommandList* l, uint64_t target)
{
    uint64_t depth = 0, color = 0;
    na::observe::GetLiveSelection(&depth, &color);
    if (!color || depth != target || l->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    const uint64_t recording = na::observe::ListRecording(l);
    if (!recording) return;
    std::lock_guard<std::mutex> lock(g.m);
    auto& k = g.world_kept;
    if (!g.device || g.latched || Paused()) { k = {}; return; }
    if (k.clears_frame != g.frame) { k.clears_frame = g.frame; k.clears = 0; }
    const auto before = k.list;
    const uint64_t before_recording = k.recording;
    k.list = l;
    k.recording = recording;
    if (++k.clears != 2 || !before || na::observe::ListRecording(before.Get()) != before_recording ||
        !na::observe::ListRendersTo(before.Get(), color, depth) || !na::world_depth::TheWatch().Want()) return;
    ComPtr<ID3D12Resource> scene;
    scene.Attach(na::observe::AcquireResource(depth));
    if (!scene) return;
    const auto d = scene->GetDesc();
    uint32_t color_sub = 0, sub = 0;
    if ((d.MipLevels != 1 || d.DepthOrArraySize != 1) && !na::observe::ListSceneSubresource(before.Get(), color, depth, &color_sub, &sub)) return;
    const na::observe::HostWorkScope own;
    if (g.world_depth.Keep(g.device.Get(), l, scene.Get(), sub)) { k.frame = g.frame; k.depth = depth; k.sub = sub; }
}

void on_depth_clear(ID3D12GraphicsCommandList* list, uint64_t target)
{
    if (!target || target != g_clear_watch.load(std::memory_order_relaxed)) return;
    g_depth_clears.fetch_add(1, std::memory_order_relaxed);
    if (g_early_open.load(std::memory_order_relaxed)) scene_starts_again();
    keep_world_depth(list, target);
}

constexpr uint64_t kSmallViewId = kViewId + 1; // render-small: DLSS on the finished picture, its own history
na::switch_gap::Gap g_small_gap; // under g.m: pictures shown enlarged since DLSS last made one
na::j2::NisScaler g_hud_nis;
std::atomic<bool> g_hud_mask_on{false}; // [present] hud_mask=1: the pixel-guessing HUD mask (off: it misread scenery in Anno)

// Render-size and output-size targets for the HUD passes; false = no HUD pass this frame.
bool hud_targets(ID3D12Resource* frame, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh)
{
    ID3D12Device* dev = g_small.device.Get();
    D3D12_RESOURCE_DESC fd = frame->GetDesc();
    if (!g_small.prev || g_small.hud_w != rw || g_small.hud_h != rh || g_small.prev_f != fd.Format) {
        g_small.prev.Reset(); g_small.hud.Reset(); g_small.mask.Reset();
        g_small.prev_valid = false; g_small.hud_fresh = true;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC pd = fd;
        pd.Flags = D3D12_RESOURCE_FLAG_NONE;
        pd.MipLevels = 1;
        pd.DepthOrArraySize = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&g_small.prev))) ||
            !texture(rw, rh, DXGI_FORMAT_R32_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.hud) ||
            !texture(rw, rh, DXGI_FORMAT_R16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.mask)) {
            g_small.prev.Reset(); g_small.hud.Reset(); g_small.mask.Reset();
            return false;
        }
        g_small.hud_w = rw; g_small.hud_h = rh; g_small.prev_f = fd.Format;
    }
    if (!g_small.hread[0]) {
        D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kRing; ++i)
            if (FAILED(dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_small.hread[i])))) {
                for (auto& r : g_small.hread) r.Reset();
                return false;
            }
    }
    if (!g_small.hudup || g_small.up_w != ow || g_small.up_h != oh) {
        if (!texture(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.hudup)) return false;
        g_small.up_w = ow; g_small.up_h = oh;
    }
    return true;
}

// The sharpening target for the upscaled picture, (re)made when the output size or format changes.
bool small_sharp_target(uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    if (g_small.sharp && g_small.sharp_w == w && g_small.sharp_h == h && g_small.sharp_f == f) return true;
    g_small.sharp.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g_small.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                       IID_PPV_ARGS(&g_small.sharp))))
        return false;
    g_small.sharp->SetName(L"NeuralAlias render-small sharpening");
    g_small.sharp_w = w; g_small.sharp_h = h; g_small.sharp_f = f;
    return true;
}

constexpr char kStretchHlsl[] = R"(
Texture2D<float4> t_in : register(t0);
RWTexture2D<float4> u_out : register(u0);
SamplerState s_lin : register(s0);
cbuffer C : register(b0) { uint ow; uint oh; float rx; float ry; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= ow || id.y >= oh) return;
    u_out[id.xy] = t_in.SampleLevel(s_lin, (float2(id.xy) + 0.5) * float2(rx, ry), 0);
})";

// `in` readable (NON_PIXEL_SHADER_RESOURCE), `out` in UNORDERED_ACCESS.
void small_stretch(ID3D12GraphicsCommandList* l, ID3D12Resource* in, ID3D12Resource* out, uint32_t ow, uint32_t oh, uint32_t slot)
{
    ID3D12Device* dev = g_small.device.Get();
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_small.heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(slot) * 2 * g_small.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = typed(in->GetDesc().Format);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(in, &sv, c);
    c.ptr += g_small.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = typed(out->GetDesc().Format);
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(out, nullptr, &uv, c);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_small.heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(slot) * 2 * g_small.inc;
    ID3D12DescriptorHeap* heaps[] = {g_small.heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_small.root.Get());
    l->SetPipelineState(g_small.pso.Get());
    l->SetComputeRootDescriptorTable(0, gh);
    const float rx = 1.0f / static_cast<float>(ow), ry = 1.0f / static_cast<float>(oh);
    uint32_t k[4] = {ow, oh, 0, 0};
    std::memcpy(&k[2], &rx, 4);
    std::memcpy(&k[3], &ry, 4);
    l->SetComputeRoot32BitConstants(1, 4, k, 0);
    l->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
}

void small_note(const char* t) { std::snprintf(g.stats.small_note, sizeof g.stats.small_note, "%s", t); }

// Native HUD: lays this frame's HUD layers onto the upscaled picture. `cur` holds the picture
// (UNORDERED_ACCESS, or NON_PIXEL_SHADER_RESOURCE when *cur_state says so) and is either `out`
// or g_small.sharp; the result lands in the other one, which is returned (UNORDERED_ACCESS).
// The layers go RENDER_TARGET -> NON_PIXEL_SHADER_RESOURCE -> RENDER_TARGET.
ID3D12Resource* layer_composite(ID3D12GraphicsCommandList* l, uint32_t si, ID3D12Resource* cur, ID3D12Resource* out, UINT* out_state,
                                DXGI_FORMAT of, uint32_t ow, uint32_t oh, const na::j2::native_hud::Layer& layer,
                                std::vector<D3D12_RESOURCE_BARRIER>& b)
{
    constexpr UINT RT = D3D12_RESOURCE_STATE_RENDER_TARGET, NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* sharp = g_small.sharp.Get();
    ID3D12Resource* dst = cur == out ? sharp : out;
    if (cur == out) { b.push_back(uav_barrier(out)); add(b, out, *out_state, NPSR); *out_state = NPSR; }
    else { b.push_back(uav_barrier(sharp)); add(b, sharp, UAV, NPSR); add(b, out, *out_state, UAV); *out_state = UAV; }
    add(b, layer.n0, RT, NPSR);
    add(b, layer.n1, RT, NPSR);
    flush(l, b);
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &layer.grey, 4);
    const uint32_t k[8] = {ow, oh, ow, oh, layer.srgb ? 4u : 0u, 0, grey_bits, 0};
    ID3D12Resource* const srv[3] = {cur, layer.n0, layer.n1};
    const DXGI_FORMAT sf[3] = {of, layer.view, layer.view};
    ID3D12Resource* const uav[3] = {dst, nullptr, nullptr};
    const DXGI_FORMAT uf[3] = {of, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
    hud_pass(l, 4, si, srv, sf, uav, uf, k, (ow + 7) / 8, (oh + 7) / 8);
    b.push_back(uav_barrier(dst));
    add(b, layer.n0, NPSR, RT);
    add(b, layer.n1, NPSR, RT);
    if (cur == sharp) add(b, sharp, NPSR, UAV);
    return dst;
}

// I1.4: the frame that just closed reached Present without a deferred
// record (the in-frame detector missed it). Its depth and motion come from here instead: the
// selected scene depth as all submitted work left it, and that frame's own applied camera and
// jitter (else record()'s usual short prediction). Exactly one source per frame: only when no
// deferred record exists for it, and the result is used by this same Present. A depth cleared
// again after its first clear may no longer hold the scene: refused (counted) until a
// record-time snapshot exists. Called with g.m held, inside PresentUpscale's HostWorkScope.
void present_refuse(const char* why)
{
    ++g.stats.small_present_refused;
    std::snprintf(g.stats.small_present_why, sizeof g.stats.small_present_why, "%s", why);
}

bool present_source(ID3D12CommandQueue* queue, ExecuteFn forward)
{
    if (!g_render_small.load(std::memory_order_relaxed) || !na::present::Scaling() || g.latched || !g.dlss_ready ||
        Paused() || g.queue.Get() != queue || !forward || g.frame == 0)
        return false;
    const uint64_t closed = g.frame - 1;
    if (g.def.valid && g.def.frame == closed) return false; // the in-frame source already ran
    if (g.submitted_frame == closed) return false;           // J2 ran for this frame some other way
    uint64_t depth = 0, color = 0;
    na::observe::GetLiveSelection(&depth, &color);
    if (!depth || !color) { present_refuse("no selected scene depth and colour"); return false; }
    if (g.depth_clears_closed > 1) { present_refuse("the scene depth was cleared again after the scene"); return false; }
    SceneInput si;
    si.frame = closed; si.color = color; si.depth = depth;
    if (color == g.small_color && depth == g.small_depth) { si.color_sub = g.small_csub; si.depth_sub = g.small_dsub; }
    else {
        ComPtr<ID3D12Resource> c, d;
        c.Attach(na::observe::AcquireResource(color));
        d.Attach(na::observe::AcquireResource(depth));
        if (!c || !d) { present_refuse("the scene resources are gone"); return false; }
        const auto cd = c->GetDesc(), dd = d->GetDesc();
        if (cd.MipLevels > 1 || cd.DepthOrArraySize > 1 || dd.MipLevels > 1 || dd.DepthOrArraySize > 1) {
            present_refuse("no learned subresource for a mip/array scene");
            return false;
        }
        si.color_sub = si.depth_sub = 0;
    }
    if (g.pcam.valid && g.pcam.frame == closed) {
        si.has_camera = true; si.vp = g.pcam.vp; si.reversed = g.cam_rev;
        si.jitter[0] = g.pcam.px[0]; si.jitter[1] = g.pcam.px[1]; si.injected = true;
    } else si.has_camera = false;
    si.at_present = true;
    PendingHistory pending;
    ID3D12GraphicsCommandList* ours = nullptr;
    const uint32_t slot = g.slot;
    g.frame = closed; // record() works in the frame the inputs belong to
    const bool ok = record(nullptr, 0, depth, color, &ours, pending, nullptr, nullptr, &si);
    g.frame = closed + 1;
    if (!ok || !ours || !g.def.valid || g.def.frame != closed) {
        na::capture::j2::Discard(pending.capture, true);
        present_refuse(g.stats.reason[0] ? g.stats.reason : "record refused");
        return false;
    }
    ID3D12CommandList* one[1] = {ours};
    forward(queue, 1, one);
    g.slot = (g.slot + 1) % kRing;
    g.slots[slot].fence_value = g.fence_next++;
    queue->Signal(g.fence.Get(), g.slots[slot].fence_value);
    g.tracker = pending.tracker;
    if (pending.has_interlopers) g.interlopers = pending.interlopers;
    g.eval_selection_version = pending.selection_version;
    committed_sources(pending);
    picture_submitted(closed);
    g.no_camera_last = pending.no_camera;
    if (pending.reset) g.last_reset_frame = closed;
    if (!pending.keep_reset) g.resume_reset = false;
    if (pending.cut) ++g.stats.cuts;
    na::capture::j2::Discard(pending.capture, false);
    return true;
}

// ---- Render-small jitter witness (generic: compares the game's own consecutive pictures) ----
bool witness_targets(ID3D12Resource* frame, uint32_t rw, uint32_t rh)
{
    ID3D12Device* dev = g_small.device.Get();
    const D3D12_RESOURCE_DESC fd = frame->GetDesc();
    if (!g_small.wread[0]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kRing; ++i)
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_small.wread[i])))) {
                for (auto& r : g_small.wread) r.Reset();
                return false;
            }
    }
    if (!g_small.wprev || g_small.wprev_w != rw || g_small.wprev_h != rh || g_small.wprev_f != fd.Format) {
        g_small.wprev.Reset();
        g_small.wprev_valid = false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC pd = fd;
        pd.Flags = D3D12_RESOURCE_FLAG_NONE; pd.MipLevels = 1; pd.DepthOrArraySize = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                IID_PPV_ARGS(&g_small.wprev))))
            return false;
        g_small.wprev_w = rw; g_small.wprev_h = rh; g_small.wprev_f = fd.Format;
    }
    return true;
}

// Completed counts qualify the same colour source for FUTURE frames. Raster
// injection stays on, and evidence continues after a convention is learned.
// hud_unblend: the un-blended scene at render size (the picture's format) and the readbacks.
bool unblend_target(uint32_t w, uint32_t h, DXGI_FORMAT f)
{
    if (!g_small.ublend || g_small.ublend_w != w || g_small.ublend_h != h || g_small.ublend_f != f) {
        g_small.ublend.Reset();
        if (!texture(w, h, f, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, g_small.ublend)) return false;
        g_small.ublend->SetName(L"NeuralAlias HUD un-blended scene");
        g_small.ublend_w = w; g_small.ublend_h = h; g_small.ublend_f = f;
    }
    if (!g_small.uread[0]) {
        D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (uint32_t i = 0; i < kRing; ++i)
            if (FAILED(g_small.device->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_small.uread[i])))) {
                for (auto& r : g_small.uread) r.Reset();
                return false;
            }
    }
    return true;
}

void unblend_read(uint32_t si)
{
    if (!g_small.uread_valid[si]) return;
    g_small.uread_valid[si] = false;
    uint32_t v[5] = {};
    void* ptr = nullptr;
    const D3D12_RANGE r{0, 20};
    if (FAILED(g_small.uread[si]->Map(0, &r, &ptr)) || !ptr) return;
    std::memcpy(v, ptr, sizeof v);
    const D3D12_RANGE none{0, 0};
    g_small.uread[si]->Unmap(0, &none);
    na::j2::hud_unblend::ReportCheck(v[0], v[1], v[2], v[3], v[4]);
}

// Records the un-blend pass (L0/L1 RENDER_TARGET -> back to RENDER_TARGET; `frame` NON_PIXEL_SHADER_RESOURCE):
// g_small.ublend ends NON_PIXEL_SHADER_RESOURCE, the counts copied to uread[si].
bool unblend_record(ID3D12GraphicsCommandList* l, uint32_t si, ID3D12Resource* frame, DXGI_FORMAT ff, uint32_t rw, uint32_t rh,
                    const na::j2::native_hud::Layer& layer, std::vector<D3D12_RESOURCE_BARRIER>& b)
{
    constexpr UINT RT = D3D12_RESOURCE_STATE_RENDER_TARGET, NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!hud_init() || !unblend_target(rw, rh, ff)) return false;
    add(b, layer.l0, RT, NPSR);
    add(b, layer.l1, RT, NPSR);
    flush(l, b);
    uint32_t grey_bits = 0;
    std::memcpy(&grey_bits, &layer.grey, 4);
    const uint32_t k[8] = {rw, rh, rw, rh, layer.srgb ? 4u : 0u, 0, grey_bits, 0};
    {
        ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(l, 8, si, srv, sf, uav, uf, k, 1, 1);
    }
    b.push_back(uav_barrier(g_small.hud_stats.Get()));
    flush(l, b);
    {
        ID3D12Resource* const srv[3] = {frame, layer.l0, layer.l1};
        const DXGI_FORMAT sf[3] = {ff, layer.view, layer.view};
        ID3D12Resource* const uav[3] = {g_small.ublend.Get(), nullptr, nullptr};
        const DXGI_FORMAT uf[3] = {ff, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        hud_pass(l, 7, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
    }
    b.push_back(uav_barrier(g_small.ublend.Get()));
    b.push_back(uav_barrier(g_small.hud_stats.Get()));
    add(b, g_small.ublend.Get(), UAV, NPSR);
    add(b, g_small.hud_stats.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
    add(b, layer.l0, NPSR, RT);
    add(b, layer.l1, NPSR, RT);
    flush(l, b);
    l->CopyBufferRegion(g_small.uread[si].Get(), 0, g_small.hud_stats.Get(), 64, 32);
    add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
    flush(l, b);
    g_small.uread_valid[si] = true;
    return true;
}

void witness_read(uint32_t si)
{
    if (!g_small.wread_valid[si]) return;
    g_small.wread_valid[si] = false;
    uint32_t v[4] = {};
    void* ptr = nullptr;
    const D3D12_RANGE r{0, 16};
    if (FAILED(g_small.wread[si]->Map(0, &r, &ptr)) || !ptr) return;
    std::memcpy(v, ptr, sizeof v);
    const D3D12_RANGE none{0, 0};
    g_small.wread[si]->Unmap(0, &none);
    if (!(g_small.wread_source[si] == g_small.final_jitter.Key())) return;
    g_small.w_tested += v[0]; g_small.w_unshifted += v[1]; g_small.w_shifted += v[2]; g_small.w_opposite += v[3];
    if (++g_small.w_frames < 60) return;
    g.stats.witness_tested = g_small.w_tested; g.stats.witness_unshifted = g_small.w_unshifted; g.stats.witness_shifted = g_small.w_shifted + g_small.w_opposite;
    ++g.stats.witness_windows;
    if (g_small.final_jitter.Observe(g_small.wread_source[si],
        {g_small.wread_frame[si],g_small.w_tested,g_small.w_unshifted,g_small.w_shifted,g_small.w_opposite}))
        ++g.stats.jitter_input_changes;
    g.stats.jitter_input_convention = static_cast<uint32_t>(g_small.final_jitter.Get());
    g.stats.jitter_input_epoch = g_small.final_jitter.Epoch();
    if (g_small.w_tested >= 20000) {
        if (g_small.w_unshifted > 3 * g_small.w_shifted) ++g_small.w_unseen_windows;
        else if (g_small.w_shifted > g_small.w_unshifted) g_small.w_unseen_windows = 0;
        // Measurement only (the team 20cddb8 point 4): the verdict is reported, it never switches
        // jitter off or resets DLSS history (those switches changed the sampled camera and
        // cut history without repairing anything).
        if (g_small.w_unseen_windows >= 2) {
            if (!g.stats.jitter_unseen) ++g.stats.jitter_unseen_count;
            g.stats.jitter_unseen = true;
            g_small.w_unseen_windows = 0;
        } else if (g_small.w_shifted > g_small.w_unshifted) g.stats.jitter_unseen = false;
    }
    g_small.w_frames = g_small.w_tested = g_small.w_unshifted = g_small.w_shifted = g_small.w_opposite = 0;
}

// HUD fallback counts of the frame that last used this ring slot (its GPU work has completed).
void hud_read(uint32_t si)
{
    if (!g_small.hread_valid[si]) return;
    g_small.hread_valid[si] = false;
    uint32_t v[4] = {};
    void* ptr = nullptr;
    const D3D12_RANGE r{0, 16};
    if (FAILED(g_small.hread[si]->Map(0, &r, &ptr)) || !ptr) return;
    std::memcpy(v, ptr, sizeof v);
    const D3D12_RANGE none{0, 0};
    g_small.hread[si]->Unmap(0, &none);
    // v[0] = mask pixels, v[1] = tested pixels (this slot's parity), at bytes 48 / 52 + 8 * parity.
    const uint32_t px = g_small.hud_w * g_small.hud_h;
    g.stats.hud_fb_mask_px = v[0];
    g.stats.hud_fb_tested_px = v[1];
    g.stats.hud_fb_cover_permille = px ? static_cast<uint32_t>(uint64_t(v[0]) * 1000u / px) : 0u;
    // A HUD rarely covers a third of the screen; more is most likely a menu or misread scenery,
    // which keeps learning but is not protected (it would replace DLSS with NIS over that area).
    g_small.hud_protect_off = g.stats.hud_fb_cover_permille > 300;
}

static bool present_upscale(ID3D12CommandQueue* queue, ID3D12Resource* frame, uint32_t rw, uint32_t rh,
                    ID3D12Resource* out, uint32_t ow, uint32_t oh, bool hdr,
                    const native_hud::Layer* supplied,ID3D12CommandList* replay)
{
    if (!queue || !frame || !out || !rw || !rh || !ow || !oh) return false;
    const bool probe_replay=replay&&native_hud::Automatic();
    if(!supplied)native_hud::AutomaticFrame(frame,queue,rw,rh,ow,oh,false);
    // Native HUD: whether this frame's HUD was drawn into the native layers (then the proxy
    // holds the scene only, which is what DLSS gets).
    na::j2::native_hud::Layer layer;
    bool layer_frame = supplied?(layer=*supplied,true):na::j2::native_hud::TakeFrame(frame, rw, rh, ow, oh, &layer,queue);
    const bool separate_scene=replay&&layer.reconstruction;
    // Without native HUD layers, the game's own HUD-free picture for this frame (the live copy point, one-shot, taken
    // before this route's lock as everywhere else) goes into DLSS and the interface is laid back on after it, whether or
    // not Frame Generation or Neural Rendering is on. When one is, the presenter also asks for a copy of the full-size
    // picture before the interface goes back on (fg_hudfree).
    ID3D12Resource* const fg_hudfree = !replay ? na::present::UpscaleHudFreeTarget() : nullptr;
    // Require a verdict before trying the native split so failed snapshots
    // and preparation cannot silently fall back to processing the interface.
    auto* const native_proof = fg_hudfree && layer_frame && layer.picture && !(layer.native_picture && layer.native_check)
        ? na::present::UpscaleHudProofTarget() : nullptr;
    ComPtr<ID3D12Resource> live_hf; // render size, RENDER_TARGET at rest
    if (!replay) {
        if (!layer_frame) g_small_hud_wanted.store(kSmallHudHold, std::memory_order_relaxed);
        else if (const int left = g_small_hud_wanted.load(std::memory_order_relaxed); left > 0) g_small_hud_wanted.store(left - 1, std::memory_order_relaxed);
    }
    if (!replay && !layer_frame) {
        const char* why = nullptr;
        if (ID3D12Resource* hf = LiveHudFree(&why)) {
            const auto hd = hf->GetDesc();
            if (hd.Width == rw && hd.Height == rh && na::color::ViewFormat(hd.Format) == na::color::ViewFormat(frame->GetDesc().Format)) live_hf = hf;
        }
    }
    const uint32_t paste_encoding = na::color::ShaderMode(na::color::ForStoredPicture(out->GetDesc().Format, hdr));
    const uint64_t hud_epoch = na::present::HudEpoch(); // the copy point this frame's picture was taken at; Decide may move it
    bool hud_keep_out = false; // the shared search has settled where the interface starts
    if (live_hf) {
        na::fg::SmallHud::Sample sample;
        {
            std::lock_guard<std::mutex> lock(g.m);
            if (g_small.fence) sample = g_small.split.Collect(g_small.paste, g_small.fence->GetCompletedValue(), live_hf.Get(), paste_encoding);
        }
        const auto use = g_small.split.Decide(sample); // the presenting thread's only; not under this route's lock (see above)
        hud_keep_out = use == na::fg::SmallHud::Use::KeepOut;
        if (hud_keep_out) full_hud12::Want(ow, oh);
        if (use == na::fg::SmallHud::Use::Searching) na::present::UpscaleHudSearching();
        static na::fg::SmallHud::Use said = na::fg::SmallHud::Use::Searching;
        static bool said_any = false;
        if (!said_any || said != use) {
            said_any = true; said = use;
            if (hud_keep_out) na::eventlog::Emit("small_window12", "hud=kept_out_of_dlss (laid over the full-size picture)");
            else na::eventlog::Emit("small_window12", "hud=through_dlss why=\"%s\"", na::fg::SmallHud::Why(use));
        }
    }
    const ExecuteFn forward = g_forward.load(std::memory_order_relaxed);
    const na::observe::HostWorkScope host; // our list is never observed as the game's
    std::lock_guard<std::mutex> lock(g.m);
    if(replay&&!(g.enabled.load()&&g.def.valid&&g.def.frame==g.frame&&g.def.w==rw&&g.def.h==rh&&
        g.queue.Get()==queue&&g.dlss_ready))return false;
    if (!forward) { ++g.stats.small_failed; small_note("Render-small: no game submission seen yet."); return false; }
    if (!small_init(queue)) { ++g.stats.small_failed; small_note("Render-small could not set up its upscale pass on this queue."); return false; }
    g.stats.small_rw = rw; g.stats.small_rh = rh; g.stats.small_ow = ow; g.stats.small_oh = oh;
    const uint32_t si = g_small.slot;
    if (g_small.value[si] && g_small.fence->GetCompletedValue() < g_small.value[si]) {
        // Six presents behind: never wait on the game's thread; the presenter keeps its old picture.
        ++g.stats.small_failed;
        small_note("Render-small: the upscale ring is still busy (GPU six frames behind).");
        return false;
    }
    // The ring fence proves this slot's previous GPU consumption is finished.
    const auto hud_completed=g_small.fence->GetCompletedValue();
    if(hud_completed!=UINT64_MAX)for(uint32_t j=0;j<kRing;++j)if(g_small.value[j]&&hud_completed>=g_small.value[j]){
        bool identity=false,clean=false;na::j2::native_hud::Picture::ProofReceipt receipt;
        if(g_small.hud_picture[j]&&g_small.hud_picture[j]->ProofAfterCompletion(identity,clean,&receipt)){
            na::j2::native_hud::ReportAutomatic(g_small.hud_ticket[j],receipt.hud_pixels,receipt.separated_pixels);
            if(g_small.native_hud_result[j])na::j2::native_hud::ReportNativePictureResult(identity,receipt.tested,receipt.matched,receipt.maximum_error);
            else na::j2::native_hud::ReportPictureResult(identity,clean,receipt.tested,receipt.matched,receipt.maximum_error);
            const auto& association=g_small.hud_association[j];
            if(association.source)na::j2::hud_unblend::ReportProbe(association.source,association.generation,identity,receipt.tested,receipt.picture_matched);
        }
        g_small.native_hud_result[j]=false;
        g_small.hud_ticket[j]={};
        g_small.hud_association[j]={};
        auto& probe=g_small.canvas_probe[j];
        if(probe.picture&&probe.picture->ProofAfterCompletion(identity,clean,&receipt))
            na::j2::native_hud::ReportCanvasProbe(probe.source,probe.generation,identity,receipt.tested,receipt.matched,receipt.maximum_error);
        probe={};
        g_small.hud_owner[j].reset();g_small.hud_picture[j].reset();
    }
    g_small.hud_owner[si]=layer.owner;
    g_small.hud_picture[si]=layer_frame&&!replay?layer.picture:nullptr;
    g_small.hud_association[si]={layer.association_source,layer.association_generation};
    g_small.hud_ticket[si]=layer.route_ticket;
    if (g_small.owned) na::gpu::Collect();
    g_small.owned_recording=false;
    // The native submit path publishes the guide alongside this evaluation.
    const bool record_nr = !probe_replay && na::nr::WantsInputs();
    if (na::gpu::Enabled() && !record_nr) {
        if(!g_small.owned)g_small.owned=std::make_shared<na::gpu::Recording>();
        g_small.owned_recording=g_small.owned->Open(g_small.device.Get(),queue);
    }
    ID3D12GraphicsCommandList* l = g_small.owned_recording ? g_small.owned->Native() : g_small.list.Get();
    const auto close_list=[&]{return g_small.owned_recording ? g_small.owned->Close() : SUCCEEDED(l->Close());};
    if (!g_small.owned_recording && (FAILED(g_small.alloc[si]->Reset()) || FAILED(l->Reset(g_small.alloc[si].Get(), nullptr)))) {
        ++g.stats.small_failed; small_note("Render-small: could not reset its list."); return false;
    }
    hud_read(si);
    unblend_read(si);
    constexpr UINT PRESENT = D3D12_RESOURCE_STATE_PRESENT, NPSR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    std::vector<D3D12_RESOURCE_BARRIER> b;
    if(layer.picture&&layer.picture->Prepared()&&(layer.unblend||native_hud::Automatic())){
        auto copy=layer.picture->ForkSnapshot(l);
        if(!copy){layer={};layer_frame=false;g_small.hud_picture[si].reset();g_small.hud_owner[si].reset();g_small.hud_ticket[si]={};}
        else {layer.picture=std::move(copy);g_small.hud_picture[si]=layer.picture;}
    }
    add(b, frame, PRESENT, NPSR);
    add(b, out, NPSR, UAV);
    if(layer.probe&&layer.probe->Prepared())layer.probe=layer.probe->ForkSnapshot(l);
    if(layer.probe){
        flush(l,b);
        if(layer.probe->Probe(l,frame,frame->GetDesc().Format))
            g_small.canvas_probe[si]={layer.probe,layer.probe_owner,layer.probe_source,layer.probe_generation};
    }
    if(layer.native_picture&&layer.native_check&&layer.picture){
        flush(l,b);
        const bool native=layer.picture->PresentNative(l,frame,typed(frame->GetDesc().Format),layer.native_picture,layer.native_check,out,false);
        if(!native){
            g_small.hud_picture[si].reset();small_stretch(l,frame,out,ow,oh,si);
            const auto written=uav_barrier(out);l->ResourceBarrier(1,&written);
            sharpen::RecordPicture(g_small.device.Get(),g_sharpen_stretched,l,out,hdr,si,kRing);
        }
        g_small.native_hud_result[si]=native;
        uint32_t hud_capture=0;
        if(na::capture::j2::Armed()&&layer.recording_identity){
            auto id=*layer.recording_identity;id.presentation_only=true;id.owns_present=true;id.present_ordinal=g.frame;
            na::capture::j2::Planes planes;
            planes.color=layer.reconstruction?layer.reconstruction->Scene():id.evaluation_succeeded?layer.picture->Input():layer.picture->Scene();
            planes.output=out;id.color_format=planes.color->GetDesc().Format;
            planes.extra[planes.extra_count++]={"hud_scene",layer.picture->Scene(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            planes.extra[planes.extra_count++]={"hud_full",layer.picture->Full(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            planes.extra[planes.extra_count++]={"hud_native",layer.native_picture,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            planes.extra[planes.extra_count++]={"hud_replay_check",layer.native_check,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            hud_capture=na::capture::j2::RecordEvaluation(l,planes,id);
        }
        add(b,frame,NPSR,PRESENT);add(b,out,UAV,PRESENT);flush(l,b);
        if(!close_list()){na::capture::j2::Discard(hud_capture,false);return false;}
        ID3D12CommandList* work[]={l};
        if(!na::gpu::SubmitMixed(queue,1,work,g_small.owned_recording?g_small.owned.get():nullptr,forward)){na::capture::j2::Discard(hud_capture,false);return false;}
        if(hud_capture)na::capture::j2::Submitted(hud_capture,queue,g.stats.submissions);
        g_small.value[si]=g_small.next++;queue->Signal(g_small.fence.Get(),g_small.value[si]);g_small.slot=(si+1)%kRing;
        if(native)++g.stats.small_hud_layer;
        return true; // DLSS already ran once, before this native HUD replay
    }
    // DLSS needs this frame's depth + motion, recorded on this same queue (so the GPU runs them
    // first), at the picture's size, and a DLSS instance on this device.
    // By number, not "the newest": the next picture may have been recorded already (State::def_before).
    State::Deferred* inputs = &g.def;
    if (!replay && !(g.def.valid && g.def.frame + 1 == g.frame)) {
        const uint64_t given = (std::max)(g.def_given, g.submitted_frame);
        const auto which = na::handover::InputsOf(g.frame, g.def.valid, g.def.frame, g.def_before.valid, g.def_before.frame, given);
        const bool kept = which == na::handover::Inputs::Before || which == na::handover::Inputs::TooLate;
        if (which == na::handover::Inputs::Before) { inputs = &g.def_before; ++g.def_before_used; }
        else if (kept) { ++g.def_before_late; g.def_before.valid = false; } // the next picture's depth is in the textures
        else if (given < g.frame) present_source(queue, forward);
        const uint64_t met = g.def_before_used + g.def_before_late;
        if (kept && (met == 1 || met % 3600 == 0))
            na::eventlog::Emit("small_window12", "next_picture_recorded_before_this_was_shown=%llu own_inputs_used=%llu too_late=%llu",
                               static_cast<unsigned long long>(met), static_cast<unsigned long long>(g.def_before_used),
                               static_cast<unsigned long long>(g.def_before_late));
    }
    const auto& d = *inputs;
    const bool fresh = d.valid && d.frame + (replay?0u:1u) == g.frame && d.w == rw && d.h == rh;
    const bool can_dlss = !probe_replay && fresh && forward && g.dlss_ready && g.device && g.device.Get() == g_small.device.Get() &&
                          g.queue.Get() == queue && g.depth32 && g.motion && Paused() == false;
    if(!supplied)native_hud::AutomaticFrame(frame,queue,rw,rh,ow,oh,can_dlss);
    if (can_dlss) {
        const na::jitter::Source source{d.selection_version,rw,rh,static_cast<uint32_t>(frame->GetDesc().Format)};
        if (!(source == g_small.final_jitter.Key())) {
            g_small.final_jitter.Bind(source);
            g_small.w_frames = g_small.w_tested = g_small.w_unshifted = g_small.w_shifted = g_small.w_opposite = 0;
            g_small.wprev_valid = false;
        }
    }
    witness_read(si);
    g.stats.jitter_input_convention = static_cast<uint32_t>(g_small.final_jitter.Get());
    g.stats.jitter_input_epoch = g_small.final_jitter.Epoch();
    // Declared jitter = the raster offset, as in 0ce11a8 (the tester 2026-11-04: since the calibration
    // declared 0 from 5d5b0f5 on, jitter stopped improving the picture and it blurred over time;
    // declaring the offset is the behaviour that looked far better). The calibration keeps
    // measuring and logging (j2jitter / jitter_witness) but no longer changes the declaration.
    const na::jitter::Sample colour_jitter{d.jx, d.jy};
    const neural_alias::JitterDiagnostic debug_jitter{na::settings::Get().j2_debug_jitter.load(std::memory_order_relaxed)};
    const auto declared = debug_jitter.Declared(colour_jitter.x, colour_jitter.y);
    const auto jitter_history = neural_alias::JitterHistoryForFrame(g.small_jitter_history, g.jitter_on,
        colour_jitter.x != 0.f || colour_jitter.y != 0.f, debug_jitter);
    bool dlss = false;
    bool evaluation_reset = false;
    bool small_shifted = false; // DLSS got the jitter-shifted colour (g_small.jshift, back to UAV after)
    // HUD separation: on when [j2] hud_nis > 0, for SDR pictures, once the last frame is held.
    const uint32_t hud_nis = na::settings::Get().j2_hud_nis.load(std::memory_order_relaxed);
    const bool hud_want = !native_hud::Automatic()&&!layer_frame && g_hud_mask_on.load(std::memory_order_relaxed) && hud_nis > 0 && !hdr && can_dlss &&
                          hud_init() && hud_targets(frame, rw, rh, ow, oh);
    const DXGI_FORMAT of = typed(out->GetDesc().Format);
    if (live_hf && !g_small.paste.Ready() && na::fg::HudPaste::Prepared(g_small.device.Get()) && g_small.paste_door.Try(GetTickCount64()) && g_small.paste.Init(g_small.device.Get(), /*measure_coverage=*/true)) g_small.paste_door.Open();
    // The interface is laid back on only by a pass that is ready for this picture: otherwise DLSS keeps the game's picture.
    // It is measured whatever was decided, so the search goes on while the interface still goes through DLSS.
    const bool read_live_hf = live_hf && can_dlss && !hud_want && g_small.paste.Ready() && g_small.paste.ScaledReady(paste_encoding);
    const bool use_live_hf = read_live_hf && hud_keep_out;
    bool hud_measured = false;
    bool fg_written = false; // the presenter's HUD-free picture was recorded
    const auto copy_hudfree = [&](ID3D12Resource* src, UINT src_state) {
        constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST,
                       NPS = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (src_state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) b.push_back(uav_barrier(src));
        add(b, src, src_state, SRC);
        add(b, fg_hudfree, NPS, DST);
        flush(l, b);
        l->CopyResource(fg_hudfree, src);
        add(b, src, SRC, src_state);
        add(b, fg_hudfree, DST, NPS);
        flush(l, b);
        fg_written = true;
    };
    // hud_unblend: the UI's effect is removed from DLSS's input first; the layers are laid on only
    // while the self-check agrees (else the picture is exactly the game's).
    ID3D12Resource* unblended = nullptr;
    bool unblend_ran = false;
    if (layer_frame && layer.unblend && layer.l0 && layer.l1 && !layer.picture) {
        unblend_ran = unblend_record(l, si, frame, typed(frame->GetDesc().Format), rw, rh, layer, b);
        if (unblend_ran && layer.compose) unblended = g_small.ublend.Get();
    }
    const bool hud_layer = layer_frame && !layer.picture && (!layer.unblend || (layer.compose && unblended)) && hud_init() && small_sharp_target(ow, oh, of);
    if (layer_frame && !layer.picture && !hud_layer) small_note("Render-small: the native HUD could not be laid on (no composite pass); HUD missing this frame.");
    bool draw_picture=probe_replay; // native/check discovery replay, without a second DLSS evaluation
    const auto small_quality = na::dlss::QualityForScale(rw, rh, ow, oh);
    const auto small_preset = PresetFor(na::settings::Get().j2_preset.load(), small_quality, PresetRoute::SmallWindow);
    bool hud_mask = false; // mask holds this frame's HUD and is applied
    bool hud_ran = false;  // the fallback passes ran (mask in NON_PIXEL_SHADER_RESOURCE until the end)
    const DXGI_FORMAT ff = typed(frame->GetDesc().Format);
    // Jitter witness inputs: this frame against the previous DLSS frame, when consecutive and the
    // declared jitter moved by at least a fifth of a pixel (else no verdict is possible).
    const float wdx = d.jx - g_small.wjx, wdy = d.jy - g_small.wjy;
    const bool witness = can_dlss && g.jitter_on && !g.jitter_unseen && g_small.wprev_valid && g_small.wprev_frame + 1 == d.frame &&
                         g_small.wprev_w == rw && g_small.wprev_h == rh && g_small.wprev_f == frame->GetDesc().Format &&
                         (wdx * wdx + wdy * wdy) >= 0.04f && hud_init();
    if (can_dlss) {
        add(b, g.motion.Get(), UAV, NPSR);
        if (read_live_hf) add(b, live_hf.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, NPSR);
        flush(l, b);
        if(layer_frame&&layer.picture) {
            draw_picture=separate_scene||layer.picture->Prepare(l,frame,ff,g.motion.Get(),layer.n0,layer.n1,layer.view,layer.grey,layer.srgb,layer.clean_allowed,of,false);
        }
        if(replay&&!draw_picture){
            close_list();g_small.hud_picture[si].reset();g_small.hud_owner[si].reset();
            return false; // no NGX creation/evaluation has been recorded
        }
        if (witness) {
            const DXGI_FORMAT wf = typed(frame->GetDesc().Format);
            uint32_t k[8] = {rw, rh, 0, 0, 0, 0, 0, 0};
            std::memcpy(&k[6], &wdx, 4); std::memcpy(&k[7], &wdy, 4);
            {
                ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 6, si, srv, sf, uav, uf, k, 1, 1);
            }
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            flush(l, b);
            {
                ID3D12Resource* const srv[3] = {frame, g_small.wprev.Get(), g.motion.Get()};
                const DXGI_FORMAT sf[3] = {wf, wf, DXGI_FORMAT_R32G32_FLOAT};
                ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 5, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
            }
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            add(b, g_small.hud_stats.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
            flush(l, b);
            l->CopyBufferRegion(g_small.wread[si].Get(), 0, g_small.hud_stats.Get(), 32, 16);
            add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
            flush(l, b);
            g_small.wread_valid[si] = true;
            g_small.wread_source[si] = g_small.final_jitter.Key();
            g_small.wread_frame[si] = d.frame;
            ++g.stats.witness_frames;
        }
        if (hud_want && g_small.prev_valid) {
            g_small.hud_parity ^= 1u;
            // The learned map survives camera cuts and gaps (a HUD does); only a new size clears it.
            const bool forget = g_small.hud_fresh;
            g_small.hud_fresh = false;
            const uint32_t k[8] = {rw, rh, ow, oh, ((d.jx != 0.f || d.jy != 0.f) ? 2u : 0u) | (forget ? 4u : 0u) | (g_small.hud_protect_off ? 8u : 0u),
                                   g_small.hud_parity, 0, 0};
            {
                ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                ID3D12Resource* const uav[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 3, si, srv, sf, uav, uf, k, 1, 1);
            }
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            flush(l, b);
            {
                ID3D12Resource* const srv[3] = {frame, g_small.prev.Get(), g.motion.Get()};
                const DXGI_FORMAT sf[3] = {ff, ff, DXGI_FORMAT_R32G32_FLOAT};
                ID3D12Resource* const uav[3] = {nullptr, g_small.hud.Get(), nullptr};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_UNKNOWN};
                hud_pass(l, 0, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
            }
            b.push_back(uav_barrier(g_small.hud.Get()));
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            add(b, g.motion.Get(), NPSR, UAV);
            flush(l, b);
            {
                ID3D12Resource* const srv[3] = {nullptr, nullptr, nullptr};
                const DXGI_FORMAT sf[3] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                ID3D12Resource* const uav[3] = {g.motion.Get(), g_small.hud.Get(), g_small.mask.Get()};
                const DXGI_FORMAT uf[3] = {DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16_FLOAT};
                hud_pass(l, 1, si, srv, sf, uav, uf, k, (rw + 7) / 8, (rh + 7) / 8);
            }
            b.push_back(uav_barrier(g.motion.Get()));
            b.push_back(uav_barrier(g_small.mask.Get()));
            b.push_back(uav_barrier(g_small.hud_stats.Get()));
            add(b, g.motion.Get(), UAV, NPSR);
            add(b, g_small.mask.Get(), UAV, NPSR);
            add(b, g_small.hud_stats.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
            flush(l, b);
            l->CopyBufferRegion(g_small.hread[si].Get(), 0, g_small.hud_stats.Get(), 48 + 8 * g_small.hud_parity, 8);
            add(b, g_small.hud_stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
            flush(l, b);
            g_small.hread_valid[si] = true;
            hud_ran = true;
            ++g.stats.hud_fb_frames;
            // Applied: zero motion (dilate), DLSS's current-colour bias and the NIS HUD pixels.
            hud_mask = !g_small.hud_protect_off;
            if (hud_mask) ++g.stats.hud_fb_applied; else ++g.stats.hud_fb_learn_only;
        }
        na::dlss::EvalDesc e{};
        e.color = separate_scene?layer.reconstruction->Scene():draw_picture?layer.picture->Input():unblended?unblended:use_live_hf?live_hf.Get():frame;
        const DXGI_FORMAT input_format=typed(e.color->GetDesc().Format);
        // Jitter shift: the declared offset moved into the colour, so the picture does not shake.
        if (!vpj_mode() && (colour_jitter.x != 0 || colour_jitter.y != 0) && na::settings::Get().j2_jitter_shift.load(std::memory_order_relaxed) != 0 &&
            jshift_target(g_small.jshift, rw, rh, input_format) &&
            jshift_dispatch(l, e.color, g_small.jshift.Get(), rw, rh, input_format, colour_jitter.x, colour_jitter.y, kRing + si)) {
            b.push_back(uav_barrier(g_small.jshift.Get()));
            add(b, g_small.jshift.Get(), UAV, NPSR);
            flush(l, b);
            e.color = g_small.jshift.Get();
            small_shifted = true;
        }
        e.depth = g.depth32.Get();
        e.motion = g.motion.Get();
        e.output = out;
        e.render_w = e.max_render_w = rw;
        e.render_h = e.max_render_h = rh;
        e.out_w = ow;
        e.out_h = oh;
        e.quality = small_quality;
        e.preset = small_preset;
        e.view_id = kSmallViewId;
        e.jitter_x = declared.x;
        e.jitter_y = declared.y;
        g_small.last_jx = d.jx; g_small.last_jy = d.jy;
        // History continues only from the evaluation of the inputs before these, at the same sizes: this frame's motion
        // goes back to them. A picture shown in between without a scene of its own (a game that draws its scene for every
        // second picture, a frame whose scene was not recognised) does not end it; a longer gap is in d.reset.
        e.reset = d.reset || neural_alias::JitterHistoryChanged(g.small_jitter_history, jitter_history) ||
                  g.small_last == 0 || d.count != g.small_count + 1 ||
                  g.small_ow != ow || g.small_oh != oh || g.small_rw != rw || g.small_rh != rh ||
                  g_small.applied_jitter_epoch != g_small.final_jitter.Epoch();
        e.hdr = separate_scene?is_float_color(e.color->GetDesc().Format):hdr;
        e.depth_inverted = d.reversed;
        if (na::dlss::UsingFsr316() && d.camera_valid) na::fsr316::SetPerspective(e, d.vp_cur);
        e.auto_exposure = true;
        e.keep_scene_alpha = false; // the finished picture: no effect of the game reads it any more
        // HUD protection: DLSS trusts this frame's colour where the learned mask says HUD.
        e.bias_current_color = draw_picture&&!separate_scene?layer.picture->Mask():hud_mask?g_small.mask.Get():nullptr;
        evaluation_reset = e.reset;
        using RestartWhy = na::referee::RestartWhy;
        const RestartWhy restart_why = na::handover::WhyOf({e.reset != 0, d.reset != 0, d.why, g.small_last == 0,
            g.small_ow != ow || g.small_oh != oh || g.small_rw != rw || g.small_rh != rh, d.count != g.small_count + 1});
        if (!probe_replay && !replay) na::level_change::BeforeFrame(queue, g_small.device.Get(), {e.view_id, static_cast<uint32_t>(e.quality), ow, oh}, "dx12");
        e.load_beside = true;
        e.never_hold = g_small_gap.since_ms != 0 || g.small_ow != ow || g.small_oh != oh || g.small_rw != rw || g.small_rh != rh;
        dlss = na::dlss::Evaluate(l, e, &evaluation_reset);
        if (dlss && evaluation_reset && !probe_replay && !replay) {
            na::history::StartedOver({na::nr::FrameSource::Dx12, d.frame}, restart_why);
        }
        // As after DLSS inside the frame: while a measured scene cut waits for its reset, the output still holds the old
        // scene, so those frames show the picture DLSS was given, enlarged. Decided on the GPU; nothing on other frames.
        if (dlss) {
            b.push_back(uav_barrier(out));
            flush(l, b);
            compute_flow::RecordCutShow(l, d.cut, e.color, out);
        }
        // Frame Generation on top of render-small: it works on the full-size picture after this upscale. Its depth and
        // motion are this frame's at render size (as the Fold gives them), with no game camera (the proven camera-free
        // configuration), published when this list is submitted (the forward goes through Frame Generation's Execute).
        if (dlss && !probe_replay && g_live_fg.load(std::memory_order_relaxed) && na::fg::WantsInputs()) {
            flush(l, b);
            na::fg::EvalInputs fin{};
            fin.engine_frame = d.frame;
            fin.depth = e.depth;
            fin.motion = e.motion;
            fin.render_w = rw; fin.render_h = rh;
            fin.out_w = ow; fin.out_h = oh;
            fin.jitter_x = e.jitter_x; fin.jitter_y = e.jitter_y;
            fin.mv_scale_x = e.mv_scale_x; fin.mv_scale_y = e.mv_scale_y;
            fin.mv_low_res = true;
            fin.depth_inverted = e.depth_inverted ? 1u : 0u;
            fin.camera_near = e.camera_near; fin.camera_far = e.camera_far;
            fin.vertical_fov = e.vertical_fov; fin.infinite_depth = e.infinite_depth;
            fin.camera_free = true;
            fin.cut_word = [cut = d.cut](ID3D12GraphicsCommandList* list, ID3D12Resource* into) { return compute_flow::RecordCutWord(list, cut, into); };
            fin.camera_jump = d.camera_jump;
            fin.picture = {na::nr::FrameSource::Dx12, d.frame};
            na::fg::OnEvaluate(l, fin);
        }
        if (dlss && record_nr) {
            na::nr::EvalInputs guides{};
            guides.depth = e.depth;
            guides.motion = e.motion;
            guides.render_w = e.render_w;
            guides.render_h = e.render_h;
            guides.out_w = e.out_w;
            guides.out_h = e.out_h;
            guides.mv_scale_x = e.mv_scale_x;
            guides.mv_scale_y = e.mv_scale_y;
            guides.depth_inverted = e.depth_inverted ? 1u : 0u;
            guides.frame = {na::nr::FrameSource::Dx12, d.frame};
            na::nr::OnEvaluate(l, guides);
        }
        if (small_shifted) { add(b, g_small.jshift.Get(), NPSR, UAV); flush(l, b); }
        // Debug view (the tester 2026-11-04: the views showed nothing in render-small, where DLSS runs
        // here and the in-frame path that drew them no longer evaluates): replace the picture with
        // the motion/depth view, then skip sharpening and the HUD so the view is what you see.
        const int dv = dlss ? g_debug_view.load(std::memory_order_relaxed) : 0;
        bool debug_shown = false;
        if (dv >= 1 && dv <= 3) {
            b.push_back(uav_barrier(out));
            flush(l, b);
            debug_shown = debug_record(l, dv, out, of, ow, oh, rw, rh, kRing + si);
            if (debug_shown) b.push_back(uav_barrier(out));
        }
        add(b, g.motion.Get(), NPSR, UAV);
        if (dlss) g_small.applied_jitter_epoch = g_small.final_jitter.Epoch();
        if (dlss && debug_shown) {
            g.small_last = d.frame; g.small_count = d.count;
            g.small_ow = ow; g.small_oh = oh; g.small_rw = rw; g.small_rh = rh;
            flush(l, b);
        } else if (dlss) {
            g.small_last = d.frame; g.small_count = d.count;
            g.small_ow = ow; g.small_oh = oh; g.small_rw = rw; g.small_rh = rh;
            // After DLSS: sharpening on the picture, then the HUD from
            // NIS over it where the mask says HUD. The picture moves between `out` and `sharp`
            // (`cur`); it ends in `out`, UNORDERED_ACCESS, as DLSS left it.
            const uint32_t pct = na::settings::SharpenStrength(na::settings::Get().j2_sharpness.load(std::memory_order_relaxed));
            const bool have_sharp = (pct || hud_mask || hud_layer) && small_sharp_target(ow, oh, of);
            ID3D12Resource* sharp = g_small.sharp.Get();
            ID3D12Resource* cur = out;
            UINT out_state = UAV;
            if (pct && have_sharp) {
                b.push_back(uav_barrier(out));
                add(b, out, UAV, NPSR);
                out_state = NPSR;
                flush(l, b);
                if (sharpen_dispatch(l, out, sharp, ow, oh, pct, of, kRing + si, sharpen::ValuesOf(of, hdr))) {
                    b.push_back(uav_barrier(sharp));
                    cur = sharp;
                    ++g.stats.small_sharpened;
                }
            }
            if (hud_mask && have_sharp) {
                if (g_hud_nis.Dispatch(g_small.device.Get(), l, frame, ff, rw, rh, g_small.hudup.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT,
                                       ow, oh, false, static_cast<float>(hud_nis) / 100.f, si)) {
                    b.push_back(uav_barrier(g_small.hudup.Get()));
                    add(b, g_small.hudup.Get(), UAV, NPSR);
                    ID3D12Resource* dst = cur == out ? sharp : out;
                    if (cur == out) { b.push_back(uav_barrier(out)); add(b, out, out_state, NPSR); out_state = NPSR; }
                    else { add(b, sharp, UAV, NPSR); add(b, out, out_state, UAV); out_state = UAV; }
                    flush(l, b);
                    const uint32_t k[8] = {rw, rh, ow, oh, 0, 0, 0, 0};
                    ID3D12Resource* const srv[3] = {cur, g_small.hudup.Get(), g_small.mask.Get()};
                    const DXGI_FORMAT sf[3] = {of, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_FLOAT};
                    ID3D12Resource* const uav[3] = {dst, nullptr, nullptr};
                    const DXGI_FORMAT uf[3] = {of, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
                    hud_pass(l, 2, si, srv, sf, uav, uf, k, (ow + 7) / 8, (oh + 7) / 8);
                    b.push_back(uav_barrier(dst));
                    add(b, g_small.hudup.Get(), NPSR, UAV);
                    if (cur == sharp) add(b, sharp, NPSR, UAV);
                    cur = dst;
                    ++g.stats.small_hud;
                }
            }
            if (hud_layer && have_sharp) {
                // The native HUD layers kept the interface out of DLSS: this is the picture without it (they check
                // themselves; nothing for the copy point's judge).
                if (fg_hudfree) copy_hudfree(cur, cur == out ? out_state : UAV);
                cur = layer_composite(l, si, cur, out, &out_state, of, ow, oh, layer, b);
                ++g.stats.small_hud_layer;
            }
            if (cur == sharp) { // the picture is in `sharp`: back into `out`
                constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
                add(b, sharp, UAV, SRC);
                add(b, out, out_state, DST);
                flush(l, b);
                l->CopyResource(out, sharp);
                add(b, sharp, SRC, UAV);
                out_state = DST;
            }
            add(b, out, out_state, UAV);
            if (use_live_hf) {
                // DLSS was given the picture without the interface: that is Frame Generation's, then the interface is laid
                // back over the full-size result from the drawn picture.
                if (fg_hudfree) copy_hudfree(out, UAV);
                b.push_back(uav_barrier(out));
                flush(l, b);
                ID3D12Resource *hud_drawn = nullptr, *hud_keep = nullptr; // the interface at the screen's own size, where the game's draws could be run again
                const bool hud_full = full_hud12::Resolve(l, live_hf.Get(), ow, oh, &hud_drawn, &hud_keep);
                const bool pasted = g_small.paste.RecordScaled(l, out, frame, live_hf.Get(), rw, rh, ow, oh, of, si, paste_encoding, hud_drawn, hud_keep);
                if (hud_full) full_hud12::Resolved(l);
                if (pasted) ++g.stats.small_hud_layer;
                else {
                    fg_written = false;
                    small_stretch(l, frame, out, ow, oh, si);
                    na::present::UpscaleCompositionFailed();
                    small_note("Render-small: interface paste failed; retained the complete game picture.");
                }
            }
        } else {
            if (na::dlss::Loading()) small_note("Render-small: DLSS is loading beside the game; stretched meanwhile.");
            else {
                ++g.stats.small_dlss_failed;
                char why[128];
                std::snprintf(why, sizeof why, "Render-small: DLSS refused the frame (%s); stretched.",
                              na::dlss::GetStats().reason[0] ? na::dlss::GetStats().reason : "no reason given");
                small_note(why);
            }
        }
        // The restart these inputs asked for has happened: the ones after them carried it on only in case it would not.
        if (inputs == &g.def_before && d.reset && dlss && g.def.carried) g.def.reset = g.def.carried = false;
        inputs->valid = false; // used (or refused) once
    } else if(!probe_replay) {
        // DLSS for this size is made while the scene's depth and motion are still on their way, not after them. Never before
        // the game has changed size: the larger feature still in use would be spoiled by a smaller one made beside it.
        if (!replay && !fresh && rw < ow && rh < oh && g.dlss_ready && !Paused() && !na::memory_watch::Crowded()) {
            na::dlss::EvalDesc e{};
            e.render_w = e.max_render_w = rw; e.render_h = e.max_render_h = rh;
            e.out_w = ow; e.out_h = oh;
            e.quality = small_quality;
            e.preset = small_preset;
            e.view_id = kSmallViewId;
            e.depth_inverted = d.reversed;
            e.hdr = hdr;
            e.auto_exposure = true;
            na::dlss::PrepareFeature(e);
        }
        small_note(!d.valid ? "Render-small: no depth and motion yet for this frame; stretched."
                   : d.frame + 1 != g.frame ? "Render-small: this frame's scene was not captured; stretched."
                   : (d.w != rw || d.h != rh) ? "Render-small: the scene is not the picture's size; stretched."
                   : g.queue.Get() != queue ? "Render-small: the scene was drawn on another queue; stretched."
                   : "Render-small: DLSS is not ready; stretched.");
    }
    if (hud_ran) add(b, g_small.mask.Get(), NPSR, UAV);
    if (unblend_ran) add(b, g_small.ublend.Get(), NPSR, UAV);
    if (read_live_hf) {
        if (g_small.split.WantsSample()) {
            flush(l, b);
            hud_measured = g_small.paste.MeasureCoverage(l, frame, live_hf.Get(), rw, rh, frame->GetDesc().Format, paste_encoding);
        }
        add(b, live_hf.Get(), NPSR, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (!dlss) {
        flush(l, b);
        small_stretch(l, separate_scene?layer.reconstruction->Scene():probe_replay?layer.picture->Scene():replay&&draw_picture?layer.picture->Input():unblended?unblended:frame, out, ow, oh, si);
        if (!probe_replay) {
            const auto written = uav_barrier(out);
            l->ResourceBarrier(1, &written);
            sharpen::RecordPicture(g_small.device.Get(), g_sharpen_stretched, l, out, hdr, si, kRing);
        }
        if(!probe_replay)g.small_last = 0; // discovery never changes reconstruction history
        if (hud_layer) { // the native HUD over the stretched scene, then back into `out`
            UINT out_state = UAV;
            layer_composite(l, si, out, out, &out_state, of, ow, oh, layer, b);
            constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
            ID3D12Resource* sharp = g_small.sharp.Get();
            add(b, sharp, UAV, SRC);
            add(b, out, out_state, DST);
            flush(l, b);
            l->CopyResource(out, sharp);
            add(b, sharp, SRC, UAV);
            add(b, out, DST, UAV);
            ++g.stats.small_hud_layer;
        }
    }
    if(dlss&&draw_picture&&!replay){
        flush(l,b);
        // Prepare may have kept part or all of the interface in DLSS's input.
        // The same GPU proof that chose that input qualifies the effects copy.
        const bool candidate = layer.clean_allowed && native_proof;
        if (layer.picture->Composite(l, out, candidate ? fg_hudfree : nullptr, native_proof)) {
            ++g.stats.small_hud_layer;
            fg_written = candidate;
        } else {
            // Never show the intermediate picture with its interface removed.
            g_small.hud_ticket[si] = {};
            fg_written = false;
            const auto ordered = uav_barrier(out);
            l->ResourceBarrier(1, &ordered);
            small_stretch(l, frame, out, ow, oh, si);
            na::present::UpscaleCompositionFailed();
            small_note("Render-small: the native interface could not be restored; retained the complete game picture.");
        }
    }
    if(!dlss)g_small.hud_ticket[si]={};
    if(replay&&draw_picture){flush(l,b);(separate_scene?layer.reconstruction:layer.picture)->SeedNativeAlpha(l,out);}
    if(separate_scene&&layer.ui_output&&!layer.picture->SeedNativeScene(l,layer.ui_output,layer.ui_view)){
        close_list();++g.stats.small_failed;small_note("Native HUD background could not be seeded.");return false;
    }
    // The jitter witness compares the next frame with this one.
    if (dlss && g.jitter_on && !g.jitter_unseen && witness_targets(frame, rw, rh)) {
        constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
        add(b, frame, NPSR, SRC);
        add(b, g_small.wprev.Get(), NPSR, DST);
        flush(l, b);
        l->CopyResource(g_small.wprev.Get(), frame);
        add(b, frame, SRC, NPSR);
        add(b, g_small.wprev.Get(), DST, NPSR);
        g_small.wprev_valid = true;
        g_small.wprev_frame = g.small_last;
        g_small.wjx = g_small.last_jx; g_small.wjy = g_small.last_jy;
    } else g_small.wprev_valid = false;
    // The HUD passes compare with this frame next time.
    if (hud_want) {
        constexpr UINT SRC = D3D12_RESOURCE_STATE_COPY_SOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST;
        add(b, frame, NPSR, SRC);
        add(b, g_small.prev.Get(), NPSR, DST);
        flush(l, b);
        l->CopyResource(g_small.prev.Get(), frame);
        add(b, frame, SRC, NPSR);
        add(b, g_small.prev.Get(), DST, NPSR);
        g_small.prev_valid = true;
    } else if (!can_dlss || hud_nis == 0 || !g_hud_mask_on.load(std::memory_order_relaxed)) {
        g_small.prev_valid = false; // a gap: the next comparison would be against an old frame
        // The learned map is kept: the HUD is still where it was (it is cleared on a new size).
    }
    // Evidence capture (F8 / "Capture"): render-small had none, so a flicker in the upscaled
    // picture could not be measured. Colour = DLSS's
    // input (the proxy, scene only), output = the final picture with the native HUD on it.
    uint32_t capture = 0;
    if (!probe_replay&&(dlss||replay) && (na::capture::j2::Armed()||replay)) {
        b.push_back(uav_barrier(out));
        flush(l, b);
        na::capture::j2::Planes cp;
        cp.color = separate_scene?layer.reconstruction->Scene():draw_picture?layer.picture->Input():frame; // actual NGX input, NPSR
        cp.depth = g.depth32.Get();        // NPSR
        cp.motion = g.motion.Get();        cp.motion_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cp.output = out;                   // UAV
        na::capture::j2::Identity ci;
        ci.present_ordinal = g.frame;
        ci.submission = g.stats.submissions;
        ci.view_id = static_cast<uint32_t>(kSmallViewId);
        ci.route = static_cast<uint32_t>(na::j2::Route::Between);
        ci.width = rw;
        ci.height = rh;
        ci.color_format = static_cast<uint32_t>(cp.color->GetDesc().Format);
        ci.jitter_x = declared.x;
        ci.jitter_y = declared.y;
        ci.raster_jitter_x = d.jx; ci.raster_jitter_y = d.jy;
        ci.jitter_convention = static_cast<uint32_t>(g_small.final_jitter.Get());
        ci.jitter_epoch = g_small.final_jitter.Epoch();
        ci.reset = evaluation_reset ? 1u : 0u;
        ci.preset = small_preset;
        ci.sharpness = na::settings::Get().j2_sharpness.load(std::memory_order_relaxed);
        // 2026-11-04: this evaluation's output IS the presented picture (no overlay pairing),
        // plus the camera the motion shader used and the planes behind each motion vector.
        ci.owns_present = true;
        ci.inputs_frame = d.frame;
        ci.camera_valid = d.camera_valid;
        for (int i = 0; i < 16; ++i) { ci.vp_cur[i] = d.vp_cur[i]; ci.vp_prev[i] = d.vp_prev[i]; ci.inv_vp_cur[i] = d.inv_cur[i]; }
        for (int i = 0; i < 3; ++i) ci.eye[i] = d.eye[i];
        ci.camera_source = d.camera_source; ci.camera_age = d.camera_age;
        ci.camera_offset = g.camera_offset; ci.camera_param = g.camera_param;
        ci.selection_version = d.selection_version;
        ci.tracker_restart = d.tracker_restart ? 1u : 0u; ci.cut_reason = d.cut_reason;
        ci.camera_cut = d.reset ? 1u : 0u;
        ci.depth_reversed = d.reversed ? 1u : 0u;
        ci.flow_ran = d.flow_ran ? 1u : 0u;
        ci.motion_origin = d.motion_origin;
        ci.flow_jitter_x=d.flow_jitter_x;ci.flow_jitter_y=d.flow_jitter_y;
        ci.flow_jitter_convention=d.flow_jitter_convention;ci.flow_jitter_epoch=d.flow_jitter_epoch;
        ci.flow_loosen = na::settings::kObjectFlowLoosen;
        uint64_t sel_d = 0, sel_c = 0;
        na::observe::GetLiveSelection(&sel_d, &sel_c);
        ci.view_depth = sel_d; ci.view_color = sel_c;
        auto extra = [&](const char* name, ID3D12Resource* r, D3D12_RESOURCE_STATES st) {
            if (r && cp.extra_count < na::capture::j2::kMaxExtra) cp.extra[cp.extra_count++] = {name, r, st};
        };
        extra("provenance", g.provenance.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        extra("scene_color", d.scene_color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (d.flow_ran) {
            extra("flow_residual", d.flow_residual, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            extra("flow_valid", d.flow_valid, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            extra("flow_mask", d.flow_mask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        if (layer_frame) {
            extra("hud_n0", layer.n0, D3D12_RESOURCE_STATE_RENDER_TARGET);
            extra("hud_n1", layer.n1, D3D12_RESOURCE_STATE_RENDER_TARGET);
            // Un-blend evidence: the UI replayed over black / grey at render size (with the
            // back buffer, P = L0 + m*S can be checked offline pixel by pixel).
            if (layer.unblend) { extra("hud_l0", layer.l0, D3D12_RESOURCE_STATE_RENDER_TARGET); extra("hud_l1", layer.l1, D3D12_RESOURCE_STATE_RENDER_TARGET); }
            if(draw_picture){extra("hud_scene",layer.picture->Scene(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);extra("hud_full",layer.picture->Full(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if(!separate_scene)extra("hud_draw_mask",layer.picture->Mask(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);}
        }
        if(layer.probe){extra("hud_probe_candidate",layer.probe->Full(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ci.hud_probe_source=layer.probe_source;ci.hud_probe_generation=layer.probe_generation;}
        ci.evaluation_succeeded=dlss;
        if(replay&&layer.recording_identity)*layer.recording_identity=ci;
        if(!replay)capture = na::capture::j2::RecordEvaluation(l, cp, ci);
    }
    b.push_back(uav_barrier(out));
    add(b, frame, NPSR, PRESENT);
    add(b, out, UAV, PRESENT);
    flush(l, b);
    if (!close_list()) {
        na::capture::j2::Discard(capture, false);
        // The list may hold transitions already recorded: never submit it. The presenter
        // keeps its old picture; the frame/out states are unchanged because nothing ran.
        ++g.stats.small_failed;
        small_note("Render-small: its upscale list was rejected.");
        g.latched = true;
        note_retryable_latch("the render-small upscale list was rejected");
        return false;
    }
    ID3D12CommandList* lists[] = {l,replay};const UINT count=replay?2u:1u;
    if (dlss) na::dlss::BeforeExecute(queue, count, lists);
    bool submitted;
    {
        na::recordings::Submission recorded(queue,count,lists);
        submitted=na::gpu::SubmitMixed(queue,count,lists,g_small.owned_recording?g_small.owned.get():nullptr,forward);
    }
    if(!submitted){
        na::capture::j2::Discard(capture,false);++g.stats.small_failed;return false;
    } // native HUD stays before this frame's completion fence
    // The last lists of a level kept its motion working set (over 200 MB) for as long as DLAA was on afterwards.
    na::recordings::RunsOnce(l);
    if (dlss) {
        na::dlss::OnExecuted(queue, count, lists);
        g.small_jitter_history = jitter_history;
    }
    if (capture) na::capture::j2::Submitted(capture, queue, g.stats.submissions);
    g_small.value[si] = g_small.next++;
    queue->Signal(g_small.fence.Get(), g_small.value[si]);
    g_small.slot = (si + 1) % kRing;
    g_small.keep_hudfree[si] = read_live_hf ? live_hf : nullptr;
    if (hud_measured) g_small.split.Submitted(g_small.value[si], live_hf.Get(), paste_encoding, hud_epoch);
    if (dlss && fg_written) na::present::UpscaleHudFreeWritten();
    if (dlss && !replay && (use_live_hf || hud_layer || draw_picture)) na::present::UpscaleHudFreeSeen();
    if (!dlss && !replay) na::present::UpscaleMissed(); // stretched: the presenter may show the last picture instead
    if(probe_replay)return true; // not a presented scene, capture gap, camera cut or history event
    {   // Every frame, cheap (CPU): the capture's frames.csv shows the frames around a stretch/reset.
        na::capture::j2::FrameNote fnote;
        fnote.frame = g.frame;
        fnote.dlss = dlss ? 1u : 0u;
        fnote.reset = dlss && evaluation_reset ? 1u : 0u;
        fnote.jitter_x = declared.x; fnote.jitter_y = declared.y;
        na::observe::GetLiveSelection(&fnote.selection_depth, &fnote.selection_color);
        fnote.selection_version = na::observe::LiveSelectionVersion();
        fnote.camera_source = d.camera_source; fnote.camera_age = d.camera_age;
        for (int i = 0; i < 3; ++i) fnote.eye[i] = d.eye[i];
        strncpy_s(fnote.why, dlss ? "" : g.stats.small_note, _TRUNCATE);
        na::capture::j2::NoteFrame(fnote);
        // Automatic captures (test packages, [j2] capture_auto): the first stretched frame of a
        // burst, a history reset, a fast camera turn, and otherwise periodically (cooldown).
        const bool was_stretching = g_small_stretch_streak.load(std::memory_order_relaxed) != 0;
        if (!dlss && !was_stretching) na::capture::j2::Trigger("stretch", 24);
        else if (fnote.reset && g.small_last != 0) na::capture::j2::Trigger("reset", 24);
        else if (dlss && g.def_prev_forward_ok) {
            double dot = 0;
            for (int i = 0; i < 3; ++i) dot += d.forward[i] * g.def_prev_forward[i];
            if (std::acos((std::max)(-1.0, (std::min)(1.0, dot))) > 0.02) na::capture::j2::Trigger("camera_turn", 24);
            else na::capture::j2::Trigger("periodic", 24);
        }
        g.def_prev_forward = d.forward; g.def_prev_forward_ok = dlss;
    }
    if (!replay) {
        const uint64_t now = GetTickCount64();
        if (!dlss) g_small_gap.Missed(can_dlss ? na::switch_gap::Missing::Upscaler : na::switch_gap::Missing::Scene, now);
        else {
            const bool say = g_small_gap.WorthSaying(now, rw, rh);
            const auto was = g_small_gap.Take(rw, rh);
            if (say) na::eventlog::Emit("size_gap", "api=dx12 %ux%u -> %ux%u: shown enlarged for %llu ms, %u pictures waited for the scene, %u for the upscaler",
                                        rw, rh, ow, oh, static_cast<unsigned long long>(now - was.since_ms), was.scene, was.upscaler);
        }
    }
    if (dlss) { ++g.stats.small_dlss; if (g.stats.small_note[0] && std::strstr(g.stats.small_note, "stretched")) g.stats.small_note[0] = 0; }
    else ++g.stats.small_stretched;
    g_small_stretch_streak.store(dlss ? 0u : g_small_stretch_streak.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    return true;
}
} // namespace

namespace dlaa12 {
bool hud_init()
{
    if (g_small.hud_ok) return true;
    if (!g_small.hud_door.Try(GetTickCount64())) return false;
    ID3D12Device* dev = g_small.device.Get();
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    r[0].NumDescriptors = 3;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    r[1].NumDescriptors = 4;
    r[1].OffsetInDescriptorsFromTableStart = 3;
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[0].DescriptorTable.NumDescriptorRanges = 2;
    p[0].DescriptorTable.pDescriptorRanges = r;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = 8;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_small.hud_root))))
        return false;
    const char* entries[9] = {"classify", "dilate", "composite", "clear", "layer", "witness", "wclear", "unblend", "uclear"};
    for (int i = 0; i < 9; ++i) {
        ComPtr<ID3DBlob> code, cerr;
        if (FAILED(::na::shader_cache::Compile(kHudHlsl, sizeof(kHudHlsl) - 1, "j2_small_hud.hlsl", nullptr, nullptr, entries[i], "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &cerr)))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_small.hud_root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_small.hud_pso[i])))) return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 63, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_small.hud_heap)))) return false;
    D3D12_HEAP_PROPERTIES bhp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&bhp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                            IID_PPV_ARGS(&g_small.hud_stats))))
        return false;
    g_small.hud_ok = true;
    g_small.hud_door.Open();
    return true;
}

// One HUD pass: SRVs t0..t2 and UAVs u0..u2 (nullptr = a null view), 8 constants.
void hud_pass(ID3D12GraphicsCommandList* l, int pass, uint32_t slot, ID3D12Resource* const srv[3], const DXGI_FORMAT sf[3],
              ID3D12Resource* const uav[3], const DXGI_FORMAT uf[3], const uint32_t k[8], uint32_t gx, uint32_t gy)
{
    const na::diag::crumbs::Scope crumb(l, "NeuralAlias HUD pass");
    ID3D12Device* dev = g_small.device.Get();
    const UINT base = (slot * 9 + static_cast<UINT>(pass)) * 7;
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_small.hud_heap->GetCPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(base) * g_small.inc;
    for (int i = 0; i < 3; ++i, c.ptr += g_small.inc) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = srv[i] ? sf[i] : DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srv[i], &sv, c);
    }
    for (int i = 0; i < 3; ++i, c.ptr += g_small.inc) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = uav[i] ? uf[i] : (i == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT);
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(uav[i], nullptr, &uv, c);
    }
    {   // u3: the counts buffer (raw)
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = 64; // 256 bytes: HUD counts at 0, jitter witness at 32
        uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        dev->CreateUnorderedAccessView(g_small.hud_stats.Get(), nullptr, &uv, c);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_small.hud_heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += static_cast<UINT64>(base) * g_small.inc;
    ID3D12DescriptorHeap* heaps[] = {g_small.hud_heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_small.hud_root.Get());
    l->SetPipelineState(g_small.hud_pso[pass].Get());
    l->SetComputeRootDescriptorTable(0, gh);
    l->SetComputeRoot32BitConstants(1, 8, k, 0);
    l->Dispatch(gx, gy, 1);
}

bool small_idle()
{
    const uint64_t done = g_small.fence ? g_small.fence->GetCompletedValue() : UINT64_MAX; // UINT64_MAX: also a lost device
    return done == UINT64_MAX || done + 1 >= g_small.next;
}
bool small_init(ID3D12CommandQueue* q)
{
    if (g_small.ok) {
        if (g_small.queue.Get() == q) return true;
        // The game presents from another queue now (or another device): taken as soon as the old work is done.
        ComPtr<ID3D12Device> now;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&now))) || !small_idle()) return false;
        if (now.Get() == g_small.device.Get() && q->GetDesc().Type == g_small.queue->GetDesc().Type) { g_small.queue = q; return true; }
        g_small = SmallRing{};
    }
    if (!g_small.init_door.Try(GetTickCount64())) return false;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&g_small.device)))) return false;
    ID3D12Device* dev = g_small.device.Get();
    g_small.queue = q;
    const D3D12_COMMAND_LIST_TYPE type = q->GetDesc().Type;
    for (auto& a : g_small.alloc)
        if (FAILED(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(dev->CreateCommandList(0, type, g_small.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g_small.list)))) return false;
    g_small.list->Close();
    g_small.list->SetName(L"NeuralAlias render-small upscale");
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_small.fence)))) return false;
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
        FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_small.root))))
        return false;
    if (FAILED(::na::shader_cache::Compile(kStretchHlsl, sizeof(kStretchHlsl) - 1, "j2_small_stretch.hlsl", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_small.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_small.pso)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kRing * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_small.heap)))) return false;
    g_small.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_small.ok = true;
    g_small.init_door.Open();
    return true;
}
} // namespace dlaa12

void SetRenderSmall(bool on)
{
    g_render_small.store(on);
    na::observe::SetDepthClearListener(&on_depth_clear); // at DLAA too: a game that records ahead (State::before)
}

bool RenderSmall() { return g_render_small.load(); }

uint32_t SmallWindowLevel()
{
    return g_render_small.load(std::memory_order_relaxed) && na::present::Scaling() ? SmallLevelFor(na::present::RenderScale()) : 0u;
}

uint32_t ModelShown()
{
    const na::settings::Settings& st = na::settings::Get();
    const uint32_t fold = st.j2_fold_mode.load();
    const uint32_t level = st.small_window.load() || st.level_window_test.load() ? st.level_window_asked.load() : fold;
    return PresetFor(st.j2_preset.load(), WorldQuality(level), fold && !SmallWindowLevel() ? PresetRoute::Fold : PresetRoute::SmallWindow);
}

bool LodSelectable()
{
    const na::settings::Settings& st = na::settings::Get();
    if (RenderSmall()) return st.small_window.load() != 0;
    return !na::settings::AddedUpscalingAllowed() || st.j2_scale_mode.load() == 0;
}

void SetHudMaskEnabled(bool on) { g_hud_mask_on.store(on); }
bool HudMaskEnabled() { return g_hud_mask_on.load(); }

bool CameraBinding(uint64_t resource, uint64_t offset, uint32_t param, bool table)
{
    int64_t co = -1;
    na::camera::VpGeometry main{};
    {
        std::lock_guard<std::mutex> lock(g_cam_pub_m);
        if (g_cam_pub_param < 0 || param != static_cast<uint32_t>(g_cam_pub_param) || table != g_cam_pub_table || !g_cam_pub_geo_valid) return false;
        bool known = false;
        for (size_t i = 0; i < g_cam_pub_n && !known; ++i) known = g_cam_pub[i] == resource;
        if (!known) return false;
        co = g_cam_pub_offset;
        main = g_cam_pub_geo;
    }
    // The same buffer and slot also carry other constants (Anno: the UI's own blocks in the same
    // ring buffer, 0ff948f lost most UI text). Only a block that holds the main camera itself, at
    // the camera's offset, makes the draw a world draw.
    if (co < 0) return false;
    std::vector<uint8_t> bytes(64);
    if (na::observe::ReadBuffer(resource, offset + static_cast<uint64_t>(co), bytes.data(), 64) != 64) return false;
    for (auto layout : {na::camera::Layout::RowMajor, na::camera::Layout::ColumnMajor}) {
        const auto m = na::camera::LoadMatrix(bytes, 0, layout);
        na::camera::Candidate c{};
        na::camera::VpGeometry v{};
        if (!na::camera::ViewProjection(m, c) || !na::camera::DecomposeViewProjection(m, v)) continue;
        double dot = 0, d2 = 0, len2 = 0;
        for (int j = 0; j < 3; ++j) {
            dot += v.forward[j] * main.forward[j];
            d2 += (v.position[j] - main.position[j]) * (v.position[j] - main.position[j]);
            len2 += main.position[j] * main.position[j];
        }
        if (dot > 0.98 && std::abs(v.sy - main.sy) <= 0.05 * std::abs(main.sy) && d2 <= 0.01 * len2 + 100.0) return true;
    }
    return false;
}

bool PresentUpscale(ID3D12CommandQueue* queue,ID3D12Resource* frame,uint32_t rw,uint32_t rh,
                    ID3D12Resource* out,uint32_t ow,uint32_t oh,bool hdr,void*)
{return present_upscale(queue,frame,rw,rh,out,ow,oh,hdr,nullptr,nullptr);}

bool PreHudUpscale(ID3D12CommandQueue* queue,ID3D12Resource* frame,uint32_t rw,uint32_t rh,
                   ID3D12Resource* out,uint32_t ow,uint32_t oh,const native_hud::Layer& layer,ID3D12CommandList* replay)
{return present_upscale(queue,frame,rw,rh,out,ow,oh,is_float_color(frame->GetDesc().Format),&layer,replay);}

} // namespace na::j2
