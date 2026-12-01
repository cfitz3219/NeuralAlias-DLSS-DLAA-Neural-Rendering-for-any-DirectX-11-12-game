// The glass Home menu (overlay/glass) drawn by its own Direct3D 12 renderer into a texture, with
// no game: RmlUi starts, Poise and the menu document load from the program's resources, the
// entrance plays on a test clock, and the picture is read back and checked.
//   - the strip is where the design puts it and the picture above it is untouched;
//   - clicks reach the real controls (level, sharpness, Frame Generation), Escape closes;
//   - every texture descriptor is given back at Stop; no draw or texture failed.
// Optional argument: a .ppm path for the finished picture (kept by CI for a person to look at).
#include "test_support.hpp"
#include "host_dx12/overlay/glass/glass_menu.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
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
    bool level_seen[4] = {};
} g_calls;
na::glass::Snapshot g_snapshot;

na::glass::Actions TestActions()
{
    na::glass::Actions a;
    a.set_level = [](int i) { g_calls.level = i; ++g_calls.levels; if (i >= 0 && i < 4) g_calls.level_seen[i] = true; g_snapshot.level = i; };
    a.set_sharpness = [](int v) { g_calls.sharpness = v; ++g_calls.sharpness_calls; g_snapshot.sharpness = v; };
    a.commit = [] { ++g_calls.commits; };
    a.set_frame_generation = [](bool on) { ++g_calls.fg; g_snapshot.fg_on = on; };
    a.set_enabled = [](bool on) { ++g_calls.enabled; g_snapshot.enabled = on; };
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
    g_snapshot.word = "DLAA";
    g_snapshot.reason = "Full-size picture, rebuilt by DLSS.";
    g_snapshot.lod_x100 = 158;
    g_snapshot.debug_capture = {{1, "DLAA frames, in and out", "Capture 8", false, true}, {2, "40 frames as shown", "Capture", false, true}, {3, "Debug folder for a report", "Record", false, true}};
    g_snapshot.debug_diagnose = {{4, "Show what DLAA is given", "Off", false, true}, {5, "Smear test, about 20 s", "Start", false, true}, {6, "GPU breadcrumbs for crashes", "On", true, true}, {7, "NVIDIA DLSS indicator", "Off", false, true}};
    g_snapshot.debug_note = "Saved under LocalAppData\\NeuralAlias\\captures.";
    g_snapshot.lod_word = "Applied";
    g_snapshot.levels = {{"DLAA", true}, {"Quality", true}, {"Balanced", false}, {"Performance", true}};
    g_snapshot.level = 0;
    g_snapshot.level_word = "Applied";
    g_snapshot.fg_offered = g_snapshot.fg_can = true;
    const na::glass::Actions actions = TestActions();

    test::List list;
    REQUIRE(list.Create(d.device.Get()));
    REQUIRE(SUCCEEDED(list.list->Close()));
    const float background[4] = {0.30f, 0.42f, 0.55f, 1.0f}; // a plain "game picture"
    uint32_t frames = 0;
    bool draw_ok = true;
    const auto frame = [&](const na::glass::MenuInput& input, bool draw) {
        na::glass::AdvanceClockForTests(1.0 / 60.0);
        na::glass::Update(input, g_snapshot, actions, float(kW), float(kH), 1.0f);
        if (!draw) return;
        list.Reset();
        auto barrier = test::Transition(target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list.list->ResourceBarrier(1, &barrier);
        list.list->ClearRenderTargetView(rtv, background, 0, nullptr);
        list.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        ID3D12DescriptorHeap* heaps[] = {g_heap.heap.Get()};
        list.list->SetDescriptorHeaps(1, heaps);
        draw_ok = na::glass::Draw(list.list.Get(), frames % kSlots, kW, kH, true) && draw_ok;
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
    in.just_opened = true;
    frame(in, true);
    in.just_opened = false;
    for (int i = 0; i < 180; ++i) frame(in, true);
    CHECK(draw_ok);
    REQUIRE(d.device->GetDeviceRemovedReason() == S_OK);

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
    const int game = int(background[0] * 255 + 0.5f) + int(background[1] * 255 + 0.5f) + int(background[2] * 255 + 0.5f);

    // The strip: a dark glass panel across the bottom, centred, 88% of the width.
    const UINT strip_y = kH - 130;
    std::printf("picture: top=%d strip_left=%d strip_mid=%d strip_right=%d outside_left=%d game=%d\n", sum(kW / 2, 200),
                sum(kW * 65 / 1000, strip_y), sum(kW * 22 / 100, strip_y), sum(kW * 92 / 100, strip_y), sum(kW * 2 / 100, strip_y - 60), game);
    CHECK(std::abs(sum(kW / 2, 200) - game) <= 3);              // the game's picture above the strip is untouched
    CHECK(std::abs(sum(kW * 2 / 100, strip_y - 60) - game) <= 3); // and beside it
    CHECK(sum(kW * 65 / 1000, strip_y) < game - 150);            // glass at the left end of the strip, before the state word
    CHECK(sum(kW * 92 / 100, strip_y) < game - 150);            // and the right end
    uint64_t bright = 0, distinct_rows = 0; // text and controls: light pixels on the dark glass
    for (UINT y = kH - 220; y < kH - 40; ++y) {
        uint64_t row = 0;
        for (UINT x = kW * 7 / 100; x < kW * 93 / 100; ++x)
            if (sum(x, y) > 450) ++row;
        bright += row;
        if (row) ++distinct_rows;
    }
    std::printf("picture: light pixels on the strip=%llu rows=%llu\n", static_cast<unsigned long long>(bright), static_cast<unsigned long long>(distinct_rows));
    CHECK(bright > 3000);       // the state word, labels, slider thumb and switch are drawn
    CHECK(distinct_rows > 30);

    if (image_path) {
        FILE* output = nullptr;
        REQUIRE(fopen_s(&output, image_path, "wb") == 0 && output);
        std::fprintf(output, "P6\n%u %u\n255\n", kW, kH);
        std::vector<unsigned char> row(kW * 3);
        for (UINT y = 0; y < kH; ++y) {
            for (UINT x = 0; x < kW; ++x) std::memcpy(&row[x * 3], at(x, y), 3);
            std::fwrite(row.data(), 1, row.size(), output);
        }
        std::fclose(output);
        std::printf("picture saved: %s\n", image_path);
    }
    readback->Unmap(0, nullptr);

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
                g_calls.levels, g_calls.level_seen[1], g_calls.level_seen[3], g_calls.sharpness_calls, g_calls.sharpness, g_calls.commits, g_calls.fg);
    CHECK(g_calls.level_seen[1] && g_calls.level_seen[3]); // Quality and Performance were reached
    CHECK(!g_calls.level_seen[2]);                         // Balanced is shown greyed out and cannot be picked
    CHECK(g_calls.sharpness_calls > 0 && g_calls.sharpness >= 0 && g_calls.sharpness <= 100);
    CHECK(g_calls.commits > 0);                            // a finished drag is saved
    CHECK(g_calls.fg > 0);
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

    // A new screen format (HDR toggle): the menu follows it and still draws.
    CHECK(na::glass::Reconfigure(DXGI_FORMAT_R8G8B8A8_UNORM, kSlots + 1));
    frame(na::glass::MenuInput{}, true);
    CHECK(draw_ok);

    na::glass::Stop();
    CHECK(!na::glass::Started());
    CHECK(g_heap.Count() == 0); // every texture descriptor was given back
    return test::finish("glass_menu_test");
}
