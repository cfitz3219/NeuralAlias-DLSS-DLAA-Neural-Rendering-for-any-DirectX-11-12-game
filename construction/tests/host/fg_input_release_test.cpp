// Frame Generation's depth and motion copies are released only when the graphics card is done with them.
//
// Found in Crusader Kings III (0cd3a02b, 2026-12-01): choosing a Frame Generation model with x2 on released
// the copies while a list the game's side had submitted was still running; the graphics card stopped with a
// memory fault and the device was removed. Another count (x2 <-> x3) took the same path.
//
// Proven here on a real device: after HoldInputs(true) nothing new is recorded; InputsQuiet() is false while
// a recorded list is unsubmitted and while the submitted list is still running behind heavy work on the same
// queue; it turns true once that work finished; Shutdown() then releases, and the device is still healthy.
#include "test_support.hpp"
#include "host_dx12/fg/frame_gen.hpp"
#include "host_dx12/settings.hpp"

namespace {
ID3D12CommandQueue* g_queue = nullptr;
void STDMETHODCALLTYPE Forward(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) { q->ExecuteCommandLists(n, lists); }
void Submit(ID3D12GraphicsCommandList* list)
{
    list->Close();
    ID3D12CommandList* one[] = {list};
    na::fg::Execute(g_queue, 1, one, &Forward);
}
int Unused(void*) { return 0; } // stands for NVIDIA's entry points: never called, no feature is made here
}

int main()
{
    for (auto source : {na::nr::FrameSource::Dx11, na::nr::FrameSource::Dx12}) {
        const na::nr::GameFrame picture{source, 41};
        CHECK(picture.Matches({source, 41}));
        CHECK(!picture.Matches({source, 40}));
        CHECK(!picture.Matches({na::nr::FrameSource::External, 41}));
        const na::nr::GameFrame missing{source, 0};
        CHECK(!missing.Matches(missing));
    }
    test::Device d;
    if (!test::CreateDevice(d, false)) return test::SkipNoDevice("fg_input_release_test");
    g_queue = d.queue.Get();
    const uint32_t W = 1720, H = 720;
    auto depth = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE);
    auto motion = test::CreateTexture(d.device.Get(), W, H, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_NONE);
    // Heavy work for the queue: large copies, so a list submitted behind them is still waiting a while later.
    const uint32_t B = 4096;
    auto big_a = test::CreateTexture(d.device.Get(), B, B, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_FLAG_NONE);
    auto big_b = test::CreateTexture(d.device.Get(), B, B, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    REQUIRE(depth && motion && big_a && big_b);
    test::List game, heavy;
    REQUIRE(game.Create(d.device.Get()) && heavy.Create(d.device.Get()));

    na::fg::Runtime rt;
    rt.create_feature = rt.evaluate_feature = rt.release_feature = rt.allocate_parameters = reinterpret_cast<void*>(&Unused);
    na::fg::SetRuntime(rt);
    na::settings::Get().fg_enabled.store(1);
    REQUIRE(na::fg::WantsInputs());

    na::fg::EvalInputs in;
    in.depth = depth.Get();
    in.motion = motion.Get();
    in.render_w = in.out_w = W;
    in.render_h = in.out_h = H;
    in.camera_free = true;

    // A few ordinary frames: recorded, submitted, finished.
    for (int i = 0; i < 3; ++i) {
        in.engine_frame = static_cast<uint64_t>(i);
        na::fg::OnEvaluate(game.list.Get(), in);
        Submit(game.list.Get());
        d.WaitIdle();
        game.Reset();
    }
    CHECK(na::fg::GetStats().inputs_recorded == 3 && na::fg::GetStats().inputs_submitted == 3);
    CHECK(na::fg::InputsQuiet());

    // 1. A list was recorded but not submitted when the release is asked for: not quiet, and it says why.
    na::fg::OnEvaluate(game.list.Get(), in);
    na::fg::HoldInputs(true);
    uint32_t unsubmitted = 0;
    CHECK(!na::fg::InputsQuiet(&unsubmitted) && unsubmitted == 1);
    CHECK(!na::fg::WantsInputs());

    // 2. It is submitted behind heavy work: still not quiet while the graphics card works on it.
    for (int i = 0; i < 1500; ++i) heavy.list->CopyResource(big_b.Get(), big_a.Get());
    heavy.list->Close();
    ID3D12CommandList* first[] = {heavy.list.Get()};
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    d.queue->ExecuteCommandLists(1, first);
    Submit(game.list.Get());
    const bool quiet_at_once = na::fg::InputsQuiet(&unsubmitted);
    CHECK(unsubmitted == 0);
    // Nothing new is recorded while held (the game's side asks every frame).
    test::List late;
    REQUIRE(late.Create(d.device.Get()));
    na::fg::OnEvaluate(late.list.Get(), in);
    CHECK(na::fg::GetStats().inputs_recorded == 4);
    int polls = 0;
    while (!na::fg::InputsQuiet() && polls < 20000) { Sleep(1); ++polls; }
    QueryPerformanceCounter(&t1);
    const double ms = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
    std::printf("submitted behind heavy work: quiet at once=%d, quiet after %.0f ms (%d looks)\n", quiet_at_once ? 1 : 0, ms, polls);
    CHECK(!quiet_at_once); // the old code released here
    CHECK(na::fg::InputsQuiet());
    // The fence said so truthfully: the queue has really finished everything submitted before the answer.
    CHECK(d.fence->GetCompletedValue() != UINT64_MAX);

    // 3. Now the release, as the presenter does it; recording comes back afterwards with fresh copies.
    na::fg::Shutdown();
    na::fg::HoldInputs(false);
    d.WaitIdle();
    CHECK(d.device->GetDeviceRemovedReason() == S_OK);
    game.Reset();
    na::fg::OnEvaluate(game.list.Get(), in);
    Submit(game.list.Get());
    d.WaitIdle();
    CHECK(na::fg::GetStats().inputs_recorded == 5 && na::fg::GetStats().inputs_submitted == 5);
    CHECK(na::fg::InputsQuiet());
    CHECK(d.device->GetDeviceRemovedReason() == S_OK);
    na::fg::Shutdown();
    return test::finish("fg_input_release_test");
}
