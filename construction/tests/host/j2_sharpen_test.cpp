// J2 sharpening (NeuralAlias Sharpening) on a real D3D12 device:
//   - 0 % records nothing (the DLAA result is left exactly as it is);
//   - displayed 50 raises contrast across a soft edge and in fine detail;
//   - at 50, soft-edge overshoot is limited relative to the local contrast;
//     single-pixel detail gains contrast and stays nonnegative;
//   - with the optional grade disabled, flat areas and HDR intensity are preserved;
//   - the grade favors a supported color accent over the same color in a uniform field.
#include "test_support.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/background/work.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/nr/native_fg.hpp"
#include "host_dx12/observe/producers.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

namespace {
// Partial 16x16 groups exercise dispatch bounds and edge clamping.
constexpr uint32_t W = 99, H = 19;
uint16_t half(float f)
{
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int exp = static_cast<int>((x >> 23) & 0xFF) - 127 + 15;
    const uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (exp << 10) | (mant >> 13));
}
float single(uint16_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    uint32_t x = exp == 0 ? sign : (sign | ((exp - 15 + 127) << 23) | (mant << 13));
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}
// Scene: flat 0.25 on the left, a soft (blurred, tanh-shaped) edge up to 0.75 around
// x = 22 -- what DLAA output looks like -- flat 0.75, alternating detail, an HDR 4.0 block.
float scene(uint32_t x, uint32_t y)
{
    if (x < 12) return 0.25f;
    if (x < 34) return 0.5f + 0.25f * static_cast<float>(std::tanh((static_cast<double>(x) - 21.5) / 2.0));
    if (x < 40) return 0.75f;
    if (x < 56) return ((x + y) & 1) ? 0.6f : 0.4f;
    if (x >= 66 && x < 76) return .015625f;
    return 4.0f;
}
} // namespace

