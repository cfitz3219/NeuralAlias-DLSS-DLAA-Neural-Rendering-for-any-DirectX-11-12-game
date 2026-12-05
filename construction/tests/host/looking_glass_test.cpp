#include "test_support.hpp"
#include "host_dx12/overlay/looking_glass.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/settings.hpp"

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
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[]{list};
    gpu.queue->ExecuteCommandLists(1, lists);
    gpu.WaitIdle(); // fixture only
    REQUIRE(gpu.device->GetDeviceRemovedReason() == S_OK);
    // Integer lens centres for this 640 x 256 target. Test a common interior grid away from lettering.
    constexpr int left = 494, right = 577, cy = 56;
    for (const auto& image : {result, edge}) {
        BYTE *pixels = nullptr;
        REQUIRE(SUCCEEDED(image->memory->Map(0, nullptr, reinterpret_cast<void **>(&pixels))));
        const auto at = [&](int x, int y) {
            return pixels + image->footprint.Offset + size_t(y) * image->footprint.Footprint.RowPitch + 4 * x;
        };
        for (int dy = -24; dy <= 16; ++dy) {
            for (int dx = -24; dx <= 24; ++dx) {
                const int x = image == result ? int(320 + (dx + .5f) / 4) : int(19.84f + (dx + .5f) / 2);
                const int y = image == result ? int(128 + (dy + .5f) / 4) : int(19.84f + (dy + .5f) / 2);
                const bool detail = (318 <= x && x < 322 && 125 <= y && y < 131) ||
                                    (324 <= x && x < 326 && 128 <= y && y < 132) || (16 <= x && x < 21 && 12 <= y && y < 19);
                const auto a = at(left + dx, cy + dy), b = at(right + dx, cy + dy);
                CHECK(a[0] == (detail ? 255 : 0) && a[2] == 0 && a[3] == 255);
                CHECK(b[2] == (detail ? 255 : 0) && b[0] == 0 && b[3] == 255);
            }
        }
        CHECK(at(320,128)[2] == 255 && at(320,128)[0] == 0);
        D3D12_RANGE none{};
        image->memory->Unmap(0, &none);
    }
    wchar_t directory[MAX_PATH]{}, file[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, directory) && GetTempFileNameW(directory, L"nlg", 0, file));
    CHECK(WritePng(*result, file));
    WIN32_FILE_ATTRIBUTE_DATA info{};
    CHECK(GetFileAttributesExW(file, GetFileExInfoStandard, &info) && info.nFileSizeLow > 100);
    DeleteFileW(file);
    return test::finish("looking_glass_test");
}
