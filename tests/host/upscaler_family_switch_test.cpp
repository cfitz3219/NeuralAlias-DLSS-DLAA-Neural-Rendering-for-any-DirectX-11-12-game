// DLSS | FSR 3.1 switched while frames keep coming, with no restart (dlss_backend.hpp SetUpscalerWanted;
// core/upscaler_choice.hpp). Real NVIDIA runtime and AMD's real FSR 3.1.6 files (fsr316\ beside this
// program), label gpu;nvidia.
//
// The question it answers: when the player picks the other family in More, does the picture come back
// from the other family on the same device, how many frames go without a rebuilt picture meanwhile, how
// long is the game's thread held, and does the same hold on the way back and three times over?
// Under each switch the fixture prints the switch's own log lines, so a switch that took long or was not
// made says which step it was: NVIDIA's runtime starting, the graphics card finishing the old family's
// frames, stopping the old family, starting the new one, or making its first feature.
//
// A frame loop like a game's: one full-size evaluation a frame (DLAA / FSR Native AA), submitted, then
// the next frame is recorded while the graphics card may still be working on the last one (the loop
// does NOT wait for the GPU between frames, so the switch has real unfinished work to wait for).
//
// Usage: upscaler_family_switch_test <data dir> [WxH]. SKIP (77) without an NVIDIA GPU or without AMD's files.
#include "test_support.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/dlss/dlss_backend.hpp"
#include "host_dx12/fsr316/backend.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {
using na::upscaler::Family;
constexpr uint64_t kView = 0x5157;

uint16_t Half(float f)
{
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t e = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    const uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return static_cast<uint16_t>(sign);
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | ((static_cast<uint32_t>(e) << 10) | (m >> 13)));
}
float HalfToFloat(uint16_t h)
{
    const uint32_t e = (h >> 10) & 31u, m = h & 1023u;
    const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : std::ldexp(static_cast<float>(m | 1024u), static_cast<int>(e) - 25);
    return (h & 0x8000u) ? -v : v;
}
float Halton(uint32_t i, uint32_t b)
{
    float f = 1.f, r = 0.f;
    while (i) { f /= static_cast<float>(b); r += f * static_cast<float>(i % b); i /= b; }
    return r;
}

struct Inputs { test::ComPtr<ID3D12Resource> color, depth, motion; };

