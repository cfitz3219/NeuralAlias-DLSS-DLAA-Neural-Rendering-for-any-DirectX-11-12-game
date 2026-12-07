// Reconstructed 2026-10 (C3). Mirrors WORKLOG-ROUTE-A A16/A20: the in-game
// overlay attached to a real window + swap chain in this process. Uses WARP
// for both the overlay's vtable-reading dummy device (NEURALALIAS_TEST_WARP)
// and the "game" device, so the hooked vtables are the ones the game uses.
//   - Start succeeds; presents route through the hooks (presents_seen grows);
//   - lazy init happens on the first game Present, the DIRECT queue is captured
//     from ExecuteCommandLists;
//   - nothing is drawn while closed; Home opens it, frames render, Home closes;
//   - while open, mouse/keyboard messages are consumed (not passed to the game WndProc);
//   - ResizeBuffers survives; Stop() tears down cleanly.
#include "test_support.hpp"
#include "host_dx12/hooking/vtable_hook.hpp"
#include "host_dx12/overlay/overlay.hpp"
#include "host_dx12/overlay/present_queues.hpp"
#include "host_dx12/overlay/route_a_panel.hpp"
#include "host_dx12/overlay/menu.hpp"
#include "host_dx12/settings.hpp"
#include "host_dx12/nr/fg_states.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/observe/producers.hpp"
#include <filesystem>
#include <vector>

#include <atomic>
#include <thread>

namespace na::overlay {
long ReadNativeBufferForTests(IDXGISwapChain*,unsigned,REFIID,void**);
void BoundaryPresentForTests(IDXGISwapChain*,IDXGISwapChain*,ID3D12CommandQueue*);
void BoundaryResizeForTests(IDXGISwapChain*);
void BoundaryReleaseForTests(IDXGISwapChain*);
}

namespace {
// Different COM layout, like a Streamline game-facing wrapper. Calling a
// native DXGI trampoline with this pointer is invalid even though QI succeeds.
struct ChainWrapper {
    void** vtable;
    unsigned refs=1,indices=0,buffers=0;
    IDXGISwapChain3* inner=nullptr;
    unsigned char padding[512]{};
    void* methods[40]{};
    static HRESULT STDMETHODCALLTYPE Query(ChainWrapper* self,REFIID iid,void** out){
        if(!out)return E_POINTER;*out=nullptr;
        if(iid!=__uuidof(IUnknown)&&iid!=__uuidof(IDXGISwapChain)&&iid!=__uuidof(IDXGISwapChain3))return E_NOINTERFACE;
        *out=self;++self->refs;return S_OK;
    }
    static ULONG STDMETHODCALLTYPE Add(ChainWrapper* self){return ++self->refs;}
    static ULONG STDMETHODCALLTYPE Release(ChainWrapper* self){return --self->refs;}
    static UINT STDMETHODCALLTYPE Index(ChainWrapper* self){++self->indices;return self->inner->GetCurrentBackBufferIndex();}
    static HRESULT STDMETHODCALLTYPE Buffer(ChainWrapper* self,UINT index,REFIID iid,void** out){++self->buffers;return self->inner->GetBuffer(index,iid,out);}
    static HRESULT STDMETHODCALLTYPE Device(ChainWrapper* self,REFIID iid,void** out){return self->inner->GetDevice(iid,out);}
    static HRESULT STDMETHODCALLTYPE Desc(ChainWrapper* self,DXGI_SWAP_CHAIN_DESC* out){return self->inner->GetDesc(out);}
    explicit ChainWrapper(IDXGISwapChain3* chain):vtable(methods),inner(chain){
        methods[0]=reinterpret_cast<void*>(&Query);methods[1]=reinterpret_cast<void*>(&Add);methods[2]=reinterpret_cast<void*>(&Release);
        methods[7]=reinterpret_cast<void*>(&Device);methods[12]=reinterpret_cast<void*>(&Desc);
        methods[9]=reinterpret_cast<void*>(&Buffer);methods[36]=reinterpret_cast<void*>(&Index);
    }
    IDXGISwapChain* chain(){return reinterpret_cast<IDXGISwapChain*>(this);}
};
std::atomic<uint32_t> g_game_mouse{0}, g_game_keys{0};
std::atomic<unsigned> g_resized_events{0},g_resized_wrong{0};
void __cdecl resize_sink(const na_event_batch* batch,void*) {
    const auto* bytes=reinterpret_cast<const uint8_t*>(batch)+batch->header_bytes;
    for(uint32_t at=0;at<batch->payload_bytes;){
        const auto* head=reinterpret_cast<const na_event_header*>(bytes+at);
        if(head->size_bytes<sizeof(*head)||head->size_bytes>batch->payload_bytes-at)break;
        if(head->kind==NA_EV_SWAPCHAIN_RESIZED && head->size_bytes>=sizeof(na_ev_swapchain_resized)){
            const auto* e=reinterpret_cast<const na_ev_swapchain_resized*>(head);
            ++g_resized_events;if(e->hresult<0 || e->width!=800 || e->height!=450)++g_resized_wrong;
        }
        at+=head->size_bytes;
    }
}
LRESULT CALLBACK GameWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_MOUSEMOVE || m == WM_LBUTTONDOWN) g_game_mouse.fetch_add(1);
    if (m == WM_KEYDOWN && w != VK_HOME) g_game_keys.fetch_add(1);
    return DefWindowProcW(h, m, w, l);
}
void Pump() { MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); } }
} // namespace

