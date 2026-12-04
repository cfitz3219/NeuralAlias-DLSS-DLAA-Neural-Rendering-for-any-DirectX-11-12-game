#include "test_support.hpp"
#include "host_dx12/overlay/looking_glass.hpp"

int main()
{
    using namespace na::looking_glass;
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
    // Only a small central detail is coloured. It can appear in the circle only through zoom.
    const D3D12_RECT detail{300, 110, 340, 146};
    list->ClearRenderTargetView(rtv, dark, 0, nullptr);
    list->ClearRenderTargetView(rtv, red, 1, &detail);
    auto off = Pin(list, gpu.queue.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, format, sdr);
    REQUIRE(off);
    CHECK(!Matches(*off, gpu.queue.Get(), w + 1, h, format, sdr));
    CHECK(!Matches(*off, gpu.queue.Get(), w, h, format, na::color::Encoding::HDR10));
    list->ClearRenderTargetView(rtv, blue, 1, &detail);
    auto pair = Pin(list, gpu.queue.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, format, sdr, off);
    REQUIRE(pair);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    Draw(list, *pair, {});
    auto result = RecordExport(list, *pair, target.Get());
    REQUIRE(result);
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[]{list};
    gpu.queue->ExecuteCommandLists(1, lists);
    gpu.WaitIdle(); // fixture only
    REQUIRE(gpu.device->GetDeviceRemovedReason() == S_OK);
    BYTE *pixels = nullptr;
    REQUIRE(SUCCEEDED(result->memory->Map(0, nullptr, reinterpret_cast<void **>(&pixels))));
    const auto at = [&](UINT x, UINT y) {
        return pixels + result->footprint.Offset + size_t(y) * result->footprint.Footprint.RowPitch + 4 * x;
    };
    const auto left = at(530, 69), right = at(571, 69), center = at(320, 128), exterior = at(530, 150);
    CHECK(left[0] == 255 && left[2] == 0 && left[3] == 255);
    CHECK(right[0] == 0 && right[2] == 255 && right[3] == 255);
    CHECK(center[0] == 0 && center[2] == 255);
    CHECK(exterior[0] == 0 && exterior[2] == 0);
    D3D12_RANGE none{};
    result->memory->Unmap(0, &none);
    return test::finish("looking_glass_test");
}