// A still picture with detail at every scale (FP16 colour), constant depth, zero motion.
bool MakeInputs(test::Device& d, uint32_t w, uint32_t h, Inputs* out)
{
    ID3D12Device* dev = d.device.Get();
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    out->color = test::CreateTexture(dev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    out->depth = test::CreateTexture(dev, w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    out->motion = test::CreateTexture(dev, w, h, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    if (!out->color || !out->depth || !out->motion) return false;
    test::List l;
    if (!l.Create(dev)) return false;
    std::vector<test::ComPtr<ID3D12Resource>> uploads;
    ID3D12Resource* res[] = {out->color.Get(), out->depth.Get(), out->motion.Get()};
    for (int i = 0; i < 3; ++i) {
        auto desc = res[i]->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 bytes = 0;
        dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        auto up = test::CreateBuffer(dev, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!up) return false;
        uint8_t* p = nullptr;
        if (FAILED(up->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return false;
        for (uint32_t y = 0; y < h; ++y) {
            uint8_t* row = p + y * fp.Footprint.RowPitch;
            for (uint32_t x = 0; x < w; ++x) {
                if (i == 0) {
                    const double u = double(x) / w - .5, v = double(y) / h - .5;
                    const float c = static_cast<float>(.5 + .5 * std::cos(900.0 * (u * u + v * v)));
                    uint16_t* px = reinterpret_cast<uint16_t*>(row) + 4 * x;
                    px[0] = Half(c * 2.f); px[1] = Half(c); px[2] = Half(1.f - c); px[3] = Half(1.f);
                } else if (i == 1) {
                    reinterpret_cast<float*>(row)[x] = .5f;
                } else {
                    float* m = reinterpret_cast<float*>(row) + 2 * x;
                    m[0] = m[1] = 0.f;
                }
            }
        }
        up->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = up.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp;
        dst.pResource = res[i]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        l.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        auto b = test::Transition(res[i], D3D12_RESOURCE_STATE_COPY_DEST, read);
        l.list->ResourceBarrier(1, &b);
        uploads.push_back(up);
    }
    if (FAILED(l.list->Close())) return false;
    ID3D12CommandList* lists[] = {l.list.Get()};
    d.queue->ExecuteCommandLists(1, lists);
    d.WaitIdle();
    return true;
}

// The output's mean brightness (green) and how much it varies: a rebuilt picture of the rings is neither
// black nor flat.
bool Picture(test::Device& d, ID3D12Resource* out, double* mean, double* spread)
{
    auto desc = out->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 bytes = 0;
    d.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
    auto rb = test::CreateBuffer(d.device.Get(), bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    test::List l;
    if (!rb || !l.Create(d.device.Get())) return false;
    auto b = test::Transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = out; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    l.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b = test::Transition(out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    l.list->ResourceBarrier(1, &b);
    l.list->Close();
    ID3D12CommandList* lists[] = {l.list.Get()};
    d.queue->ExecuteCommandLists(1, lists);
    d.WaitIdle();
    uint8_t* p = nullptr;
    if (FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return false;
    double sum = 0, sum2 = 0;
    uint64_t n = 0;
    for (uint32_t y = 0; y < desc.Height; y += 4) {
        const uint16_t* row = reinterpret_cast<const uint16_t*>(p + y * fp.Footprint.RowPitch);
        for (uint32_t x = 0; x < desc.Width; x += 4) {
            const double g = HalfToFloat(row[4 * x + 1]);
            sum += g; sum2 += g * g; ++n;
        }
    }
    rb->Unmap(0, nullptr);
    *mean = sum / double(n);
    *spread = std::sqrt((std::max)(0.0, sum2 / double(n) - *mean * *mean));
    return true;
}

// Clears the output to black on the queue (so a picture seen later was written after this).
void Blank(test::Device& d, ID3D12Resource* out, uint32_t w, uint32_t h)
{
    auto black = test::CreateTexture(d.device.Get(), w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_FLAG_NONE);
    test::List l;
    if (!black || !l.Create(d.device.Get())) return;
    auto b = test::Transition(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    l.list->ResourceBarrier(1, &b);
    l.list->CopyResource(out, black.Get());
    b = test::Transition(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    l.list->ResourceBarrier(1, &b);
    l.list->Close();
    ID3D12CommandList* lists[] = {l.list.Get()};
    d.queue->ExecuteCommandLists(1, lists);
    d.WaitIdle();
}

// The switch's own log lines since the last call (category "upscaler"), printed under its result.
void PrintSwitchLog(bool print)
{
    for (const std::string& line : na::eventlog::Drain()) {
        const size_t at = line.find(" upscaler ");
        if (!print || at == std::string::npos) continue;
        std::string text = line.substr(at + 10);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        std::printf("      log: %s\n", text.c_str());
    }
}

bool g_held = false; // the test's stand-in for "Frame Generation still holds something"
bool g_withdraw = false;
bool Held()
{
    if (g_withdraw) {
        g_withdraw = false;
        // Change the choice after the new backend is ready and before commit.
        na::dlss::SetUpscalerWanted(na::upscaler::Family::Dlss);
    }
    return g_held;
}
} // namespace

int main(int argc, char** argv)
{
    test::Device d;
    if (!test::CreateDevice(d, false)) { std::printf("upscaler_family_switch_test: SKIP (no hardware D3D12 device)\n"); return test::kSkip; }
    bool nvidia = false, software = false;
    if (!na::fsr316::Card(d.device.Get(), &nvidia, &software) || !nvidia || software) { std::printf("upscaler_family_switch_test: SKIP (not NVIDIA)\n"); return test::kSkip; }
    if (!na::fsr316::Installed()) { std::printf("upscaler_family_switch_test: SKIP (AMD's FSR 3.1.6 files are not in fsr316\\ beside this program)\n"); return test::kSkip; }
    std::wstring data_dir = L".";
    if (argc > 1) { const std::string a = argv[1]; data_dir.assign(a.begin(), a.end()); CreateDirectoryW(data_dir.c_str(), nullptr); }
    uint32_t W = 2560, H = 1440;
    if (argc > 2) sscanf_s(argv[2], "%ux%u", &W, &H);

    na::dlss::SetUpscalerHoldProbe(&Held);
    na::dlss::SetUpscalerWanted(Family::Dlss);
    REQUIRE(na::dlss::EnsureOn(d.device.Get(), data_dir.c_str()) && na::dlss::GetCapabilities().available);
    CHECK(!na::dlss::UsingFsr316());
    {
        const auto menu = na::dlss::GetUpscalerMenu();
        std::printf("menu at start: offered=%d dlss_offered=%d fsr_offered=%d family=%s\n", menu.offered, menu.dlss_offered, menu.fsr_offered, na::upscaler::Name(menu.family));
        CHECK(menu.offered && menu.dlss_offered && menu.fsr_offered && menu.family == Family::Dlss);
    }

    Inputs in;
    REQUIRE(MakeInputs(d, W, H, &in));
    auto output = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    REQUIRE(output);
    // Several lists in turn, as a game has: a list is not recorded again while the GPU may still run it.
    constexpr int kLists = 4;
    test::List lists[kLists];
    test::ComPtr<ID3D12Fence> list_fence;
    REQUIRE(SUCCEEDED(d.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&list_fence))));
    uint64_t list_value[kLists] = {}, next_value = 0;
    for (auto& l : lists) { REQUIRE(l.Create(d.device.Get())); l.list->Close(); }
    const HANDLE list_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    uint32_t frame = 0, since_reset = 0;
    // One frame; returns whether a rebuilt picture was recorded, and our CPU time in *ms.
    const auto Frame = [&](double* ms) {
        test::List& l = lists[frame % kLists];
        if (list_fence->GetCompletedValue() < list_value[frame % kLists]) { // the game's own wait for an old list
            list_fence->SetEventOnCompletion(list_value[frame % kLists], list_event);
            WaitForSingleObject(list_event, 5000);
        }
        l.Reset();
        na::dlss::EvalDesc e{};
        e.color = in.color.Get(); e.depth = in.depth.Get(); e.motion = in.motion.Get(); e.output = output.Get();
        e.render_w = e.max_render_w = W; e.render_h = e.max_render_h = H; e.out_w = W; e.out_h = H;
        e.quality = na::dlss::Quality::DLAA;
        e.preset = 13; e.hdr = true; e.auto_exposure = true;
        e.view_id = kView;
        const uint32_t i = since_reset % 16 + 1;
        e.jitter_x = Halton(i, 2) - .5f; e.jitter_y = Halton(i, 3) - .5f;
        e.reset = since_reset == 0;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = na::dlss::Evaluate(l.list.Get(), e);
        *ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        l.list->Close();
        ID3D12CommandList* submit[] = {l.list.Get()};
        na::dlss::BeforeExecute(d.queue.Get(), 1, submit);
        d.queue->ExecuteCommandLists(1, submit);
        na::dlss::OnExecuted(d.queue.Get(), 1, submit);
        list_value[frame % kLists] = ++next_value;
        d.queue->Signal(list_fence.Get(), next_value);
        ++frame;
        since_reset = ok ? since_reset + 1 : 0;
        return ok;
    };
    const auto Run = [&](int n, double frame_ms) {
        int good = 0;
        for (int k = 0; k < n; ++k) {
            double ms = 0;
            const auto t0 = std::chrono::steady_clock::now();
            good += Frame(&ms) ? 1 : 0;
            const double used = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (used < frame_ms) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>((frame_ms - used) * 1000.0)));
        }
        return good;
    };
    int last_refused = 0;
    double last_longest = 0;
    // Asks for `to` and runs frames until it is in use (or 6 s pass). Says what the switch cost.
    const auto Switch = [&](Family to, double frame_ms, const char* label) {
        PrintSwitchLog(false); // lines from before this switch are not its story
        const auto asked = std::chrono::steady_clock::now();
        na::dlss::SetUpscalerWanted(to);
        CHECK(na::dlss::UpscalerSwitchPending());
        int refused = 0, frames = 0;
        double longest = 0;
        bool arrived = false;
        while (std::chrono::steady_clock::now() - asked < std::chrono::seconds(6)) {
            double ms = 0;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = Frame(&ms);
            ++frames;
            longest = (std::max)(longest, ms);
            if (!ok) ++refused;
            if (ok && !na::dlss::UpscalerSwitchPending() && (na::dlss::UsingFsr316() ? Family::Fsr : Family::Dlss) == to) { arrived = true; break; }
            if (!na::dlss::UpscalerSwitchPending() && (na::dlss::UsingFsr316() ? Family::Fsr : Family::Dlss) != to) break; // called off
            const double used = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (used < frame_ms) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>((frame_ms - used) * 1000.0)));
        }
        const double total = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - asked).count();
        std::printf("  %-34s %s after %.0f ms: %d frame(s) without a rebuilt picture, the frame that switched held the thread %.1f ms\n",
                    label, arrived ? "in use" : "NOT in use", total, refused, longest);
        PrintSwitchLog(true);
        last_refused = refused;
        last_longest = longest;
        return arrived;
    };
    const auto Seen = [&](const char* label) {
        d.WaitIdle();
        Blank(d, output.Get(), W, H);
        const int good = Run(12, 0.0);
        d.WaitIdle();
        double mean = 0, spread = 0;
        const bool read = Picture(d, output.Get(), &mean, &spread);
        std::printf("  %-34s %d of 12 frames rebuilt; picture mean %.3f spread %.3f (the rings: about 0.5 and 0.35; black would be 0 and 0)\n", label, good, mean, spread);
        CHECK(read && good == 12 && mean > 0.3 && mean < 0.7 && spread > 0.15);
    };

    for (const double frame_ms : {16.0, 4.0}) {
        std::printf("frames of %.0f ms, %ux%u FP16:\n", frame_ms, W, H);
        CHECK(Run(40, frame_ms) == 40);
        Seen("DLSS (DLAA) before");
        for (int round = 0; round < 3; ++round) {
            CHECK(Switch(Family::Fsr, frame_ms, "DLSS -> FSR 3.1"));
            CHECK(last_refused <= 3 && last_longest < 150.0);
            CHECK(na::dlss::UsingFsr316() && na::dlss::NvidiaProductsHeld());
            Seen("FSR 3.1 (Native AA)");
            CHECK(Switch(Family::Dlss, frame_ms, "FSR 3.1 -> DLSS"));
            // NVIDIA's runtime is kept started since DLSS was left, and DLSS's first feature is made ahead on a
            // thread of its own: what is left on the switching frame is attaching both (the `log:` lines say so).
            CHECK(last_refused <= 3 && last_longest < 400.0);
            CHECK(!na::dlss::UsingFsr316() && !na::dlss::NvidiaProductsHeld());
            Seen("DLSS (DLAA) again");
        }
    }

    {
        g_withdraw = true;
        na::dlss::SetUpscalerWanted(Family::Fsr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (g_withdraw && std::chrono::steady_clock::now() < deadline) {
            CHECK(Run(1, 8.0) == 1);
            CHECK(!na::dlss::UsingFsr316());
        }
        CHECK(!g_withdraw && !na::dlss::UpscalerSwitchPending());
        Seen("DLSS after last-moment withdrawal");
    }

    // Frame Generation (or Neural Rendering) still holds work made with the old family: the switch waits
    // while the old family keeps rebuilding every frame, and it is called off with the old family still working.
    {
        std::printf("held by Frame Generation:\n");
        g_held = true;
        const auto t0 = std::chrono::steady_clock::now();
        const bool arrived = Switch(Family::Fsr, 8.0, "DLSS -> FSR 3.1 while held");
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!arrived && !na::dlss::UsingFsr316() && !na::dlss::UpscalerSwitchPending());
        CHECK(last_refused == 0);
        CHECK(ms >= double(na::dlss::kUpscalerSwitchGiveUpMs) - 50.0 && ms < double(na::dlss::kUpscalerSwitchGiveUpMs) + 1500.0);
        Seen("DLSS (DLAA) after the call-off");
        // Let go a moment after the ask: the switch is made then.
        g_held = true;
        na::dlss::SetUpscalerWanted(Family::Fsr);
        CHECK(Run(20, 8.0) == 20 && na::dlss::UpscalerSwitchPending()); // DLSS keeps rebuilding the picture while it waits
        g_held = false;
        CHECK(Switch(Family::Fsr, 8.0, "DLSS -> FSR 3.1 once let go"));
        Seen("FSR 3.1 (Native AA)");
    }
    d.WaitIdle();
    na::dlss::Shutdown();
    CloseHandle(list_event);
    std::printf("%s\n", test::g_failures ? "FAILED" : "PASSED");
    return test::g_failures ? 1 : 0;
}
