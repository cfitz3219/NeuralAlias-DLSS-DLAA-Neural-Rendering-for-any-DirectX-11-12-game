#include "test_support.hpp"
#include "host_dx12/scale/edge_coverage.hpp"

#include <array>
#include <cstring>

namespace {
constexpr uint32_t width = 96, height = 96, active = 80;
constexpr auto read_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

struct Image {
    test::ComPtr<ID3D12Resource> texture, staging;
    D3D12_TEXTURE_COPY_LOCATION location{}, linear{};

    bool Create(ID3D12Device* device, DXGI_FORMAT format, bool upload) {
        const auto start = upload ? D3D12_RESOURCE_STATE_COPY_DEST : read_state;
        texture = test::CreateTexture(device, width, height, format, start, D3D12_RESOURCE_FLAG_NONE);
        if (!texture) return false;
        location.pResource = texture.Get();
        location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        linear.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        uint64_t bytes = 0;
        const auto desc = texture->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, 0, &linear.PlacedFootprint, nullptr, nullptr, &bytes);
        staging = test::CreateBuffer(device, bytes,
            upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK,
            upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST);
        linear.pResource = staging.Get();
        return staging != nullptr;
    }

    template<class T>
    bool Upload(ID3D12GraphicsCommandList* list, const std::array<T, width * height>& pixels) {
        void* mapped = nullptr;
        D3D12_RANGE none{};
        if (FAILED(staging->Map(0, &none, &mapped))) return false;
        auto* bytes = static_cast<uint8_t*>(mapped);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(bytes + size_t(y) * linear.PlacedFootprint.Footprint.RowPitch,
                        pixels.data() + y * width, width * sizeof(T));
        staging->Unmap(0, nullptr);
        list->CopyTextureRegion(&location, 0, 0, 0, &linear, nullptr);
        const auto ready = test::Transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read_state);
        list->ResourceBarrier(1, &ready);
        return true;
    }
};

enum class Case { Right, BottomAndLeft, Empty, Border, CoveredLine };

int Run(test::Device& device, na::scale::EdgeCoverage& guard, Case scenario) {
    const bool reversed = scenario != Case::BottomAndLeft;
    const bool two = scenario == Case::BottomAndLeft;
    const bool fill = scenario == Case::Right || two;
    const uint32_t column = two ? 0 : active - 1;
    const uint32_t border = active - 1;
    const uint32_t near_column = two ? column + 1 : column - 1;
    const float clear = reversed ? 0.f : 1.f;
    std::array<uint32_t, width * height> color{};
    std::array<float, width * height> z{};
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            color[y*width+x] = 0xff804000u + y * 256 + x;
            const bool uncover = scenario == Case::Empty ||
                (scenario == Case::CoveredLine && x >= column - 1) ||
                (two && y == border) || (fill && x == column &&
                    (two || (y != 15 && y != 16)));
            z[y*width+x] = uncover ? clear : .3f;
        }
    }
    // A full stripe on the opposite edge must be preserved.
    if (scenario == Case::Border)
        for (uint32_t y = 0; y < height; ++y) z[y*width] = clear;

    Image picture, depth, copy;
    REQUIRE(picture.Create(device.device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, true));
    REQUIRE(depth.Create(device.device.Get(), DXGI_FORMAT_R32_FLOAT, true));
    REQUIRE(copy.Create(device.device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, false));
    na::scale::EdgeCoverage::Scratch slot;
    test::List batch;
    REQUIRE(batch.Create(device.device.Get()));
    REQUIRE(picture.Upload(batch.list.Get(), color));
    REQUIRE(depth.Upload(batch.list.Get(), z));
    REQUIRE(guard.Record(batch.list.Get(), slot, picture.texture.Get(), depth.texture.Get(), active, active,
                         two ? .4f : -.4f, -.43f, reversed));
    const auto readable = test::Transition(picture.texture.Get(), read_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    batch.list->ResourceBarrier(1, &readable);
    batch.list->CopyTextureRegion(&copy.linear, 0, 0, 0, &picture.location, nullptr);
    REQUIRE(SUCCEEDED(batch.list->Close()));
    ID3D12CommandList* lists[] = {batch.list.Get()};
    device.queue->ExecuteCommandLists(1, lists);
    device.WaitIdle();

    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(copy.staging->Map(0, nullptr, &mapped)));
    const auto* bytes = static_cast<const uint8_t*>(mapped);
    unsigned wrong = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const auto* delivered = reinterpret_cast<const uint32_t*>(bytes + size_t(y) * copy.linear.PlacedFootprint.Footprint.RowPitch);
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t sx = x, sy = y;
            if (x < active && y < active && fill) {
                if (x == column && (two || (y != 15 && y != 16))) sx = near_column;
                if (two && y == border) --sy;
            }
            if (delivered[x] != color[sy*width+sx]) ++wrong;
        }
    }
    copy.staging->Unmap(0, nullptr);
    CHECK(wrong == 0);
    return wrong ? 1 : 0;
}
} // namespace

int main() {
    test::Device device;
    if (!test::CreateDevice(device)) return test::SkipNoDevice("edge_coverage_test");
    na::scale::EdgeCoverage guard;
    REQUIRE(guard.Init(device.device.Get()));
    for (auto scenario : {Case::Right, Case::BottomAndLeft, Case::Empty, Case::Border, Case::CoveredLine})
        CHECK(Run(device, guard, scenario) == 0);
    return test::finish("edge_coverage_test");
}