int main(int argc, char** argv)
{
    const bool compact_image = argc >= 3 && !strcmp(argv[1], "--save-compact-menu");
    const char* image_path = argc >= 3 && (compact_image || !strcmp(argv[1], "--save-menu")) ? argv[2] : nullptr;
    const bool hardware = argc > 1 && !strcmp(argv[1], "--hardware");
    const bool boundary=argc>2 && !strcmp(argv[2],"--boundary");
    const bool busy_install=argc>2 && !strcmp(argv[2],"--busy-install");
    const bool late_queue = argc > 2 && !strcmp(argv[2], "--late-queue");
    const bool cursor_state=argc>2 && !strcmp(argv[2],"--cursor-state");
    SetEnvironmentVariableW(L"NEURALALIAS_TEST_WARP", hardware ? nullptr : L"1");
    wchar_t temp[MAX_PATH]{}, ini[MAX_PATH]{}, scope[64]{};
    GetTempPathW(MAX_PATH, temp);
    swprintf_s(ini,L"%sNA-overlay-test-%lu.ini",temp,GetCurrentProcessId());
    swprintf_s(scope,L"OverlayTest-%lu",GetCurrentProcessId());
    WritePrivateProfileStringW(L"settings",L"scope",scope,ini);
    WritePrivateProfileStringW(L"dlss",L"enabled",L"0",ini);
    WritePrivateProfileStringW(L"dlss",L"mode",L"4",ini);
    WritePrivateProfileStringW(L"fg",L"preset",L"3",ini);
    na::settings::SetIniPath(ini); na::settings::Load();
    test::Device d;
    // The game device must be WARP too (vtables are per driver).
    if (hardware) {
        if (!test::CreateDevice(d, false)) return test::SkipNoDevice("overlay_hardware_test");
    } else {
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&d.factory)))) return test::SkipNoDevice("overlay_test");
        test::ComPtr<IDXGIAdapter> warp;
        if (FAILED(d.factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d.device))))
            return test::SkipNoDevice("overlay_test");
        D3D12_COMMAND_QUEUE_DESC q{}; q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&q, IID_PPV_ARGS(&d.queue))));
        REQUIRE(SUCCEEDED(d.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.fence))));
        d.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    REQUIRE(na::hooking::Initialize());
    if (image_path) {
        na::j2::SetEnabled(true);
        na::overlay::RegisterLiveDlaaMenu();
        if (argc > 3) {
            for (auto page : na::menu::kPages)
                if (!strcmp(na::menu::PageName(page), argv[3])) na::menu::SetCurrentPage(page);
        }
    } else {
        na::overlay::RegisterRouteAMenu();
    }
    if(!late_queue) {
        std::atomic<bool> held{false};std::thread competitor;
        if(busy_install)competitor=std::thread([&]{
            const bool acquired=na::hooking::BeginInstall();held.store(acquired);
            if(acquired){Sleep(2000);na::hooking::AbandonInstall();}
        });
        if(busy_install)while(!held.load())Sleep(1);
        const bool started=na::overlay::Start("TEST",nullptr);
        if(competitor.joinable())competitor.join();
        REQUIRE(started);
    }

    WNDCLASSW wc{}; wc.lpfnWndProc = GameWndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"NeuralAliasOverlayTestGame";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"overlay_test", WS_OVERLAPPEDWINDOW, 100, 100, image_path ? (compact_image ? 650 : 1440) : 640, image_path ? (compact_image ? 1080 : 900) : 360, nullptr, nullptr, wc.hInstance, nullptr);
    REQUIRE(hwnd != nullptr);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = 640; sd.Height = 360; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    test::ComPtr<IDXGISwapChain1> sc1;
    REQUIRE(SUCCEEDED(d.factory->CreateSwapChainForHwnd(d.queue.Get(), hwnd, &sd, nullptr, nullptr, &sc1)));
    test::ComPtr<IDXGISwapChain3> sc;
    REQUIRE(SUCCEEDED(sc1.As(&sc)));

    if(late_queue) REQUIRE(na::overlay::Start("TEST", nullptr));
    const bool observe_resize=!boundary&&!late_queue&&!busy_install&&!cursor_state;
    if(observe_resize){
        REQUIRE(na::observe::InstallProducers(d.device.Get(),d.queue.Get(),false));
        na_observe_config config{};config.size_bytes=sizeof(config);
        REQUIRE(na_observe_start(&config,&resize_sink,nullptr)==NA_OK);
    }
    test::ComPtr<ID3D12CommandQueue> unrelated;
    test::List unrelated_list;
    if(late_queue || boundary){
        D3D12_COMMAND_QUEUE_DESC q{};
        REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&q,IID_PPV_ARGS(&unrelated))));
        REQUIRE(unrelated_list.Create(d.device.Get())); REQUIRE(SUCCEEDED(unrelated_list.list->Close()));
    }

    // This production queue-lookup call previously passed the wrapper directly
    // to the native GetCurrentBackBufferIndex trampoline and crashed at startup.
    ChainWrapper wrapped(sc.Get());
    auto* absent=na::overlay::AcquirePresentQueue(wrapped.chain());
    CHECK(absent==nullptr);if(absent)absent->Release();
    CHECK(wrapped.indices==1 && wrapped.refs==1);
    {
        test::ComPtr<ID3D12Resource> wrappedBuffer,plainBuffer;
        const auto index=sc->GetCurrentBackBufferIndex();
        CHECK(SUCCEEDED(na::overlay::ReadNativeBufferForTests(wrapped.chain(),index,IID_PPV_ARGS(&wrappedBuffer))));
        CHECK(SUCCEEDED(sc->GetBuffer(index,IID_PPV_ARGS(&plainBuffer))));
        CHECK(wrappedBuffer.Get()==plainBuffer.Get() && wrapped.buffers==1 && wrapped.refs==1);
    }

    // Native-FG-like topology: a game-facing wrapper exposes the game's
    // buffer on queue A, while Present forwards to a DIFFERENT chain/queue B.
    // Invoke the production boundary callback, then real hooked native Presents
    // (including extra generated ones). No ResourceBarrier inference is needed.
    HWND nativeWindow=nullptr;test::ComPtr<IDXGISwapChain1> nativeChain;
    if(boundary){
        nativeWindow=CreateWindowExW(0,wc.lpszClassName,L"native presentation test",WS_OVERLAPPEDWINDOW,
            120,120,640,360,nullptr,nullptr,wc.hInstance,nullptr);
        REQUIRE(nativeWindow);
        REQUIRE(SUCCEEDED(d.factory->CreateSwapChainForHwnd(unrelated.Get(),nativeWindow,&sd,nullptr,nullptr,&nativeChain)));
        const auto before=na::overlay::GetStats().presents_seen;
        na::overlay::BoundaryPresentForTests(wrapped.chain(),nativeChain.Get(),nullptr);
        CHECK(na::overlay::GetStats().presents_seen==before); // unknown queue isn't guessed
    }

    // Discarded, split, and read-only recordings cannot establish a writer.
    {
        auto watched=test::CreateTexture(d.device.Get(),16,16,DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        REQUIRE(watched);test::List pending;REQUIRE(pending.Create(d.device.Get()));
        auto get=[&](){test::ComPtr<ID3D12CommandQueue> q;q.Attach(na::nr::states::WatchPresentBuffer(watched.Get()));return q;};
        CHECK(!get());ID3D12CommandList* lists[]={pending.list.Get()};
        auto barrier=test::Transition(watched.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PRESENT);
        na::nr::states::Observe(pending.list.Get(),1,&barrier);CHECK(!get());
        na::nr::states::Reset(pending.list.Get());
        na::nr::states::Submitted(d.queue.Get(),1,lists);CHECK(!get());
        barrier.Flags=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
        na::nr::states::Observe(pending.list.Get(),1,&barrier);
        na::nr::states::Submitted(d.queue.Get(),1,lists);CHECK(!get());
        na::nr::states::Reset(pending.list.Get());barrier.Flags=D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;
        na::nr::states::Observe(pending.list.Get(),1,&barrier);
        na::nr::states::Submitted(d.queue.Get(),1,lists);CHECK(!get());
        // Only diagnostic observations above: never submit invalid artificial barriers.
    }

    // One "game frame": clear the back buffer on the game's DIRECT queue, present.
    test::List l; REQUIRE(l.Create(d.device.Get())); l.list->Close();
    auto frame = [&]() {
        test::ComPtr<ID3D12Resource> bb;
        sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb));
        l.Reset();
        auto b0 = test::Transition(bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        auto b1 = test::Transition(bb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        if(!boundary){l.list->ResourceBarrier(1, &b0);l.list->ResourceBarrier(1, &b1);}
        l.list->Close();
        ID3D12CommandList* lists[] = {l.list.Get()};
        d.queue->ExecuteCommandLists(1, lists);
        if(late_queue){ID3D12CommandList* other[]={unrelated_list.list.Get()};unrelated->ExecuteCommandLists(1,other);}
        HRESULT hr=S_OK;
        if(boundary){
            const auto count=na::overlay::GetStats().presents_seen;
            na::overlay::BoundaryPresentForTests(wrapped.chain(),nativeChain.Get(),d.queue.Get());
            CHECK(na::overlay::GetStats().presents_seen==count+1);
            hr=nativeChain->Present(0,0);
            CHECK(SUCCEEDED(nativeChain->Present(0,0))); // generated Present
            CHECK(SUCCEEDED(nativeChain->Present(0,DXGI_PRESENT_TEST)));
            CHECK(na::overlay::GetStats().presents_seen==count+1); // no native double-draw
        }else hr = sc->Present(0, 0);
        d.WaitIdle();
        Pump();
        return hr;
    };

    for (int i = 0; i < 5; ++i) CHECK(SUCCEEDED(frame()));
    auto s = na::overlay::GetStats();
    CHECK(s.presents_seen >= 5);
    CHECK(s.initialized == 1);
    CHECK(s.have_queue == 1);
    CHECK(s.open == 0);
    const uint64_t closed_rendered = s.frames_rendered;
    for (int i = 0; i < 3; ++i) frame();
    CHECK(na::overlay::GetStats().frames_rendered == closed_rendered); // draws nothing while closed

    const int cursor_count_before=ShowCursor(TRUE);ShowCursor(FALSE);
    // Home opens the menu (first press, not auto-repeat).
    SendMessageW(hwnd, WM_KEYDOWN, VK_HOME, 1);
    for (int i = 0; i < 4; ++i) frame();
    s = na::overlay::GetStats();
    CHECK(s.open == 1);
    CHECK(s.frames_rendered > closed_rendered);
    {   // The Loupe and Split screen stay out of the menu until Ctrl+Delete+Home; the same keys put them away.
        CHECK(s.picture_tools == 0);
        BYTE held[256]{}; held[VK_CONTROL] = 0x80; held[VK_DELETE] = 0x80;
        REQUIRE(SetKeyboardState(held));
        SendMessageW(hwnd, WM_KEYDOWN, VK_HOME, 1); frame();
        CHECK(na::overlay::GetStats().picture_tools == 1);
        CHECK(na::overlay::GetStats().open == 1); // the key combination leaves the menu as it is
        SendMessageW(hwnd, WM_KEYDOWN, VK_HOME, 1); frame();
        CHECK(na::overlay::GetStats().picture_tools == 0);
        CHECK(na::overlay::GetStats().open == 1);
        BYTE none[256]{};
        REQUIRE(SetKeyboardState(none));
    }

    HCURSOR waiting=LoadCursorW(nullptr,IDC_WAIT),arrow=LoadCursorW(nullptr,IDC_ARROW);
    REQUIRE(waiting && arrow);SetCursor(waiting);CHECK(GetCursor()==arrow);
    CHECK(na::overlay::GetStats().input_hooks==8);
    if(cursor_state){
        const auto game_cursor=LoadCursorW(nullptr,IDC_IBEAM);REQUIRE(game_cursor);
        SetCursor(game_cursor); // game request must survive the overlay's arrow
        int hides=0;do{++hides;}while(ShowCursor(FALSE)>=0 && hides<64);
        std::thread render([&]{frame();});render.join();Pump(); // a distinct Present thread
        CHECK(GetCursor()!=nullptr); // backend must not leave the OS shape null
        SendMessageW(hwnd,WM_KEYDOWN,VK_HOME,1);
        CHECK(GetCursor()==game_cursor); // no mouse move/WM_SETCURSOR is required
        frame();
        while(hides-->0)ShowCursor(TRUE);
        SendMessageW(hwnd,WM_KEYDOWN,VK_HOME,1);frame();
        using CursorFn=HCURSOR(WINAPI*)(HCURSOR);
        auto original=reinterpret_cast<CursorFn>(na::hooking::OriginalFor(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"),"SetCursor"))));
        REQUIRE(original);original(LoadCursorW(nullptr,IDC_APPSTARTING));
        std::thread next_render([&]{frame();});next_render.join();Pump();
        CHECK(GetCursor()==arrow); // a cached backend shape is not enough
        for(int cycle=0;cycle<3;++cycle){
            SetCursor(game_cursor);SendMessageW(hwnd,WM_KEYDOWN,VK_HOME,1);
            CHECK(GetCursor()==game_cursor); // restore without waiting for Present
            // Rapid reopen with an older refresh still queued: no extra ShowCursor increment.
            SendMessageW(hwnd,WM_KEYDOWN,VK_HOME,1);frame();
        }
        SetCursor(nullptr);SendMessageW(hwnd,WM_KEYDOWN,VK_HOME,1);
        CHECK(GetCursor()==nullptr); // preserve an intentionally game-drawn cursor too
        SetCursor(game_cursor);SendMessageW(hwnd,WM_KEYDOWN,VK_HOME,1);frame();
    }
    if(late_queue){
        CHECK(d.device->GetDeviceRemovedReason()==S_OK);
        CHECK(na::overlay::GetStats().present_queue==reinterpret_cast<uintptr_t>(d.queue.Get()));
        if(FAILED(d.device->GetDeviceRemovedReason()))return test::finish("overlay_late_queue_repro");
    }

    // A two-image swapchain must not restrict ImGui to two in-flight draws.
    // Exercise the normal draw routine without DXGI Present's own throttling.
    auto menu_target=test::CreateTexture(d.device.Get(),640,360,DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    test::ComPtr<ID3D12Fence> menu_gate;
    REQUIRE(menu_target && SUCCEEDED(d.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&menu_gate))));
    d.WaitIdle();
    REQUIRE(SUCCEEDED(d.queue->Wait(menu_gate.Get(),1)));
    const auto before_backlog=na::overlay::GetStats().frames_rendered;
    const auto before_busy=na::overlay::GetStats().menu_busy_skips;
    for(int i=0;i<8;++i) na::overlay::DrawMenuForTests(d.queue.Get(),menu_target.Get());
    CHECK(na::overlay::GetStats().frames_rendered==before_backlog+8);
    na::overlay::DrawMenuForTests(d.queue.Get(),menu_target.Get());
    CHECK(na::overlay::GetStats().frames_rendered==before_backlog+8); // never overwrite a busy slot
    CHECK(na::overlay::GetStats().menu_busy_skips==before_busy+1);
    REQUIRE(SUCCEEDED(menu_gate->Signal(1))); d.WaitIdle();
    na::overlay::DrawMenuForTests(d.queue.Get(),menu_target.Get()); d.WaitIdle();
    CHECK(na::overlay::GetStats().frames_rendered==before_backlog+9);
    REQUIRE(d.device->GetDeviceRemovedReason()==S_OK);

    // Real menu pixels must fill the same relative client area even when the
    // backbuffer is larger than the HWND. Test readback waits are test-only.
    {
        RECT client{};REQUIRE(GetClientRect(hwnd,&client));
        const UINT w=UINT(client.right)*2,h=UINT(client.bottom)*2;
        auto big=test::CreateTexture(d.device.Get(),w,h,DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);REQUIRE(big);
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1};
        test::ComPtr<ID3D12DescriptorHeap> rh;REQUIRE(SUCCEEDED(d.device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&rh))));
        const auto rtv=rh->GetCPUDescriptorHandleForHeapStart();d.device->CreateRenderTargetView(big.Get(),nullptr,rtv);
        test::List copy;REQUIRE(copy.Create(d.device.Get()));
        auto barrier=test::Transition(big.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET);
        copy.list->ResourceBarrier(1,&barrier);const float black[4]{};copy.list->ClearRenderTargetView(rtv,black,0,nullptr);
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);copy.list->ResourceBarrier(1,&barrier);
        REQUIRE(SUCCEEDED(copy.list->Close()));ID3D12CommandList* ls[]{copy.list.Get()};d.queue->ExecuteCommandLists(1,ls);d.WaitIdle();
        const auto scaled_before=na::overlay::GetStats().frames_rendered;
        na::overlay::DrawMenuForTests(d.queue.Get(),big.Get());d.WaitIdle();
        CHECK(na::overlay::GetStats().frames_rendered==scaled_before+1);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT64 bytes=0;const auto td=big->GetDesc();
        d.device->GetCopyableFootprints(&td,0,1,0,&fp,nullptr,nullptr,&bytes);
        auto rb=test::CreateBuffer(d.device.Get(),bytes,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);REQUIRE(rb);
        copy.Reset();barrier=test::Transition(big.Get(),D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_SOURCE);copy.list->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=big.Get();src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource=rb.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=fp;
        copy.list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);REQUIRE(SUCCEEDED(copy.list->Close()));d.queue->ExecuteCommandLists(1,ls);d.WaitIdle();
        uint8_t* pixels=nullptr;REQUIRE(SUCCEEDED(rb->Map(0,nullptr,reinterpret_cast<void**>(&pixels))));
        const auto* p=pixels+fp.Offset+(h/2)*fp.Footprint.RowPitch+(w*2/3)*4;
        UINT last_x=0,last_y=0;uint64_t visible_pixels=0;
        for(UINT y=0;y<h;++y)for(UINT x=0;x<w;++x){const auto* q=pixels+fp.Offset+y*fp.Footprint.RowPitch+x*4;
            if(q[0]>8||q[1]>8||q[2]>8){++visible_pixels;last_x=(std::max)(last_x,x);last_y=(std::max)(last_y,y);}}
        std::printf("scaled overlay %ux%u visible=%llu bounds=%u,%u sample=%u,%u,%u\n",w,h,(unsigned long long)visible_pixels,last_x,last_y,p[0],p[1],p[2]);
        CHECK(p[0]>8 || p[1]>8 || p[2]>8); // old unscaled viewport leaves this pixel black
        if (image_path) {
            FILE* output = nullptr;
            REQUIRE(fopen_s(&output, image_path, "wb") == 0 && output);
            std::fprintf(output, "P6\n%u %u\n255\n", w, h);
            std::vector<unsigned char> row(w * 3);
            for (UINT y = 0; y < h; ++y) {
                const auto* source = pixels + fp.Offset + y * fp.Footprint.RowPitch;
                for (UINT x = 0; x < w; ++x) std::memcpy(&row[x * 3], source + x * 4, 3);
                REQUIRE(std::fwrite(row.data(), 1, row.size(), output) == row.size());
            }
            REQUIRE(std::fclose(output) == 0);
        }
        rb->Unmap(0,nullptr);
    }

    // A later independent queue must not retire an older blocked draw.
    {
        test::ComPtr<ID3D12CommandQueue> fast;
        D3D12_COMMAND_QUEUE_DESC fastDesc{};fastDesc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
        REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&fastDesc,IID_PPV_ARGS(&fast))));
        auto other=test::CreateTexture(d.device.Get(),640,360,DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        test::ComPtr<ID3D12Fence> completed;
        REQUIRE(other && SUCCEEDED(d.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&completed))));
        REQUIRE(SUCCEEDED(d.queue->Wait(menu_gate.Get(),2)));
        const auto count0=na::overlay::GetStats().frames_rendered;
        na::overlay::DrawMenuForTests(d.queue.Get(),menu_target.Get());
        for(int j=0;j<7;++j)na::overlay::DrawMenuForTests(fast.Get(),other.Get());
        REQUIRE(SUCCEEDED(fast->Signal(completed.Get(),1)));
        auto wait=test::WaitFence(completed.Get(),1,d.event,5000);
        if(wait!=test::WaitResult::Ok){menu_gate->Signal(2);return 2;}
        const auto beforeReuse=na::overlay::GetStats().frames_rendered;
        CHECK(beforeReuse==count0+8);
        na::overlay::DrawMenuForTests(fast.Get(),other.Get());
        const auto afterReuse=na::overlay::GetStats().frames_rendered;
        CHECK(afterReuse==beforeReuse); // blocked draw's allocator must not be reused
        REQUIRE(SUCCEEDED(menu_gate->Signal(2)));d.WaitIdle();
        REQUIRE(SUCCEEDED(fast->Signal(completed.Get(),2)));
        REQUIRE(test::WaitFence(completed.Get(),2,d.event,5000)==test::WaitResult::Ok);
        na::overlay::DrawMenuForTests(fast.Get(),other.Get());
        CHECK(na::overlay::GetStats().frames_rendered==beforeReuse+1);
        REQUIRE(SUCCEEDED(fast->Signal(completed.Get(),3)));
        REQUIRE(test::WaitFence(completed.Get(),3,d.event,5000)==test::WaitResult::Ok);
    }

    // While open the game receives no mouse/keyboard input.
    const uint32_t mouse_before = g_game_mouse.load(), keys_before = g_game_keys.load();
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(50, 60));
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(50, 60));
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 1);
    frame();
    CHECK(g_game_mouse.load() == mouse_before);
    CHECK(g_game_keys.load() == keys_before);

    // Home again closes it and input flows to the game again.
    SendMessageW(hwnd, WM_KEYDOWN, VK_HOME, 1);
    frame();
    CHECK(na::overlay::GetStats().open == 0);
    SetCursor(waiting);CHECK(GetCursor()==waiting);SetCursor(arrow);
    const int cursor_count_after=ShowCursor(TRUE);ShowCursor(FALSE);
    CHECK(cursor_count_after==cursor_count_before);
    SendMessageW(hwnd, WM_KEYDOWN, 'W', 1);
    CHECK(g_game_keys.load() == keys_before + 1);

    // Resize survives.
    d.WaitIdle();
    if(boundary)na::overlay::BoundaryResizeForTests(wrapped.chain());
    CHECK(SUCCEEDED(sc->ResizeBuffers(0, 800, 450, DXGI_FORMAT_UNKNOWN, 0)));
    for (int i = 0; i < 3; ++i) CHECK(SUCCEEDED(frame()));
    CHECK(na::overlay::GetStats().presents_seen >= s.presents_seen + 4);

    // A native FG transition may reassign the same chain to another queue.
    // Exercise the real ResizeBuffers1 hook, not just creation or last-submit.
    test::ComPtr<ID3D12CommandQueue> replacement;
    D3D12_COMMAND_QUEUE_DESC qd{};qd.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    REQUIRE(SUCCEEDED(d.device->CreateCommandQueue(&qd,IID_PPV_ARGS(&replacement))));
    IUnknown* queues[]={replacement.Get(),replacement.Get()};UINT masks[]={1,1};
    na::overlay::PresentQueues binding;binding.Created(d.queue.Get());
    CHECK(!binding.Resized(E_FAIL,2,queues));CHECK(binding.At(1).Get()==d.queue.Get());
    IUnknown* alternating[]={d.queue.Get(),replacement.Get()};
    CHECK(binding.Resized(S_OK,2,alternating));CHECK(binding.At(0).Get()==d.queue.Get());CHECK(binding.At(1).Get()==replacement.Get());
    d.WaitIdle();
    if(boundary)na::overlay::BoundaryResizeForTests(wrapped.chain());
    REQUIRE(SUCCEEDED(sc->ResizeBuffers1(2,800,450,DXGI_FORMAT_UNKNOWN,0,masks,queues)));
    d.queue=replacement; // test render work uses the queue we just assigned
    na::overlay::SetOpen(true);
    for(int i=0;i<3;++i){CHECK(SUCCEEDED(frame()));CHECK(na::overlay::GetStats().present_queue==reinterpret_cast<uintptr_t>(replacement.Get()));}
    if(observe_resize){
        REQUIRE(na_observe_stop()==NA_OK);
        CHECK(g_resized_events==2 && g_resized_wrong==0); // both real detours, no manual notification
    }

    d.WaitIdle();
    if(boundary){
        // Temporary loss of metadata must not put us back on DLSS-G's chain.
        const auto before=na::overlay::GetStats().presents_seen;
        na::overlay::BoundaryPresentForTests(wrapped.chain(),nativeChain.Get(),nullptr);
        nativeChain->Present(0,0);
        CHECK(na::overlay::GetStats().presents_seen==before);
        na::overlay::BoundaryReleaseForTests(wrapped.chain());
        nativeChain->Present(0,0);
        CHECK(na::overlay::GetStats().presents_seen==before+1);
        d.WaitIdle();
    }
    bool stopped = false;
    for (int i = 0; i < 20 && !stopped; ++i) { stopped = na::overlay::Stop(); if (!stopped) Sleep(100); }
    CHECK(stopped);
    if(cursor_state)CHECK(GetCursor()==arrow); // Stop while open restores before detaching WndProc
    nativeChain.Reset();if(nativeWindow)DestroyWindow(nativeWindow);
    sc.Reset(); sc1.Reset();
    DestroyWindow(hwnd);
    // This combined fixture now owns observer retirement sentinels too.
    // Mirror host_boot::NotifyProcessExit before CRT destroys shared registries.
    if(observe_resize)na::observe::SetProcessExiting();
    na::hooking::Shutdown();
    DeleteFileW(na::settings::UserIniPath());
    std::filesystem::remove(std::filesystem::path(na::settings::UserIniPath()).parent_path());
    DeleteFileW(ini);
    return test::finish("overlay_test");
}
