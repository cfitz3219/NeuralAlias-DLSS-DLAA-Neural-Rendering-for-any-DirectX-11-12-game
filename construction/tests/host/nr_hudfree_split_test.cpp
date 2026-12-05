// Neural Rendering on the HUD-free picture (na::present::NeuralRendering): real D3D12 resources and the real
// paste pass, fake NR model (same approach as nr_queue_test). The fake evaluate writes a known colour B into
// the NR output, so every pixel NR touched is recognisable. CPU waits/readbacks are test-only.
//   (a) the HUD rectangle of the shown frame is the game's HUD colour H, exactly
//   (b) pixels more than 2 px from the rectangle are NR's output (B), not the scene colour A
//   (c) no HUD-free picture: NR runs on the whole frame and NrScope says "whole picture"
//   (d) Frame Generation on (fg_enabled=1, live): (a) still holds
#include "test_support.hpp"
#include "fake_ngx_params.hpp"
#include "core/live_frame_gen.hpp"
#include "host_dx12/nr/nr_pass.hpp"
#include "host_dx12/overlay/presenter.hpp"
#include "host_dx12/settings.hpp"
#include <d3d12sdklayers.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {
// Helpers return nothing: a failed set-up step ends the test here.
#define MUST(x) do { if (!(x)) { std::printf("FATAL: %s (line %d)\n", #x, __LINE__); std::fflush(stdout); std::exit(1); } } while (0)
constexpr UINT W = 64, H = 48;
constexpr UINT RX0 = 16, RY0 = 12, RX1 = 32, RY1 = 24; // HUD rectangle [x0,x1) x [y0,y1)
constexpr uint32_t rgba(uint32_t r, uint32_t g, uint32_t b) { return r | (g << 8) | (b << 16) | 0xFF000000u; }
constexpr uint32_t kScene = rgba(40, 80, 120);  // A
constexpr uint32_t kHud = rgba(250, 240, 10);   // H: differs from A by far more than 4/255
constexpr uint32_t kNr = rgba(200, 30, 60);     // B: what the fake NR model outputs

test::Device d;
test::FakeParams caps;
test::ComPtr<ID3D12Resource> nr_colour; // B everywhere, COPY_SOURCE at rest
test::ComPtr<ID3D12Resource> hudfree;   // A everywhere, RENDER_TARGET at rest
bool provide_hudfree = true;
uint32_t evaluates = 0;
struct Witness { test::ComPtr<ID3D12Resource> buffer; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; };
std::vector<Witness> color_witness;
std::vector<std::unique_ptr<test::List>> lists;
std::vector<test::ComPtr<ID3D12Resource>> uploads;