namespace {
namespace D3D12Replay {
constexpr auto CopySource = D3D12_RESOURCE_STATE_COPY_SOURCE;
constexpr auto CopyDest = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto Read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto Write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
}

int replay_packed(const char* input_path, const char* out50, const char* out100)
{
    constexpr uint32_t width = 3440, height = 1440;
    constexpr size_t row = width * sizeof(uint32_t);
    std::vector<char> input(row * height);
    {
        std::ifstream file(input_path, std::ios::binary);
        REQUIRE(static_cast<bool>(file.read(input.data(), input.size())));
        REQUIRE(file.peek() == std::char_traits<char>::eof());
    }
    test::Device d;
    if (!test::CreateDevice(d)) return test::SkipNoDevice("sharpening packed replay");
    auto* device = d.device.Get();
    constexpr auto format = DXGI_FORMAT_R11G11B10_FLOAT;
    using namespace D3D12Replay;
    auto in = test::CreateTexture(device, width, height, format, CopyDest, D3D12_RESOURCE_FLAG_NONE);
    auto out = test::CreateTexture(device, width, height, format, Write, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    REQUIRE(in && out);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    const auto desc = in->GetDesc();
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    auto upload = test::CreateBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto pixels = test::CreateBuffer(device, bytes, D3D12_HEAP_TYPE_READBACK, CopyDest);
    REQUIRE(upload && pixels);
    char* data = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&data))));
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(data + footprint.Offset + y*footprint.Footprint.RowPitch, input.data() + y*row, row);
    upload->Unmap(0, nullptr);
    test::List list;
    REQUIRE(list.Create(device));
    auto* cmd = list.list.Get();
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = upload.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = footprint;
    dst.pResource = in.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto barrier = test::Transition(in.Get(), CopyDest, Read);
    cmd->ResourceBarrier(1, &barrier);
    na::settings::Get().j2_color_contrast.store(1);
    CHECK(!na::j2::RecordSharpeningForTests(device, cmd, in.Get(), out.Get(), width, height, 0, format));
    REQUIRE(na::j2::RecordSharpeningForTests(device, cmd, in.Get(), out.Get(), width, height, 75, format));
    REQUIRE(SUCCEEDED(cmd->Close()));
    ID3D12CommandList* batches[] = {cmd};
    d.queue->ExecuteCommandLists(1, batches);
    d.WaitIdle();
    const char* paths[] = {out50, out100};
    for (unsigned i = 0; i < 2; ++i) {
        list.Reset();
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = out.Get();
        cmd->ResourceBarrier(1, &uav);
        REQUIRE(na::j2::RecordSharpeningForTests(device, cmd, in.Get(), out.Get(), width, height, i ? 150 : 75, format));
        barrier = test::Transition(out.Get(), Write, CopySource);
        cmd->ResourceBarrier(1, &barrier);
        dst.pResource = out.Get(); src.pResource = pixels.Get();
        cmd->CopyTextureRegion(&src, 0, 0, 0, &dst, nullptr);
        barrier = test::Transition(out.Get(), CopySource, Write);
        cmd->ResourceBarrier(1, &barrier);
        REQUIRE(SUCCEEDED(cmd->Close()));
        d.queue->ExecuteCommandLists(1, batches);
        d.WaitIdle();
        REQUIRE(device->GetDeviceRemovedReason() == S_OK);
        REQUIRE(SUCCEEDED(pixels->Map(0, nullptr, reinterpret_cast<void**>(&data))));
        std::ofstream file(paths[i], std::ios::binary);
        for (uint32_t y = 0; y < height; ++y) file.write(data + footprint.Offset + y*footprint.Footprint.RowPitch, row);
        pixels->Unmap(0, nullptr);
        REQUIRE(static_cast<bool>(file));
    }
    REQUIRE(na::background::Stop(10000));
    return test::finish("sharpening packed replay");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 5 && std::strcmp(argv[1], "--packed-replay") == 0) return replay_packed(argv[2], argv[3], argv[4]);
    const bool native_dlss = argc > 1 && std::strcmp(argv[1], "--native-dlss") == 0;
    test::Device d;
    if (!test::CreateDevice(d)) return test::SkipNoDevice("j2_sharpen_test");
    ID3D12Device* dev = d.device.Get();
    if (native_dlss) {
        REQUIRE(na::observe::InstallProducers(dev, d.queue.Get(), false));
        REQUIRE(na::observe::InstallListResetTracking(dev, na::nr::OnCommandListReset, na::nr::states::Observe));
        REQUIRE(na::background::Start());
    }
    na::settings::Get().j2_color_contrast.store(0); // isolate the spatial filter
    const uint32_t middle = na::settings::SharpenStrength(50);
    const DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    auto in = test::CreateTexture(dev, W, H, fmt, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    auto out = test::CreateTexture(dev, W, H, fmt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    REQUIRE(in && out);
    const D3D12_RESOURCE_DESC td = in->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    auto up = test::CreateBuffer(dev, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto rb = test::CreateBuffer(dev, total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    REQUIRE(up && rb);
    {
        uint8_t* p = nullptr;
        REQUIRE(SUCCEEDED(up->Map(0, nullptr, reinterpret_cast<void**>(&p))));
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const uint16_t v = half(scene(x, y)), one = half(float(x % 8) / 8.0f);
                uint16_t px[4] = {v, v, v, one};
                if (x >= 76) {
                    px[0] = half(.5f);
                    px[1] = half(.4375f);
                    px[2] = half(.375f);
                    if (x >= 89) px[1] = half(.484375f);
                    // An accent and a flat swatch use identical RGB. Within the accent
                    // the near samples agree, while the wider samples see gray.
                    if (x >= 77 && x <= 87 && y >= 3 && y <= 13 &&
                        !(x >= 81 && x <= 83 && y >= 7 && y <= 9))
                        px[0] = px[1] = px[2] = half(.4375f);
                }
                std::memcpy(p + fp.Offset + y * fp.Footprint.RowPitch + x * 8, px, 8);
            }
        up->Unmap(0, nullptr);
    }
    // 0 %: nothing is recorded.
    {
        test::List l;
        REQUIRE(l.Create(dev));
        CHECK(!na::j2::RecordSharpeningForTests(dev, l.list.Get(), in.Get(), out.Get(), W, H, 0, fmt));
        l.list->Close();
    }
    test::List l;
    REQUIRE(l.Create(dev));
    if (native_dlss) {
        REQUIRE(SUCCEEDED(l.list->Close()));
        l.Reset();
    }
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = up.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    dst.pResource = in.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    l.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto b = test::Transition(in.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    l.list->ResourceBarrier(1, &b);
    if (native_dlss) {
        dst.pResource = out.Get();
        b = test::Transition(out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        l.list->ResourceBarrier(1, &b);
        l.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b = test::Transition(out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        l.list->ResourceBarrier(1, &b);
        D3D12_RESOURCE_STATES state{};
        CHECK(na::observe::ListStateRestorable(l.list.Get()));
        CHECK(na::nr::states::Read(l.list.Get(), out.Get(), state));
        CHECK(state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        CHECK(!na::j2::RecordGameDlssSharpening(l.list.Get(), out.Get(), W, H, 0));
        CHECK(!na::j2::RecordGameDlssSharpening(l.list.Get(), out.Get(), W - 1, H, middle));
        CHECK(!na::j2::RecordGameDlssSharpening(l.list.Get(), out.Get(), W, H, middle));
        REQUIRE(na::background::WaitIdle(10000)); // fixture only
        CHECK(na::background::GetStats().completed == 1);
        REQUIRE(na::j2::RecordGameDlssSharpening(l.list.Get(), out.Get(), W, H, middle));
    } else {
        REQUIRE(na::j2::RecordSharpeningForTests(dev, l.list.Get(), in.Get(), out.Get(), W, H, middle, fmt));
    }
    b = test::Transition(out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION s2{}, d2{};
    s2.pResource = out.Get();
    s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d2.pResource = rb.Get();
    d2.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d2.PlacedFootprint = fp;
    l.list->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr);
    REQUIRE(SUCCEEDED(l.list->Close()));
    ID3D12CommandList* lists[] = {l.list.Get()};
    {
        na::nr::native::Submission submission(d.queue.Get(), 1, lists);
        d.queue->ExecuteCommandLists(1, lists);
    }
    d.WaitIdle();
    REQUIRE(dev->GetDeviceRemovedReason() == S_OK);
    std::vector<float> o(W * H);
    {
        uint8_t* p = nullptr;
        REQUIRE(SUCCEEDED(rb->Map(0, nullptr, reinterpret_cast<void**>(&p))));
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                uint16_t v;
                std::memcpy(&v, p + fp.Offset + y * fp.Footprint.RowPitch + x * 8, 2);
                o[y * W + x] = single(v);
            }
        rb->Unmap(0, nullptr);
    }
    const auto at = [&](int x, int y) { x = x < 0 ? 0 : (x >= int(W) ? W - 1 : x); y = y < 0 ? 0 : (y >= int(H) ? H - 1 : y); return scene(x, y); };
    uint32_t halos = 0;
    float worst = 0.0f; // largest overshoot beyond the cross min/max, as a share of that local range
    // Halos = ringing at edges: on the soft edge (and the flats either side) no pixel
    // may leave its cross's min/max. (Single-pixel detail does gain contrast beyond
    // its neighbours -- that is what sharpening is; the pass limits it to stay in 0..1.)
    for (uint32_t y = 1; y + 1 < H; ++y)
        for (uint32_t x = 1; x < 34; ++x) { // flat + soft edge (x >= 34 meets the hard detail edge)
            const float v[5] = {at(x, y), at(x - 1, y), at(x + 1, y), at(x, y - 1), at(x, y + 1)};
            float mn = v[0], mx = v[0];
            for (float q : v) { mn = q < mn ? q : mn; mx = q > mx ? q : mx; }
            const float r = o[y * W + x];
            const float over = r < mn ? mn - r : (r > mx ? r - mx : 0.0f);
            const float share = over / std::fmax(mx - mn, 0.05f);
            worst = share > worst ? share : worst;
            if (share > 0.10f) ++halos; // ringing beyond 10 % of the local contrast
        }
    const int y = 8;
    const float flat = o[y * W + 5], e18 = o[y * W + 18], e25 = o[y * W + 25];
    const float detail_a = o[y * W + 44], detail_b = o[y * W + 45], hdr = o[y * W + 60];
    // Reported, not limited: sharpening at full strength does overshoot a HARD edge (it only
    // prevents clipping); that is why the slider exists.
    std::printf("soft-edge worst overshoot %.1f %% of local contrast; hard edge x39: 0.75 -> %.4f at displayed 50%%\n", worst * 100.0f, o[y * W + 39]);
    std::printf("Sharpening 50%%: flat %.4f (0.25), soft edge x18 %.4f (in %.4f) x25 %.4f (in %.4f), detail %.4f/%.4f, hdr %.3f, halos %u\n", flat, e18,
                scene(18, y), e25, scene(25, y), detail_a, detail_b, hdr, halos);
    CHECK(halos == 0);                                      // no large soft-edge halos at displayed 50
    CHECK(std::fabs(flat - 0.25f) < 2e-3f);                 // flat stays flat
    CHECK(e18 < scene(18, y) - 0.003f && e25 > scene(25, y) + 0.003f); // the soft edge gets steeper (crisper)
    CHECK(std::fabs(detail_a - detail_b) > std::fabs(scene(44, y) - scene(45, y)) + 0.05f); // fine detail gains contrast
    CHECK(detail_a >= 0.0f && detail_b >= 0.0f);           // ...without going negative
    CHECK(std::fabs(hdr - 4.0f) < 0.05f);                   // HDR above 1 survives
    // Confirm the whole dial increases detail and has a fixed maximum. Upper
    // settings deliberately allow a stronger edge, as in the approved preview.
    const float baseContrast = o[y * W + 25] - o[y * W + 18];
    float previousContrast = baseContrast;
    std::vector<float> hundred, maximum;
    // The final three passes check the complete look and its fade at low strength.
    const auto pivot = na::settings::SharpenStrength(49);
    REQUIRE(pivot == 74u);
    for (unsigned pass = 0; pass < 12; ++pass) {
        const uint32_t strengths[] = {middle, 100, 101, 112, 125, 150, 151, 200, 0xFFFFFFFFu, 1, pivot, 150};
        const uint32_t percent = strengths[pass];
        const bool grade = pass >= 9;
        na::settings::Get().j2_color_contrast.store(grade);
        const float weight = grade ? (std::min)(float(percent) / float(pivot), 1.f) : 0.f;
        REQUIRE(SUCCEEDED(l.alloc->Reset()));
        REQUIRE(SUCCEEDED(l.list->Reset(l.alloc.Get(), nullptr)));
        b = test::Transition(out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        l.list->ResourceBarrier(1, &b);
        REQUIRE(na::j2::RecordSharpeningForTests(dev, l.list.Get(), in.Get(), out.Get(), W, H, percent, fmt));
        b = test::Transition(out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        l.list->ResourceBarrier(1, &b);
        l.list->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr);
        REQUIRE(SUCCEEDED(l.list->Close()));
        d.queue->ExecuteCommandLists(1, lists);
        d.WaitIdle();
        REQUIRE(dev->GetDeviceRemovedReason() == S_OK);
        std::vector<float> result(W * H);
        uint8_t* pixels = nullptr;
        REQUIRE(SUCCEEDED(rb->Map(0, nullptr, reinterpret_cast<void**>(&pixels))));
        for (uint32_t yy = 0; yy < H; ++yy) for (uint32_t xx = 0; xx < W; ++xx) {
            uint16_t rgba[4];
            std::memcpy(rgba, pixels + fp.Offset + yy * fp.Footprint.RowPitch + xx * 8, 8);
            result[yy * W + xx] = single(rgba[0]);
            const bool flat_color = (xx == 82 || xx == W - 1) && yy == H - 1;
            const bool accent = xx == 82 && yy == 8;
            if (flat_color || accent) {
                // These measured swatches are in the 1.7x contrast plateau.
                const float base[] = {.5f, xx == 82 ? .4375f : .484375f, .375f};
                const float luma = .2126f*base[0] + .7152f*base[1] + .0722f*base[2];
                const float gain = 1.f + weight * .7f;
                const float chroma = weight * (accent ? 2.79f : .14f);
                for (int c = 0; c < 3; ++c) {
                    const float expected = (base[c] + (base[c] - luma)*chroma)*gain;
                    CHECK(std::fabs(single(rgba[c]) - expected) < .00055f);
                }
            }
            for (int channel = 0; channel < 3; ++channel)
                CHECK(std::isfinite(single(rgba[channel])) && single(rgba[channel]) >= 0.0f);
            CHECK(rgba[3] == half(float(xx % 8) / 8.0f));
        }
        rb->Unmap(0, nullptr);
        if (grade) {
            const float linear = 2.7113187313f * .25f;
            const float progress = (linear / (1.f + linear) - .075f) / (.44f - .075f);
            const float midtone = .90f + .80f * progress * progress * (3.f - 2.f * progress);
            CHECK(std::fabs(result[y * W + 5] - .25f * (1.f + weight * (midtone - 1.f))) < .00055f);
            CHECK(std::fabs(result[y * W + 70] - .015625f * (1.f - .10f * weight)) < .00003f);
            CHECK(std::fabs(result[y * W + 60] - (4.f + weight * (4.214137f - 4.f))) < .005f);
            continue;
        }
        const float contrast = result[y * W + 25] - result[y * W + 18];
        CHECK(contrast >= previousContrast - 0.001f);
        previousContrast = contrast;
        CHECK(std::fabs(result[y * W + 5] - 0.25f) < 0.002f);
        CHECK(std::fabs(result[y * W + 60] - 4.0f) < 0.05f);
        if (percent == middle) CHECK(result == o);
        if (percent == 100) hundred = result;
        if (percent == 101) for (size_t i = 0; i < result.size(); ++i) CHECK(std::fabs(result[i] - hundred[i]) < 0.02f);
        if (percent == 150) {
            // The stretched endpoint must change the read-back edge, including
            // the darker flank. Test this separately from the mid-dial halo test.
            CHECK(contrast > 0.570f);
            maximum = result;
        }
        if (percent > 150) CHECK(result == maximum);
        std::printf("Sharpening %u%%: soft-edge contrast %.6f (displayed 50%% %.6f)\n", percent, contrast, baseContrast);
    }
    // Bounded storage must keep bright shades distinct and preserve saturated primaries.
    const auto bounded = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto bin = test::CreateTexture(dev, W, H, bounded, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    auto bout = test::CreateTexture(dev, W, H, bounded, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    REQUIRE(bin && bout);
    const auto bd = bin->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT bf{};
    UINT64 bytes = 0;
    dev->GetCopyableFootprints(&bd, 0, 1, 0, &bf, nullptr, nullptr, &bytes);
    REQUIRE(bytes <= total);
    const uint8_t swatches[5][4] = {{0,0,0,10},{195,195,195,51},{230,230,230,93},{255,0,0,127},{255,255,255,201}};
    uint8_t* data = nullptr;
    REQUIRE(SUCCEEDED(up->Map(0, nullptr, reinterpret_cast<void**>(&data))));
    for (uint32_t yy=0; yy<H; ++yy) for (uint32_t xx=0; xx<W; ++xx)
        std::memcpy(data + bf.Offset + yy*bf.Footprint.RowPitch + 4*xx, swatches[xx/20], 4);
    up->Unmap(0, nullptr);
    REQUIRE(SUCCEEDED(l.alloc->Reset()));
    REQUIRE(SUCCEEDED(l.list->Reset(l.alloc.Get(), nullptr)));
    src.PlacedFootprint = bf; dst.pResource = bin.Get();
    l.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b = test::Transition(bin.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    l.list->ResourceBarrier(1, &b);
    REQUIRE(na::j2::RecordSharpeningForTests(dev, l.list.Get(), bin.Get(), bout.Get(), W, H, pivot, bounded));
    b = test::Transition(bout.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l.list->ResourceBarrier(1, &b);
    d2.PlacedFootprint = bf; s2.pResource = bout.Get();
    l.list->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr);
    REQUIRE(SUCCEEDED(l.list->Close()));
    d.queue->ExecuteCommandLists(1, lists);
    d.WaitIdle();
    REQUIRE(SUCCEEDED(rb->Map(0, nullptr, reinterpret_cast<void**>(&data))));
    const uint8_t* mid = data + bf.Offset + 8*bf.Footprint.RowPitch;
    const uint8_t* grey = mid + 4*30;
    const uint8_t* bright = mid + 4*50;
    CHECK(grey[0] > 195 && grey[0] < bright[0] && bright[0] > 230 && bright[0] < 255);
    CHECK(grey[0] == grey[1] && grey[1] == grey[2] && bright[0] == bright[1] && bright[1] == bright[2]);
    for (int i : {0,3,4}) CHECK(std::memcmp(mid + 4*(20*i+10), swatches[i], 4) == 0);
    for (int i = 0; i < 5; ++i) CHECK(mid[4*(20*i+10)+3] == swatches[i][3]);
    rb->Unmap(0, nullptr);
    REQUIRE(na::background::Stop(10000));
    if (native_dlss) na::observe::SetProcessExiting();
    return test::finish("j2_sharpen_test");
}
