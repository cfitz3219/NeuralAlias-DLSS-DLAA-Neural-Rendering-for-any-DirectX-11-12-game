// The glass Home menu (overlay/glass) drawn by its own Direct3D 12 renderer into a texture, with
// no game: RmlUi starts, Poise and the menu document load from the program's resources, the
// entrance plays on a test clock, and the picture is read back and checked.
//   - the strip is where the design puts it and the picture above it is untouched;
//   - clicks reach the real controls (level, sharpness, Frame Generation), Escape closes;
//   - every texture descriptor is given back at Stop; no draw or texture failed.
// Optional argument: a .ppm path for the finished picture (kept by CI for a person to look at).
#include "test_support.hpp"
#include "host_dx12/overlay/glass/glass_menu.hpp"

#include <RmlUi/Core.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr UINT kW = 1920, kH = 1080, kDescriptors = 32, kSlots = 3;

struct Heap {
    test::ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride = 0;
    bool used[kDescriptors] = {};
    int Count() const { return static_cast<int>(std::count(used, used + kDescriptors, true)); }
} g_heap;

bool Alloc(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
{
    for (UINT i = 0; i < kDescriptors; ++i) {
        if (g_heap.used[i]) continue;
        g_heap.used[i] = true;
        cpu->ptr = g_heap.heap->GetCPUDescriptorHandleForHeapStart().ptr + static_cast<SIZE_T>(i) * g_heap.stride;
        gpu->ptr = g_heap.heap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(i) * g_heap.stride;
        return true;
    }
    return false;
}
void Free(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
{
    const SIZE_T i = (cpu.ptr - g_heap.heap->GetCPUDescriptorHandleForHeapStart().ptr) / g_heap.stride;
    if (i < kDescriptors) g_heap.used[i] = false;
}
void Log(const char* text) { std::printf("menu log: %s\n", text); }

struct Calls {
    int level = -1, levels = 0, sharpness = -1, sharpness_calls = 0, commits = 0, fg = 0, enabled = 0, closes = 0, full = 0;
    int color_toggles = 0;
    int loupe[4]{};
    bool level_seen[4] = {};
    bool fg_seen[3] = {};
    int fg_models = 0;
} g_calls;
na::glass::Snapshot g_snapshot;

na::glass::Actions TestActions()
{
    na::glass::Actions a;
    a.set_level = [](int i) { g_calls.level = i; ++g_calls.levels; if (i >= 0 && i < 4) g_calls.level_seen[i] = true; g_snapshot.level = i; };
    a.set_sharpness = [](int v) { g_calls.sharpness = v; ++g_calls.sharpness_calls; g_snapshot.sharpness = v; };
    a.set_color_contrast = [](bool on) { ++g_calls.color_toggles; g_snapshot.color_contrast = on; };
    a.commit = [] { ++g_calls.commits; };
    a.set_frame_generation = [](int n) { ++g_calls.fg; if (n >= 0 && n < 3) g_calls.fg_seen[n] = true; g_snapshot.fg_count = n; };
    a.set_frame_gen_model = [](int m) { ++g_calls.fg_models; g_snapshot.fg_model = m; };
    a.set_enabled = [](bool on) { ++g_calls.enabled; g_snapshot.enabled = on; };
    a.loupe = [](int action) { if (action >= 0 && action < 4) ++g_calls.loupe[action]; };
    a.open_full_menu = [] { ++g_calls.full; };
    a.close = [] { ++g_calls.closes; };
    return a;
}

} // namespace

int main(int argc, char** argv)
{
    const char* image_path = argc > 1 ? argv[1] : nullptr;
    test::Device d;
    if (!test::CreateDevice(d)) return test::SkipNoDevice("glass_menu_test");

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    test::ComPtr<ID3D12CommandQueue> upload_queue;
    REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&upload_queue))));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    REQUIRE(SUCCEEDED(d.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap.heap))));
    g_heap.stride = d.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    test::ComPtr<ID3D12DescriptorHeap> rtv_heap;
    REQUIRE(SUCCEEDED(d.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtv_heap))));
    auto target = test::CreateTexture(d.device.Get(), kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    REQUIRE(target);
    const auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    d.device->CreateRenderTargetView(target.Get(), nullptr, rtv);

    na::glass::MenuHost host{};
    host.device = d.device.Get();
    host.upload_queue = upload_queue.Get();
    host.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    host.slots = kSlots;
    host.alloc_srv = &Alloc;
    host.free_srv = &Free;
    host.log = &Log;
    char why[300]{};
    const bool started = na::glass::Start(host, why, sizeof why);
    if (!started) std::printf("glass menu did not start: %s\n", why);
    REQUIRE(started);
    CHECK(g_heap.Count() >= 1);

    g_snapshot.game = "Glass menu test";
    g_snapshot.status = na::glass::PictureStatus::Quiet;
    g_snapshot.lod_x100 = 158;
    g_snapshot.debug_capture = {{1, "DLAA frames, in and out", "Capture 8", false, true}, {2, "40 frames as shown", "Capture", false, true}, {3, "Debug folder for a report", "Record", false, true}};
    g_snapshot.debug_diagnose = {{4, "Show what DLAA is given", "Off", false, true}, {5, "Smear test, about 20 s", "Start", false, true}, {6, "GPU breadcrumbs for crashes", "On", true, true}, {7, "NVIDIA DLSS indicator", "Off", false, true}};
    g_snapshot.debug_note = "Saved under LocalAppData\\NeuralAlias\\captures.";
    g_snapshot.lod_word = "Applied";
    g_snapshot.levels = {{"DLAA", true}, {"Quality", true}, {"Performance", true}};
    g_snapshot.level = 0;
    g_snapshot.fg_offered = g_snapshot.fg_can = true;
    const na::glass::Actions actions = TestActions();

    test::List list;
    REQUIRE(list.Create(d.device.Get()));
    REQUIRE(SUCCEEDED(list.list->Close()));
    // A "game picture" in bands of 20 lines: sky down to a horizon, ground below, and a row of
    // bright posts behind the strip (something sharp for the frosted glass to blur). Two colour
    // schemes, to see the menu's colours follow the picture.
    int scheme = 0;
    const auto band = [&](UINT y, float* c) {
        const float t = static_cast<float>(y / 20 * 20) / float(kH);
        const float sky_top[2][3] = {{0.20f, 0.32f, 0.55f}, {0.05f, 0.05f, 0.16f}};
        const float sky_low[2][3] = {{0.95f, 0.62f, 0.40f}, {0.42f, 0.20f, 0.62f}};
        const float ground_top[2][3] = {{0.20f, 0.26f, 0.12f}, {0.08f, 0.10f, 0.26f}};
        const float ground_low[2][3] = {{0.06f, 0.10f, 0.05f}, {0.02f, 0.03f, 0.10f}};
        for (int i = 0; i < 3; ++i) {
            if (t < 0.6f) c[i] = sky_top[scheme][i] + (sky_low[scheme][i] - sky_top[scheme][i]) * (t / 0.6f);
            else c[i] = ground_top[scheme][i] + (ground_low[scheme][i] - ground_top[scheme][i]) * ((t - 0.6f) / 0.4f);
        }
        c[3] = 1.0f;
    };
    const float post[2][4] = {{0.98f, 0.85f, 0.45f, 1.0f}, {0.55f, 0.75f, 1.0f, 1.0f}};
    constexpr UINT kPostLeft = 672, kPostRight = 1312, kPostTop = 900; // posts 40 wide, 40 apart
    uint32_t frames = 0;
    bool draw_ok = true;
    const auto frame = [&](const na::glass::MenuInput& input, bool draw) {
        na::glass::AdvanceClockForTests(1.0 / 60.0);
        na::glass::Update(input, g_snapshot, actions, float(kW), float(kH), 1.0f);
        if (!draw) return;
        list.Reset();
        auto barrier = test::Transition(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list.list->ResourceBarrier(1, &barrier);
        for (UINT y = 0; y < kH; y += 20) {
            float colour[4];
            band(y, colour);
            const D3D12_RECT rect{0, static_cast<LONG>(y), static_cast<LONG>(kW), static_cast<LONG>(y + 20)};
            list.list->ClearRenderTargetView(rtv, colour, 1, &rect);
        }
        for (UINT x = kPostLeft; x < kPostRight; x += 80) {
            const D3D12_RECT rect{static_cast<LONG>(x), static_cast<LONG>(kPostTop), static_cast<LONG>(x + 40), static_cast<LONG>(kH)};
            list.list->ClearRenderTargetView(rtv, post[scheme], 1, &rect);
        }
        list.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        ID3D12DescriptorHeap* heaps[] = {g_heap.heap.Get()};
        list.list->SetDescriptorHeaps(1, heaps);
        na::glass::MenuBackdrop picture{};
        picture.source = target.Get(); // as in a DX12 game: the menu is drawn straight onto the game's picture
        picture.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        picture.target_rtv = rtv;
        draw_ok = na::glass::Draw(list.list.Get(), frames % kSlots, kW, kH, true, &picture) && draw_ok;
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list.list->ResourceBarrier(1, &barrier);
        list.list->Close();
        ID3D12CommandList* lists[] = {list.list.Get()};
        d.queue->ExecuteCommandLists(1, lists);
        d.WaitIdle(); // the test waits; the game path never does
        ++frames;
    };

    // The entrance: 1 s slide, staggered controls, the light across the glass. 3 s on the test clock.
    na::glass::MenuInput in{};
    in.frost = true;
    in.just_opened = true;
    frame(in, true);
    in.just_opened = false;
    for (int i = 0; i < 180; ++i) frame(in, true);
    CHECK(draw_ok);
    REQUIRE(d.device->GetDeviceRemovedReason() == S_OK);

    // Use each live element's screen position so the test also checks hit testing and layout.
    auto* document = Rml::GetContext("glass")->GetDocument(0);
    const auto click_element = [&](const char* id) {
        auto* element = document->GetElementById(id);
        if (!element) return false;
        // More's cards have a perspective transform. Query display coordinates after
        // layout so an invisible or covered button cannot satisfy this check.
        auto* ctx = Rml::GetContext("glass");
        const auto inside = [&](int x, int y) {
            for (auto* hit = ctx->GetElementAtPoint({float(x), float(y)}); hit; hit = hit->GetParentNode())
                if (hit == element) return true;
            return false;
        };
        na::glass::MenuInput click{};
        click.have_mouse = true;
        bool found = false;
        for (int y = 8; !found && y < int(kH); y += 12)
            for (int x = 8; !found && x < int(kW); x += 16)
                if (inside(x,y) && inside(x+5,y+4)) {
                    click.mouse_x = float(x+2); click.mouse_y = float(y+2); found = true;
                }
        if (!found) return false;
        frame(click, false); click.buttons[0] = true; frame(click, false);
        click.buttons[0] = false; frame(click, false);
        return true;
    };
    const auto settle = [&] { for (int i = 0; i < 90; ++i) frame(in, i == 89); };
    // Exercise the same density rule as the live overlay. Revealing the comparison controls or
    // changing to the longer close captions must not move the strip or push More out of it.
    const auto original = g_snapshot;
    for (const auto size : {Rml::Vector2i{1280, 720}, Rml::Vector2i{1920, 1080}, Rml::Vector2i{3440, 1440}, Rml::Vector2i{3840, 2160}}) {
        const float width = float(size.x), height = float(size.y);
        const float scale = na::glass::FitScale((std::min)(height, 1440.0f) / 1080.0f, width);
        g_snapshot.nr_offered = true;
        g_snapshot.loupe_available = g_snapshot.loupe_open = g_snapshot.loupe_split = false;
        const auto layout = [&] {
            for (int n = 0; n < 3; ++n) {
                na::glass::AdvanceClockForTests(0.5);
                na::glass::Update(in, g_snapshot, actions, width, height, scale);
            }
        };
        layout();
        auto* bar = document->GetElementById("bar");
        auto* loupe = document->GetElementById("loupe-toggle");
        auto* split = document->GetElementById("split-toggle");
        auto* more = document->GetElementById("more-settings");
        REQUIRE(bar && loupe && split && more);
        const float left = bar->GetAbsoluteLeft(), right = left + bar->GetOffsetWidth();
        CHECK(left > width * 0.1f && std::abs(left + right - width) < 2.0f);
        CHECK(loupe->IsClassSet("away") && split->IsClassSet("away"));
        for (int state = 0; state < 3; ++state) {
            g_snapshot.loupe_available = true;
            g_snapshot.loupe_open = g_snapshot.loupe_ready = state != 0;
            g_snapshot.loupe_split = state == 2;
            g_snapshot.status = state == 2 ? na::glass::PictureStatus::FailedToStart : na::glass::PictureStatus::Upscaled;
            layout();
            CHECK(!loupe->IsClassSet("away") && !split->IsClassSet("away"));
            CHECK(std::abs(bar->GetAbsoluteLeft() - left) < 2.0f);
            CHECK(loupe->GetAbsoluteLeft() + loupe->GetOffsetWidth() <= split->GetAbsoluteLeft());
            CHECK(split->GetAbsoluteLeft() + split->GetOffsetWidth() <= more->GetAbsoluteLeft());
            CHECK(more->GetAbsoluteLeft() + more->GetOffsetWidth() < right);
            for (auto* control : {loupe, split, more}) {
                const Rml::Vector2f center{control->GetAbsoluteLeft() + control->GetOffsetWidth() * 0.5f,
                                          control->GetAbsoluteTop() + control->GetOffsetHeight() * 0.5f};
                auto* hit = Rml::GetContext("glass")->GetElementAtPoint(center);
                while (hit && hit != control) hit = hit->GetParentNode();
                CHECK(hit == control);
            }
        }
    }
    g_snapshot = original;
    settle();

    // Selection alone is not proof that the upscaled picture reached the screen. Read the
    // actual text colours at both ends of the pulse and after delivery, failure and power-off.
    auto* selector = document->GetElementById("seg");
    auto* status_caption = document->GetElementById("word");
    REQUIRE(selector && status_caption);
    Rml::ElementList options;
    selector->GetElementsByClassName(options, "opt");
    options.erase(std::remove_if(options.begin(), options.end(), [](Rml::Element* e) { return e->GetOffsetWidth() == 0; }), options.end());
    REQUIRE(options.size() == 3);
    const auto advance_status = [&](double seconds) {
        const int ticks = (std::max)(1, int(std::lround(seconds * 60)));
        for (int tick = 0; tick < ticks; ++tick) {
            na::glass::AdvanceClockForTests(seconds / ticks);
            na::glass::Update(in, g_snapshot, actions, float(kW), float(kH), 1.0f);
        }
    };
    const auto ink = [](Rml::Element* e) { return e->GetComputedValues().color(); };
    for (int index : {1, 2}) {
        g_snapshot.enabled = true;
        g_snapshot.level = index;
        g_snapshot.status = na::glass::PictureStatus::Quiet;
        advance_status(0.01); advance_status(0.5);
        CHECK(!selector->IsClassSet("engaged") && !selector->IsClassSet("preparing"));
        const auto resting = ink(options[index]);
        g_snapshot.status = na::glass::PictureStatus::Preparing;
        advance_status(0.01); advance_status(0.01);
        const auto dim = ink(options[index]);
        const auto other = ink(options[3 - index]);
        advance_status(1.49);
        const auto peak = ink(options[index]);
        advance_status(0.75);
        const auto falling = ink(options[index]);
        advance_status(0.75);
        std::printf("mode %s: preparing brightness %u -> %u -> %u; adjacent label %u -> %u\n",
                    options[index]->GetInnerRML().c_str(), unsigned(dim.red), unsigned(peak.red),
                    unsigned(ink(options[index]).red), unsigned(other.red), unsigned(ink(options[3 - index]).red));
        CHECK(peak.red > dim.red + 35 && ink(options[index]).red + 35 < peak.red);
        CHECK(falling.red > dim.red + 15 && falling.red + 15 < peak.red);
        advance_status(1.5);
        CHECK(std::abs(int(ink(options[index]).red) - int(peak.red)) <= 2);
        CHECK(ink(options[3 - index]) == other && selector->IsClassSet("preparing"));
        CHECK(status_caption->GetInnerRML().empty());
        g_snapshot.status = index == 1 ? na::glass::PictureStatus::Upscaled : na::glass::PictureStatus::UpscaledShaders;
        advance_status(0.01); advance_status(0.5);
        const auto lit = ink(options[index]);
        advance_status(1.5);
        CHECK(selector->IsClassSet("engaged") && !selector->IsClassSet("preparing"));
        std::printf("engaged brightness %u -> %u, at rest %u\n", unsigned(lit.red), unsigned(ink(options[index]).red), unsigned(resting.red));
        CHECK(lit.red > resting.red + 35 && ink(options[index]) == lit && ink(options[3 - index]) == other);
        CHECK(status_caption->GetInnerRML().empty());
        g_snapshot.enabled = false; advance_status(0.01); advance_status(0.5);
        CHECK(!selector->IsClassSet("engaged") && ink(options[index]).red < lit.red);
        g_snapshot.enabled = true; g_snapshot.status = na::glass::PictureStatus::FailedToStart;
        advance_status(0.01); advance_status(0.5);
        CHECK(!selector->IsClassSet("engaged") && status_caption->GetInnerRML() == "Failed to start");
    }
    g_snapshot.level = -1;
    g_snapshot.status = na::glass::PictureStatus::Preparing;
    advance_status(0.01);
    CHECK(status_caption->GetInnerRML() == "Preparing");
    g_snapshot = original;
    settle();

    CHECK(g_snapshot.sharpness == 49 && g_snapshot.color_contrast);
    REQUIRE(click_element("more-settings")); settle();
    REQUIRE(click_element("color-contrast")); settle();
    CHECK(!g_snapshot.color_contrast && g_calls.color_toggles == 1 && g_calls.sharpness_calls == 0);
    REQUIRE(click_element("color-contrast")); settle();
    CHECK(g_snapshot.color_contrast && g_calls.color_toggles == 2 && g_snapshot.sharpness == 49);
    REQUIRE(click_element("more-settings")); settle();

    // Read the picture back.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 bytes = 0;
    const auto td = target->GetDesc();
    d.device->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
    auto readback = test::CreateBuffer(d.device.Get(), bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    REQUIRE(readback);
    const auto read = [&]() -> const uint8_t* {
        list.Reset();
        auto barrier = test::Transition(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list.list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        list.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list.list->ResourceBarrier(1, &barrier);
        list.list->Close();
        ID3D12CommandList* lists[] = {list.list.Get()};
        d.queue->ExecuteCommandLists(1, lists);
        d.WaitIdle();
        uint8_t* pixels = nullptr;
        if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&pixels)))) return nullptr;
        return pixels + fp.Offset;
    };
    const uint8_t* pixels = read();
    REQUIRE(pixels);
    const auto at = [&](UINT x, UINT y) { return pixels + static_cast<size_t>(y) * fp.Footprint.RowPitch + static_cast<size_t>(x) * 4; };
    const auto sum = [&](UINT x, UINT y) { const uint8_t* p = at(x, y); return int(p[0]) + int(p[1]) + int(p[2]); };
    const auto game_at = [&](UINT y) {
        float c[4];
        band(y, c);
        return int(c[0] * 255 + 0.5f) + int(c[1] * 255 + 0.5f) + int(c[2] * 255 + 0.5f);
    };

    // The compact glass panel sits at the bottom, centered around the offered controls.
    const UINT strip_y = kH - 130;
    std::printf("picture: top=%d (game %d) strip_left=%d strip_right=%d outside_left=%d (game %d)\n", sum(kW / 2, 200), game_at(200),
                sum(kW * 65 / 1000, strip_y), sum(kW * 92 / 100, strip_y), sum(kW * 2 / 100, strip_y - 60), game_at(strip_y - 60));
    CHECK(std::abs(sum(kW / 2, 200) - game_at(200)) <= 4);                        // the game's picture above the strip is untouched
    CHECK(std::abs(sum(kW * 2 / 100, strip_y - 60) - game_at(strip_y - 60)) <= 4); // and beside it
    // Frosted glass: the posts behind the strip show through as a soft glow, not as posts. Read just
    // above the strip's lower edge (no controls there) and, for comparison, just below the strip.
    const na::glass::MenuStats frosted = na::glass::Stats();
    std::printf("frost: drawn=%d picture=%ux%u why=\"%s\" colours_follow_game=%d game_hue=%.0f\n", frosted.frost ? 1 : 0, frosted.frost_w, frosted.frost_h,
                frosted.frost_why, frosted.tint ? 1 : 0, frosted.game_hue);
    CHECK(frosted.frost);
    CHECK(frosted.tint);
    const UINT glass_y = kH - 56, below_y = kH - 12;
    int inside_min = 9999, inside_max = 0, below_min = 9999, below_max = 0;
    for (UINT x = kPostLeft + 80; x < kPostRight - 80; ++x) {
        inside_min = (std::min)(inside_min, sum(x, glass_y)); inside_max = (std::max)(inside_max, sum(x, glass_y));
        below_min = (std::min)(below_min, sum(x, below_y)); below_max = (std::max)(below_max, sum(x, below_y));
    }
    std::printf("frost: across the posts, on the glass %d..%d, below the strip %d..%d; glass beside the posts %d\n", inside_min, inside_max, below_min,
                below_max, sum(kW * 12 / 100, glass_y));
    CHECK(below_max - below_min > 150);                        // the posts are sharp where there is no glass
    CHECK(inside_max - inside_min < (below_max - below_min) / 5); // and blurred to a glow behind it
    CHECK(inside_min > sum(kW * 12 / 100, glass_y) + 12);      // the glow comes through the glass
    uint64_t bright = 0, distinct_rows = 0; // text and controls: light pixels on the dark glass
    for (UINT y = kH - 220; y < kH - 40; ++y) {
        uint64_t row = 0;
        for (UINT x = kW * 7 / 100; x < kW * 93 / 100; ++x)
            if (sum(x, y) > 450) ++row;
        bright += row;
        if (row) ++distinct_rows;
    }
    std::printf("picture: light pixels on the strip=%llu rows=%llu\n", static_cast<unsigned long long>(bright), static_cast<unsigned long long>(distinct_rows));
    CHECK(bright > 3000);       // the labels, slider thumb and switch are drawn
    CHECK(distinct_rows > 30);

    const auto save = [&](const char* path) {
        FILE* output = nullptr;
        if (fopen_s(&output, path, "wb") != 0 || !output) {
            std::printf("picture NOT saved: %s\n", path);
            return;
        }
        std::fprintf(output, "P6\n%u %u\n255\n", kW, kH);
        std::vector<unsigned char> row(kW * 3);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) std::memcpy(&row[x * 3], at(x, y), 3);
            std::fwrite(row.data(), 1, row.size(), output);
        }
        std::fclose(output);
        std::printf("picture saved: %s\n", path);
    };
    if (image_path) save(image_path);
    readback->Unmap(0, nullptr);

    // Another game: a night scene in blues and violets. The menu's colours follow it within a few seconds.
    {
        const float hue_before = na::glass::Stats().game_hue;
        scheme = 1;
        for (int i = 0; i < 240; ++i) frame(in, true);
        const na::glass::MenuStats night = na::glass::Stats();
        std::printf("colours: leading hue of the first picture %.0f, of the second %.0f\n", hue_before, night.game_hue);
        CHECK(night.tint);
        float apart = std::fabs(night.game_hue - hue_before);
        if (apart > 180.0f) apart = 360.0f - apart;
        CHECK(apart > 90.0f);
        pixels = read();
        REQUIRE(pixels);
        if (image_path) {
            std::string second(image_path);
            const size_t dot = second.rfind('.');
            second.insert(dot == std::string::npos ? second.size() : dot, "-night");
            save(second.c_str());
        }
        readback->Unmap(0, nullptr);
        scheme = 0;
    }

    const na::glass::MenuStats stats = na::glass::Stats();
    std::printf("cost: frames=%llu layout_ms{avg=%.3f max=%.3f} record_ms{avg=%.3f max=%.3f} draws=%u triangles=%u frame_bytes=%u textures=%u uploads=%llu failures=%llu\n",
                static_cast<unsigned long long>(stats.frames), stats.update_ms_avg, stats.update_ms_max, stats.record_ms_avg, stats.record_ms_max,
                stats.draws, stats.triangles, stats.upload_bytes, stats.textures, static_cast<unsigned long long>(stats.texture_uploads),
                static_cast<unsigned long long>(stats.failures));
    CHECK(stats.frames == frames);
    CHECK(stats.draws > 20 && stats.triangles > 200);
    CHECK(stats.failures == 0);
    CHECK(na::glass::Settled()); // the entrance has finished: nothing keeps moving on its own

    // Clicks: press and release along the row of controls. Each control answers through Actions.
    for (UINT y = kH - 150; y <= kH - 90; y += 12) {
        for (UINT x = kW * 8 / 100; x < kW * 92 / 100; x += 12) {
            na::glass::MenuInput click{};
            click.have_mouse = true;
            click.mouse_x = float(x);
            click.mouse_y = float(y);
            frame(click, false);
            click.buttons[0] = true;
            frame(click, false);
            click.buttons[0] = false;
            frame(click, false);
        }
    }
    std::printf("clicks: level calls=%d (Quality %d, Performance %d) sharpness calls=%d last=%d commits=%d frame generation=%d\n",
                g_calls.levels, g_calls.level_seen[1], g_calls.level_seen[2], g_calls.sharpness_calls, g_calls.sharpness, g_calls.commits, g_calls.fg);
    CHECK(g_calls.level_seen[1] && g_calls.level_seen[2]); // Quality and Performance were reached
    CHECK(!g_calls.level_seen[3]);                         // two levels only: there is no fourth button (Balanced is gone)
    CHECK(g_calls.sharpness_calls > 0 && g_calls.sharpness >= 0 && g_calls.sharpness <= 100);
    CHECK(g_calls.commits > 0);                            // a finished drag is saved
    CHECK(g_calls.fg > 0);
    CHECK(g_calls.fg_seen[1] && g_calls.fg_seen[2]);       // x2 and x3 were both reached on the strip
    CHECK(g_calls.closes == 0);

    // Escape: first closes More if the clicks left it open, then closes the menu.
    na::glass::MenuInput escape{};
    escape.escape = true;
    frame(escape, true);
    frame(escape, true);
    CHECK(g_calls.closes >= 1);
    // Controller: the right shoulder steps to the next control and A presses it. The slider does not
    // answer to A, so a few steps are tried; any other control answers through Actions.
    const auto total = [] { return g_calls.levels + g_calls.fg + g_calls.enabled + g_calls.full + g_calls.closes; };
    const int before = total();
    na::glass::MenuInput pad{};
    for (int i = 0; i < 6 && total() == before; ++i) {
        pad.pad = na::glass::kPadNext; frame(pad, true);
        pad.pad = 0; frame(pad, true);
        pad.pad = na::glass::kPadAccept; frame(pad, true);
        pad.pad = 0; frame(pad, true);
    }
    std::printf("controller: actions before=%d after=%d\n", before, total());
    CHECK(total() > before);
    CHECK(na::glass::Stats().failures == 0);
    REQUIRE(d.device->GetDeviceRemovedReason() == S_OK);

    // Drive the real dock at display coordinates with a frozen pair; its controls must keep taking clicks.
    g_snapshot.loupe_available = true;
    g_snapshot.loupe_open = true;
    g_snapshot.loupe_ready = true;
    g_snapshot.loupe_note = "Click a detail. Scroll to zoom.";
    in.just_opened = true;
    frame(in, false);
    in.just_opened = false;
    for (int n = 0; n < 120; ++n) frame(in, false);
    for (int y = 800; y < 1010 && (!g_calls.loupe[0] || !g_calls.loupe[1] || !g_calls.loupe[2] || !g_calls.loupe[3]); y += 8) {
        for (int x = 200; x < 1860; x += 14) {
            na::glass::MenuInput click{};
            click.have_mouse = true;
            click.mouse_x = float(x);
            click.mouse_y = float(y);
            frame(click, false);
            if (!na::glass::PointerOverDock()) continue;
            click.buttons[0] = true;
            frame(click, false);
            click.buttons[0] = false;
            frame(click, false);
        }
    }
    std::printf("loupe controls: loupe=%d snapshot=%d new_pair=%d split_screen=%d\n", g_calls.loupe[0], g_calls.loupe[1], g_calls.loupe[2], g_calls.loupe[3]);
    CHECK(g_calls.loupe[0] && g_calls.loupe[1] && g_calls.loupe[2] && g_calls.loupe[3]); // Loupe, Snapshot, New pair, Split screen
    // The sweep above presses whatever lies on the strip, More included, so the cards may be left standing
    // open over the scene. Opening the menu afresh closes them; only then is a point up in the scene off the dock.
    in.just_opened = true;
    frame(in, false);
    in.just_opened = false;
    for (int n = 0; n < 120; ++n) frame(in, false);
    na::glass::MenuInput scene{};
    scene.have_mouse = true;
    scene.mouse_x = 400; scene.mouse_y = 200;
    frame(scene, false);
    CHECK(!na::glass::PointerOverDock());
    g_snapshot.loupe_open = g_snapshot.loupe_ready = false;
    g_snapshot.loupe_note.clear();

    // A new screen format (HDR toggle): the menu follows it and still draws.
    CHECK(na::glass::Reconfigure(DXGI_FORMAT_R8G8B8A8_UNORM, kSlots + 1));
    frame(na::glass::MenuInput{}, true);
    CHECK(draw_ok);

    // HDR screens. The same menu on an scRGB picture (linear, 1.0 = 80 nits) and on an HDR10 picture
    // (PQ): its white must sit at the HDR brightness reference, not at the 80 nits (scRGB) or the
    // 10,000 nits (PQ) the unconverted numbers would mean, and the game's picture beside the strip
    // must stay as it was. The game here is a flat dark grey, so the brightest thing on the strip is the menu.
    {
        const auto half = [](uint16_t h) {
            const uint32_t e = (h >> 10) & 31u, m = h & 1023u;
            const float v = e == 0 ? float(m) / 1024.0f / 16384.0f : (1.0f + float(m) / 1024.0f) * std::pow(2.0f, float(int(e) - 15));
            return (h & 0x8000u) ? -v : v;
        };
        D3D12_DESCRIPTOR_HEAP_DESC hrd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        test::ComPtr<ID3D12DescriptorHeap> hdr_rtv_heap;
        REQUIRE(SUCCEEDED(d.device->CreateDescriptorHeap(&hrd, IID_PPV_ARGS(&hdr_rtv_heap))));
        const auto hdr_rtv = hdr_rtv_heap->GetCPUDescriptorHandleForHeapStart();
        // Returns the brightest green on the strip and the green of the game's picture above it.
        const auto run = [&](DXGI_FORMAT format, uint32_t screen, float white, float game, float& strip_max, float& above) {
            auto hdr_target = test::CreateTexture(d.device.Get(), kW, kH, format, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            if (!hdr_target || !na::glass::Reconfigure(format, kSlots)) return false;
            d.device->CreateRenderTargetView(hdr_target.Get(), nullptr, hdr_rtv);
            na::glass::SetScreen(screen, white);
            bool ok = true;
            for (int i = 0; i < 4; ++i) {
                na::glass::AdvanceClockForTests(1.0 / 60.0);
                na::glass::MenuInput in_hdr{};
                in_hdr.frost = true;
                na::glass::Update(in_hdr, g_snapshot, actions, float(kW), float(kH), 1.0f);
                list.Reset();
                auto barrier = test::Transition(hdr_target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
                list.list->ResourceBarrier(1, &barrier);
                const float colour[4] = {game, game, game, 1.0f};
                list.list->ClearRenderTargetView(hdr_rtv, colour, 0, nullptr);
                list.list->OMSetRenderTargets(1, &hdr_rtv, FALSE, nullptr);
                ID3D12DescriptorHeap* heaps[] = {g_heap.heap.Get()};
                list.list->SetDescriptorHeaps(1, heaps);
                na::glass::MenuBackdrop picture{};
                picture.source = hdr_target.Get();
                picture.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
                picture.target_rtv = hdr_rtv;
                ok = na::glass::Draw(list.list.Get(), frames % kSlots, kW, kH, true, &picture) && ok;
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
                list.list->ResourceBarrier(1, &barrier);
                list.list->Close();
                ID3D12CommandList* lists[] = {list.list.Get()};
                d.queue->ExecuteCommandLists(1, lists);
                d.WaitIdle();
                ++frames;
            }
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT hfp{};
            UINT64 hbytes = 0;
            const auto htd = hdr_target->GetDesc();
            d.device->GetCopyableFootprints(&htd, 0, 1, 0, &hfp, nullptr, nullptr, &hbytes);
            auto hdr_readback = test::CreateBuffer(d.device.Get(), hbytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            if (!hdr_readback) return false;
            list.Reset();
            auto barrier = test::Transition(hdr_target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list.list->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = hdr_target.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.pResource = hdr_readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = hfp;
            list.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            list.list->ResourceBarrier(1, &barrier);
            list.list->Close();
            ID3D12CommandList* lists[] = {list.list.Get()};
            d.queue->ExecuteCommandLists(1, lists);
            d.WaitIdle();
            uint8_t* bytes_at = nullptr;
            if (FAILED(hdr_readback->Map(0, nullptr, reinterpret_cast<void**>(&bytes_at)))) return false;
            const auto green = [&](UINT x, UINT y) {
                const uint8_t* row = bytes_at + hfp.Offset + static_cast<size_t>(y) * hfp.Footprint.RowPitch;
                if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    uint16_t v;
                    std::memcpy(&v, row + static_cast<size_t>(x) * 8 + 2, 2);
                    return half(v);
                }
                uint32_t v;
                std::memcpy(&v, row + static_cast<size_t>(x) * 4, 4);
                return float((v >> 10) & 1023u) / 1023.0f;
            };
            strip_max = 0;
            for (UINT y = kH - 190; y < kH - 30; ++y)
                for (UINT x = kW * 8 / 100; x < kW * 92 / 100; ++x) strip_max = (std::max)(strip_max, green(x, y));
            above = green(kW / 2, 200);
            hdr_readback->Unmap(0, nullptr);
            return ok;
        };
        float plain = 0, at200 = 0, at400 = 0, above = 0, above_plain = 0, pq200 = 0, pq_above = 0;
        const bool ran = run(DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 200.0f, 0.5f, plain, above_plain) && run(DXGI_FORMAT_R16G16B16A16_FLOAT, 2, 200.0f, 0.5f, at200, above) &&
                         run(DXGI_FORMAT_R16G16B16A16_FLOAT, 2, 400.0f, 0.5f, at400, above) && run(DXGI_FORMAT_R10G10B10A2_UNORM, 1, 200.0f, 0.3f, pq200, pq_above);
        std::printf("hdr: scRGB brightest menu green unconverted=%.3f at 200 nits=%.3f at 400 nits=%.3f (game above the strip %.3f); HDR10 at 200 nits=%.3f (game %.3f)\n",
                    plain, at200, at400, above, pq200, pq_above);
        CHECK(ran);
        const na::glass::MenuStats hdr_stats = na::glass::Stats();
        CHECK(hdr_stats.screen == 1 && hdr_stats.frost);
        CHECK(std::abs(above - 0.5f) < 0.01f && std::abs(pq_above - 0.3f) < 0.01f); // the game's picture beside the menu is untouched
        // Unconverted, nothing the menu draws exceeds 1.0 (80 nits): the dim menu an HDR game showed.
        CHECK(plain <= 1.001f);
        // Converted, the menu's brightest colour (near-white text) is near the reference: 2.5 at 200 nits.
        CHECK(at200 > 1.6f && at200 < 2.55f);
        CHECK(at400 > at200 * 1.9f && at400 < at200 * 2.1f); // and follows the HDR brightness reference
        CHECK(pq200 > 0.50f && pq200 < 0.59f);              // PQ: 200 nits is 0.58, 100 nits 0.51; unconverted text would be near 1.0
        CHECK(na::glass::Stats().failures == 0);
        REQUIRE(d.device->GetDeviceRemovedReason() == S_OK);
        na::glass::SetScreen(0, 200.0f);
    }

    na::glass::Stop();
    CHECK(!na::glass::Started());
    CHECK(g_heap.Count() == 0); // every texture descriptor was given back
    return test::finish("glass_menu_test");
}