int32_t __cdecl Alloc(void** out) { *out = new test::FakeParams; return NVSDK_NGX_Result_Success; }
int32_t __cdecl Destroy(void* p) { delete static_cast<test::FakeParams*>(p); return NVSDK_NGX_Result_Success; }
int32_t __cdecl Caps(void** out) { caps.Set("DLSSNR.Available", 1); *out = &caps; return NVSDK_NGX_Result_Success; }
int32_t __cdecl Create(void*, uint32_t feature, void*, void** out) { CHECK(feature == 18); *out = reinterpret_cast<void*>(1); return NVSDK_NGX_Result_Success; }
int32_t __cdecl Release(void*) { return NVSDK_NGX_Result_Success; }
int32_t __cdecl Evaluate(void* list, const void*, const void* params, void*) {
    auto* p = static_cast<const test::FakeParams*>(params);
    const auto& look = na::settings::Get();
    const float expected = look.nr_intensity.load() / 100.f;
    for (const char* key : {"DLSSNR.Intensity", "DLSSNR.LocalStructureStrength",
                            "DLSSNR.LocalToneStrength", "DLSSNR.SkinStructureStrength"}) {
        float value = -1.f;
        CHECK(NVSDK_NGX_SUCCEED(p->Get(key, &value)));
        CHECK(value == expected);
    }
    uint32_t style = 0;
    CHECK(NVSDK_NGX_SUCCEED(p->Get("DLSSNR.Style", &style)));
    CHECK(style == look.nr_style.load());

    auto* l = static_cast<ID3D12GraphicsCommandList*>(list);
    ID3D12Resource *color = nullptr, *out = nullptr;
    p->Get("DLSSNR.Color", &color); p->Get("DLSSNR.Output", &out);
    CHECK(color && out);
    if (!color || !out) return static_cast<int32_t>(NVSDK_NGX_Result_Fail);
    ++evaluates;
    // Witness of what the model was given, then a deterministic, recognisable "model" output.
    Witness w; UINT64 total = 0;
    const auto desc = color->GetDesc();
    d.device->GetCopyableFootprints(&desc, 0, 1, 0, &w.fp, nullptr, nullptr, &total);
    w.buffer = test::CreateBuffer(d.device.Get(), total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_BARRIER b[] = {
        test::Transition(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
        test::Transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST)};
    l->ResourceBarrier(2, b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = color; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = w.buffer.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = w.fp;
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    l->CopyResource(out, nr_colour.Get());
    for (auto& barrier : b) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    l->ResourceBarrier(2, b);
    color_witness.push_back(std::move(w));
    return NVSDK_NGX_Result_Success;
}
void STDMETHODCALLTYPE Forward(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l) { q->ExecuteCommandLists(n, l); }
void Drain(ID3D12CommandQueue* q) { test::SignalAndWait(q, d.fence.Get(), d.fence_value, d.event, d.device.Get(), "NR split"); }

ID3D12Resource* Provider(const char** why, D3D12_RESOURCE_STATES* state) {
    if (!provide_hudfree) { if (why) *why = nullptr; return nullptr; }
    if (state) *state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    return hudfree.Get();
}

// Fills a texture with pixel(x, y); `state` is its state before and after.
template <class Fn>
void Fill(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, D3D12_RESOURCE_STATES state, Fn pixel) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 total = 0;
    const auto desc = texture->GetDesc();
    d.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    auto upload = test::CreateBuffer(d.device.Get(), total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* data = nullptr; MUST(SUCCEEDED(upload->Map(0, nullptr, &data)));
    for (UINT y = 0; y < desc.Height; ++y) for (UINT x = 0; x < desc.Width; ++x) {
        const uint32_t v = pixel(x, y);
        std::memcpy(static_cast<char*>(data) + y * fp.Footprint.RowPitch + x * 4, &v, 4);
    }
    upload->Unmap(0, nullptr);
    if (state != D3D12_RESOURCE_STATE_COPY_DEST) { auto b = test::Transition(texture, state, D3D12_RESOURCE_STATE_COPY_DEST); list->ResourceBarrier(1, &b); }
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = upload.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
    dst.pResource = texture; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (state != D3D12_RESOURCE_STATE_COPY_DEST) { auto b = test::Transition(texture, D3D12_RESOURCE_STATE_COPY_DEST, state); list->ResourceBarrier(1, &b); }
    uploads.push_back(upload);
}
void Submit(test::List& l) {
    MUST(SUCCEEDED(l.list->Close()));
    ID3D12CommandList* s[] = {l.list.Get()};
    d.queue->ExecuteCommandLists(1, s);
    Drain(d.queue.Get());
}
bool InHud(UINT x, UINT y) { return x >= RX0 && x < RX1 && y >= RY0 && y < RY1; }
bool FarFromHud(UINT x, UINT y) { // more than 2 px from the rectangle
    return x + 3 <= RX0 || x >= RX1 + 2 || y + 3 <= RY0 || y >= RY1 + 2;
}
void ResetFrame(ID3D12Resource* frame) {
    test::List l; MUST(l.Create(d.device.Get()));
    Fill(l.list.Get(), frame, D3D12_RESOURCE_STATE_PRESENT, [](UINT x, UINT y) { return InHud(x, y) ? kHud : kScene; });
    Submit(l);
}
// NR inputs for one game frame (depth + motion through the real OnEvaluate path).
void Input(ID3D12Resource* depth, ID3D12Resource* motion) {
    auto list = std::make_unique<test::List>(); MUST(list->Create(d.device.Get()));
    na::nr::EvalInputs in{}; in.depth = depth; in.motion = motion;
    in.render_w = W; in.render_h = H; in.out_w = W; in.out_h = H; in.mv_scale_x = in.mv_scale_y = 1.f;
    na::nr::OnEvaluate(list->list.Get(), in);
    MUST(SUCCEEDED(list->list->Close()));
    ID3D12CommandList* submitted[] = {list->list.Get()};
    na::nr::Execute(d.queue.Get(), 1, submitted, Forward);
    lists.push_back(std::move(list));
    Drain(d.queue.Get());
}
std::vector<uint32_t> ReadBack(ID3D12Resource* frame, D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PRESENT) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 total = 0;
    const auto desc = frame->GetDesc();
    d.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    auto rb = test::CreateBuffer(d.device.Get(), total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    test::List l; MUST(l.Create(d.device.Get()));
    auto b = test::Transition(frame, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = frame; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    l.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter); l.list->ResourceBarrier(1, &b);
    Submit(l);
    std::vector<uint32_t> px(W * H);
    void* data = nullptr; MUST(SUCCEEDED(rb->Map(0, nullptr, &data)));
    for (UINT y = 0; y < H; ++y) std::memcpy(&px[y * W], static_cast<char*>(data) + y * fp.Footprint.RowPitch, W * 4);
    rb->Unmap(0, nullptr);
    return px;
}
uint32_t CountInWitness(const Witness& w, uint32_t colour) {
    void* data = nullptr; if (FAILED(w.buffer->Map(0, nullptr, &data))) return ~0u;
    uint32_t n = 0;
    for (UINT y = 0; y < w.fp.Footprint.Height; ++y) for (UINT x = 0; x < w.fp.Footprint.Width; ++x) {
        uint32_t v; std::memcpy(&v, static_cast<char*>(data) + y * w.fp.Footprint.RowPitch + x * 4, 4);
        n += v == colour;
    }
    w.buffer->Unmap(0, nullptr);
    return n;
}
// One game frame: fresh inputs, the frame drawn as A + HUD rectangle H, NeuralRendering, GPU drained.
// Repeats (first call only creates the feature) until an evaluate actually happened. Returns the frame.
std::vector<uint32_t> RunFrame(ID3D12Resource* frame, ID3D12Resource* depth, ID3D12Resource* motion, const char* label) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        Input(depth, motion);
        ResetFrame(frame);
        const uint64_t before = na::nr::Evaluates();
        na::present::NeuralRendering(d.queue.Get(), frame, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        Drain(d.queue.Get());
        if (na::nr::Evaluates() != before) return ReadBack(frame);
    }
    std::printf("%s: Neural Rendering never evaluated (reason: %s)\n", label, na::nr::GetStats().reason);
    CHECK(false);
    return ReadBack(frame);
}
struct Marks { uint32_t hud_bad = 0, hud_total = 0, far_bad = 0, far_total = 0, far_scene = 0; uint32_t first_bad_hud = 0, first_bad_far = 0; };
Marks Score(const std::vector<uint32_t>& px) {
    Marks m;
    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
        const uint32_t v = px[y * W + x];
        if (InHud(x, y)) { ++m.hud_total; if (v != kHud) { if (!m.hud_bad) m.first_bad_hud = v; ++m.hud_bad; } }
        else if (FarFromHud(x, y)) { ++m.far_total; if (v != kNr) { if (!m.far_bad) m.first_bad_far = v; ++m.far_bad; } m.far_scene += v == kScene; }
    }
    return m;
}
void PrintScope(const char* label) {
    char scope[256] = ""; na::present::NrScope(scope, sizeof scope);
    std::printf("%s: nr_scope = \"%s\"\n", label, scope);
}

