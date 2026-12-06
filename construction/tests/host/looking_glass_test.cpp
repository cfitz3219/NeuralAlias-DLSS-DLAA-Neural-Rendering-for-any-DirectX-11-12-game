#include "test_support.hpp"
#include "host_dx12/overlay/looking_glass.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/settings.hpp"
#include <cstdlib>
#include <string>

int main()
{
    using namespace na::looking_glass;
    for (bool paused : {false, true}) {
        na::j2::SetPaused(paused);
        for (bool finish_pair : {false, true}) {
            na::j2::SetComparisonPhase(na::j2::ComparisonPhase::Before);
            CHECK(na::j2::Paused() && !na::settings::EffectsReady());
            if (finish_pair) {
                na::j2::SetComparisonPhase(na::j2::ComparisonPhase::After);
                CHECK(!na::j2::Paused() && na::settings::EffectsReady());
            }
            na::j2::SetComparisonPhase(na::j2::ComparisonPhase::Idle);
            CHECK(na::j2::Paused() == paused && na::settings::EffectsReady());
        }
    }
    constexpr UINT w = 640, h = 256;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto sdr = na::color::Encoding::SDR;
    test::Device gpu;
    if (!test::CreateDevice(gpu, false))
        return test::SkipNoDevice("looking_glass_test");
    auto target = test::CreateTexture(gpu.device.Get(), w, h, format, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    REQUIRE(target);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    REQUIRE(SUCCEEDED(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))));
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    test::List commands;
    REQUIRE(commands.Create(gpu.device.Get()));
    auto *list = commands.list.Get();
    const float dark[4] = {0, 0, 0, 0}, red[4] = {1, 0, 0, 0}, blue[4] = {0, 0, 1, 0};
    // An asymmetric detail with two hard edges exposes even a one-texel offset between the lenses.
    const D3D12_RECT details[]{{318, 125, 322, 131}, {324, 128, 326, 132}, {16, 12, 21, 19}};
    list->ClearRenderTargetView(rtv, dark, 0, nullptr);
    list->ClearRenderTargetView(rtv, red, 3, details);
    auto off = Pin(list, gpu.queue.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, format, sdr);
    REQUIRE(off);
    CHECK(!Matches(*off, gpu.queue.Get(), w + 1, h, format, sdr));
    CHECK(!Matches(*off, gpu.queue.Get(), w, h, format, na::color::Encoding::HDR10));
    list->ClearRenderTargetView(rtv, blue, 3, details);
    auto pair = Pin(list, gpu.queue.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, format, sdr, off);
    REQUIRE(pair);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    Draw(list, *pair, {});
    auto result = RecordExport(list, *pair, target.Get());
    REQUIRE(result);
    Draw(list, *pair, {0.f, 0.f, 2.f});
    auto edge = RecordExport(list, *pair, target.Get());
    REQUIRE(edge);
    View halves;
    halves.mode = Mode::Split;
    halves.accent[0] = 0.f, halves.accent[1] = 1.f, halves.accent[2] = 0.f;
    Draw(list, *pair, halves);
    auto split = RecordExport(list, *pair, target.Get());
    REQUIRE(split);
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[]{list};
    gpu.queue->ExecuteCommandLists(1, lists);
    gpu.WaitIdle(); // fixture only
    REQUIRE(gpu.device->GetDeviceRemovedReason() == S_OK);
    // The two rectangles' integer centres for this 640 x 256 target. Test a common interior grid away from the captions.
    const Panels at_panels = PanelLayout(w, h);
    CHECK(at_panels.width == 117 && at_panels.height == 109 && at_panels.before_x == 383 && at_panels.after_x == 511 &&
          at_panels.before_y == 15 && at_panels.after_y == 15);
    const int left = int(at_panels.before_x) + int(at_panels.width) / 2, right = int(at_panels.after_x) + int(at_panels.width) / 2,
              cy = int(at_panels.before_y) + int(at_panels.height) / 2;
    const float crop_x = at_panels.width * .5f / 2, crop_y = at_panels.height * .5f / 2; // the corner view's clamped centre at zoom 2
    for (const auto& image : {result, edge}) {
        BYTE *pixels = nullptr;
        REQUIRE(SUCCEEDED(image->memory->Map(0, nullptr, reinterpret_cast<void **>(&pixels))));
        const auto at = [&](int x, int y) {
            return pixels + image->footprint.Offset + size_t(y) * image->footprint.Footprint.RowPitch + 4 * x;
        };
        for (int dy = -24; dy <= 16; ++dy) {
            for (int dx = -24; dx <= 24; ++dx) {
                const int x = image == result ? int(320 + (dx + .5f) / 4) : int(crop_x + (dx + .5f) / 2);
                const int y = image == result ? int(128 + (dy + .5f) / 4) : int(crop_y + (dy + .5f) / 2);
                const bool detail = (318 <= x && x < 322 && 125 <= y && y < 131) ||
                                    (324 <= x && x < 326 && 128 <= y && y < 132) || (16 <= x && x < 21 && 12 <= y && y < 19);
                const auto a = at(left + dx, cy + dy), b = at(right + dx, cy + dy);
                CHECK(a[0] == (detail ? 255 : 0) && a[2] == 0 && a[3] == 255);
                CHECK(b[2] == (detail ? 255 : 0) && b[0] == 0 && b[3] == 255);
            }
        }
        CHECK(at(320,128)[2] == 255 && at(320,128)[0] == 0);
        // Borders lie outside the pictures: quiet grey around the game's rectangle, the accent around NeuralAlias's.
        const auto grey_rim = at(int(at_panels.before_x) - 1, cy), accent_rim = at(int(at_panels.after_x) - 2, cy);
        CHECK(grey_rim[0] > 120 && grey_rim[0] < 190 && std::abs(int(grey_rim[0]) - int(grey_rim[2])) < 24);
        CHECK(accent_rim[1] > accent_rim[0] && accent_rim[1] > accent_rim[2] && accent_rim[1] > 180);
        // Each rectangle carries its caption: light lettering on the darkened plate at its lower left.
        for (const int x0 : {int(at_panels.before_x), int(at_panels.after_x)}) {
            int lit = 0;
            for (int y = int(at_panels.before_y + at_panels.height) - 20; y < int(at_panels.before_y + at_panels.height); ++y)
                for (int x = x0; x < x0 + 100; ++x) lit += at(x, y)[0] > 90 && at(x, y)[1] > 90 && at(x, y)[2] > 90;
            CHECK(lit > 10);
        }
        D3D12_RANGE none{};
        image->memory->Unmap(0, &none);
    }
    {
        // Split: the game's own picture left of the middle, NeuralAlias's right of it, the accent line between them,
        // and no rectangles.
        BYTE *pixels = nullptr;
        REQUIRE(SUCCEEDED(split->memory->Map(0, nullptr, reinterpret_cast<void **>(&pixels))));
        const auto at = [&](int x, int y) {
            return pixels + split->footprint.Offset + size_t(y) * split->footprint.Footprint.RowPitch + 4 * x;
        };
        CHECK(at(18, 15)[0] == 255 && at(18, 15)[2] == 0);     // the corner detail, as the game drew it (left half)
        CHECK(at(324, 130)[2] == 255 && at(324, 130)[0] == 0); // the middle detail right of the line, as NeuralAlias drew it
        CHECK(at(320, 200)[1] == 255 && at(320, 200)[0] == 0 && at(320, 200)[2] == 0); // the line, in the accent
        CHECK(at(left, cy)[0] == 0 && at(left, cy)[1] == 0 && at(left, cy)[2] == 0);     // no rectangle here
        CHECK(at(int(at_panels.after_x) - 2, cy)[1] == 0);
        int lit_left = 0, lit_right = 0;
        for (int y = 30; y < 60; ++y)
            for (int x = 200; x < 440; ++x)
                (x < 320 ? lit_left : lit_right) += at(x, y)[0] > 90 && at(x, y)[1] > 90 && at(x, y)[2] > 90;
        CHECK(lit_left > 20 && lit_right > 20); // both captions, one each side of the line
        D3D12_RANGE none{};
        split->memory->Unmap(0, &none);
    }
    // NA_TEST_LOUPE_PNG=<folder>: keep the two pictures for a person to look at.
    wchar_t keep[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"NA_TEST_LOUPE_PNG", keep, MAX_PATH) && keep[0]) {
        CHECK(WritePng(*result, (std::wstring(keep) + L"\\loupe-test.png").c_str()));
        CHECK(WritePng(*split, (std::wstring(keep) + L"\\split-test.png").c_str()));
    }
    wchar_t directory[MAX_PATH]{}, file[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, directory) && GetTempFileNameW(directory, L"nlg", 0, file));
    CHECK(WritePng(*result, file));
    WIN32_FILE_ATTRIBUTE_DATA info{};
    CHECK(GetFileAttributesExW(file, GetFileExInfoStandard, &info) && info.nFileSizeLow > 100);
    DeleteFileW(file);
    return test::finish("looking_glass_test");
}