na::fglive::SplitSearch layer_search;
uint32_t layer_samples = 0;
uint32_t JudgeLayers(uint64_t hits, uint64_t total, uint32_t frames) {
    using namespace na::fglive;
    layer_samples += frames;
    if (layer_search.state == SplitSearch::State::Settled) return kCoverShow;
    const auto step = layer_search.Feed(hits, total, frames);
    return step == SplitSearch::Step::Fail ? kCoverDropped : kCoverHold;
}

// Two layers darken opposite edges before the HUD is drawn. Their feathered boundaries
// cross the HUD threshold on alternating pixels and frames. The legal copy is after both.
uint32_t LayeredPixel(UINT x, UINT y, uint32_t draws, unsigned phase) {
    const bool top = draws >= 1 && y < H / 4;
    const bool bottom = draws >= 2 && y >= 3 * H / 4;
    if (!top && !bottom) return kScene;
    if (y == H / 4 - 1 || y == 3 * H / 4)
        return (x + phase) % 2 ? rgba(37, 77, 117) : rgba(31, 71, 111);
    return rgba(12, 24, 36);
}

void CheckLayeredSplit(ID3D12Resource* frame, ID3D12Resource* depth, ID3D12Resource* motion, bool fg) {
    using na::fglive::SplitSearch;
    layer_search.Start(8);
    layer_search.settle = 1;
    layer_search.sample = 2;
    layer_samples = 0;
    provide_hudfree = true;
    na::present::SetHudCoverJudge(JudgeLayers);
    na::settings::Get().fg_enabled = fg;
    na::present::SetLiveFrameGeneration(fg);
    unsigned held = 0, shown = 0, mismatches = 0;
    bool tried_gap = false;
    for (unsigned phase = 0; phase < 80 && shown < 3; ++phase) {
        const uint32_t skip = layer_search.skip;
        test::List l; MUST(l.Create(d.device.Get()));
        const auto original = [=](UINT x, UINT y) { return InHud(x, y) ? kHud : LayeredPixel(x, y, 2, phase); };
        const auto processed = [=](UINT x, UINT y) {
            return LayeredPixel(x, y, 2, phase) == kScene ? kNr : rgba(82, 20, 51);
        };
        Fill(l.list.Get(), frame, D3D12_RESOURCE_STATE_PRESENT, original);
        Fill(l.list.Get(), hudfree.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
             [=](UINT x, UINT y) { return LayeredPixel(x, y, skip, phase); });
        Fill(l.list.Get(), nr_colour.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, processed);
        Submit(l);
        const bool searching = layer_search.state == SplitSearch::State::Trying;
        const bool gap = !searching && !tried_gap;
        if (!gap) Input(depth, motion);
        tried_gap |= gap;
        const auto before = na::nr::Evaluates();
        na::present::NeuralRendering(d.queue.Get(), frame, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        Drain(d.queue.Get());
        const bool evaluated = na::nr::Evaluates() != before;
        CHECK(!evaluated || (!searching && !gap && skip == 2));
        if (searching) {
            ++held;
            CHECK(na::present::NrHandoffForTests(nullptr) == nullptr);
        }
        if (evaluated) {
            ++shown;
            CHECK(CountInWitness(color_witness.back(), rgba(12, 24, 36)) == 2 * (H / 4 - 1) * W);
            CHECK(CountInWitness(color_witness.back(), kHud) == 0);
        }
        const auto pixels = ReadBack(frame);
        for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
            const bool hud_apron = x + 1 >= RX0 && x <= RX1 && y + 1 >= RY0 && y <= RY1;
            const uint32_t expect = evaluated && !hud_apron ? processed(x, y) : original(x, y);
            mismatches += pixels[y * W + x] != expect;
        }
    }
    std::printf("layered scene FG=%u: samples=%u trials=%u copy after %u layers, native frames=%u processed=%u pixel mismatches=%u\n",
                unsigned(fg), layer_samples, layer_search.trials, layer_search.skip, held, shown, mismatches);
    CHECK(layer_samples && layer_search.state == SplitSearch::State::Settled && layer_search.skip == 2);
    CHECK(held && tried_gap && shown == 3 && mismatches == 0);
    na::present::SetHudCoverJudge(nullptr);
}
} // namespace

int main() {
    test::ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    if (!test::CreateDevice(d)) return test::SkipNoDevice("nr_hudfree_split_test");
    test::ComPtr<ID3D12InfoQueue> info; d.device.As(&info);
    auto depth = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE);
    auto motion = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE);
    auto frame = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_FLAG_NONE);
    hudfree = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    nr_colour = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_FLAG_NONE);
    REQUIRE(depth && motion && frame && hudfree && nr_colour);
    {
        test::List l; REQUIRE(l.Create(d.device.Get()));
        Fill(l.list.Get(), hudfree.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, [](UINT, UINT) { return kScene; });
        Fill(l.list.Get(), nr_colour.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, [](UINT, UINT) { return kNr; });
        Submit(l);
    }
    na::nr::Runtime rt{reinterpret_cast<void*>(Create), reinterpret_cast<void*>(Evaluate), reinterpret_cast<void*>(Release),
        reinterpret_cast<void*>(Alloc), reinterpret_cast<void*>(Destroy), reinterpret_cast<void*>(Caps)};
    auto& st = na::settings::Get();
    st.nr_enabled = 1; st.fg_enabled = 0;
    st.nr_intensity = 37;
    st.nr_style = 2;
    na::nr::SetRuntime(rt);
    REQUIRE(na::settings::EffectsReady());
    na::present::SetHudFreeProvider(Provider);
    na::present::SetLiveFrameGeneration(false);

    // ---- (a) + (b): HUD-free split, Frame Generation off.
    provide_hudfree = true;
    auto px = RunFrame(frame.Get(), depth.Get(), motion.Get(), "split");
    PrintScope("split");
    Marks m = Score(px);
    const uint32_t hud_seen = color_witness.empty() ? ~0u : CountInWitness(color_witness.back(), kHud);
    std::printf("mark input: NR's Color input held %u HUD-coloured pixels (expected 0): %s\n", hud_seen, hud_seen == 0 ? "PASS" : "FAIL");
    CHECK(hud_seen == 0);
    std::printf("mark (a): HUD rectangle %u/%u pixels exactly H: %s\n", m.hud_total - m.hud_bad, m.hud_total,
                m.hud_bad == 0 ? "PASS" : "FAIL");
    if (m.hud_bad) std::printf("  first wrong HUD pixel = 0x%08X (H = 0x%08X)\n", m.first_bad_hud, kHud);
    CHECK(m.hud_bad == 0);
    std::printf("mark (b): %u/%u pixels >2 px from the HUD equal NR's output B (0x%08X); %u still scene colour A: %s\n",
                m.far_total - m.far_bad, m.far_total, kNr, m.far_scene, m.far_bad == 0 ? "PASS" : "FAIL");
    if (m.far_bad) std::printf("  first wrong outer pixel = 0x%08X\n", m.first_bad_far);
    CHECK(m.far_bad == 0);

    // ---- (d): Frame Generation on and live: the interface is still put back exactly.
    st.fg_enabled = 1; na::present::SetLiveFrameGeneration(true);
    px = RunFrame(frame.Get(), depth.Get(), motion.Get(), "fg");
    PrintScope("fg");
    m = Score(px);
    std::printf("mark (d): with Frame Generation on, HUD rectangle %u/%u pixels exactly H; outer %u/%u = B: %s\n",
                m.hud_total - m.hud_bad, m.hud_total, m.far_total - m.far_bad, m.far_total, m.hud_bad == 0 ? "PASS" : "FAIL");
    if (m.hud_bad) std::printf("  first wrong HUD pixel = 0x%08X (H = 0x%08X)\n", m.first_bad_hud, kHud);
    CHECK(m.hud_bad == 0);
    {
        // The picture handed to Frame Generation: NR's processed picture WITHOUT the interface, not the game's own.
        D3D12_RESOURCE_STATES hs = D3D12_RESOURCE_STATE_COMMON;
        ID3D12Resource* handed = na::present::NrHandoffForTests(&hs);
        uint32_t is_b = 0, is_h = 0;
        if (handed) {
            const auto hp = ReadBack(handed, hs);
            for (uint32_t v : hp) { is_b += v == kNr; is_h += v == kHud; }
        }
        const bool own = handed == hudfree.Get();
        const bool ok = handed && !own && is_b == W * H && is_h == 0;
        std::printf("mark (d-handoff): picture held for Frame Generation %s, the game's own HUD-free texture: %s; %u/%u pixels = B, %u = H: %s\n",
                    handed ? "present" : "MISSING", own ? "yes" : "no", is_b, W * H, is_h, ok ? "PASS" : "FAIL");
        CHECK(ok);
    }
    st.fg_enabled = 0; na::present::SetLiveFrameGeneration(false);

    // ---- (c): no HUD-free picture: the whole frame goes through NR and the scope says so.
    provide_hudfree = false;
    px = RunFrame(frame.Get(), depth.Get(), motion.Get(), "whole");
    char scope[256] = ""; na::present::NrScope(scope, sizeof scope);
    std::printf("whole: nr_scope = \"%s\"\n", scope);
    uint32_t not_nr = 0;
    for (uint32_t v : px) not_nr += v != kNr;
    const bool says_whole = std::strstr(scope, "whole picture") != nullptr;
    std::printf("mark (c): NR processed the whole frame (%u/%u pixels = B) and scope says \"whole picture\" (%s): %s\n",
                W * H - not_nr, W * H, says_whole ? "yes" : "no", not_nr == 0 && says_whole ? "PASS" : "FAIL");
    CHECK(not_nr == 0); CHECK(says_whole);

    CheckLayeredSplit(frame.Get(), depth.Get(), motion.Get(), false);
    CheckLayeredSplit(frame.Get(), depth.Get(), motion.Get(), true);
    na::present::SetHudFreeProvider(nullptr);
    Drain(d.queue.Get());
    na::nr::Shutdown();
    lists.clear(); uploads.clear(); color_witness.clear();
    REQUIRE(d.device->GetDeviceRemovedReason() == S_OK);
    uint32_t errors = 0;
    if (info) for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
        SIZE_T size = 0; info->GetMessage(i, nullptr, &size); std::vector<char> bytes(size);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data()); info->GetMessage(i, message, &size);
        if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) { std::printf("D3D12: %s\n", message->pDescription); ++errors; }
    }
    std::printf("D3D12 debug layer errors: %u\n", errors);
    CHECK(errors == 0);
    return test::finish("nr_hudfree_split_test");
}
