// A made-up game that judges a frame pacer. It knows the truth: when it read its input and when the graphics card
// finished the picture made from that input (its own fence). Nothing of the pacer's own clocks is used.
// cl /std:c++20 /O2 /EHsc /MT pacer_game.cpp d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib winmm.lib
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <xinput.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
using Microsoft::WRL::ComPtr;
#define OK(x) do { const HRESULT h_ = (x); if (FAILED(h_)) { printf("FAILED %s line %d 0x%08lx\n", #x, __LINE__, h_); fflush(stdout); ExitProcess(2); } } while (0)

struct Options {
    int api = 11, threads = 2, ahead = 1, sync = 0, hitch = 0, steps = 0, latency = 0, jobs = 0, inside = 0;
    double loops = 0, think = 4, draw = 5, submit = 3, card = 16, noise = .1, seconds = 30, skip = 10;
    std::string input = "messages", extra = "none", out;
} o;
double Now() { static LARGE_INTEGER f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return q; }(); LARGE_INTEGER t; QueryPerformanceCounter(&t); return 1000. * double(t.QuadPart) / double(f.QuadPart); }
void Spin(double ms) { const double until = Now() + ms; while (Now() < until) YieldProcessor(); }

struct Picture { double clock = 0, read = 0, begin = 0, back = 0, done = 0, think = 0, draw = 0, submit = 0; unsigned card = 1; };
std::vector<Picture> P(400000);
std::atomic<bool> stop{false};
HWND window;
using XState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XState pad = nullptr;
void (*library_keys)() = nullptr; // the input read by a library beside the game (input_lib.cpp)
std::atomic<double> longest_send{0};

const char* kShader = "RWByteAddressBuffer b:register(u0);cbuffer c:register(b0){uint n;};[numthreads(64,1,1)]void main(uint3 i:SV_DispatchThreadID){float x=i.x*.001;[loop]for(uint k=0;k<n;++k)x=sin(x*1.37+k)+cos(x);b.Store((i.x&1023)*4,asuint(x));}";
struct Card { // one picture: `loops` of compute work, a clear, a fence, Present
    virtual void Draw(int k, unsigned loops) = 0;
    virtual void Present() = 0;
    virtual void WaitDone(uint64_t value, HANDLE event) = 0;
    virtual ~Card() = default;
};
ComPtr<IDXGIFactory4> factory;
DXGI_SWAP_CHAIN_DESC1 ChainDesc() { DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = 1280; d.Height = 720; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d.Flags = o.sync ? 0 : DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; return d; }
struct Card11 : Card {
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; ComPtr<ID3D11Device5> dev5; ComPtr<ID3D11DeviceContext4> ctx4; ComPtr<IDXGISwapChain1> chain;
    ComPtr<ID3D11ComputeShader> cs; ComPtr<ID3D11Buffer> cb, data; ComPtr<ID3D11UnorderedAccessView> uav; ComPtr<ID3D11Fence> fence; uint64_t value = 0;
    Card11() {
        OK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
        OK(dev.As(&dev5)); OK(ctx.As(&ctx4)); OK(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        auto d = ChainDesc(); OK(factory->CreateSwapChainForHwnd(dev.Get(), window, &d, nullptr, nullptr, &chain));
        if (o.latency) { ComPtr<IDXGIDevice1> x; OK(dev.As(&x)); OK(x->SetMaximumFrameLatency(o.latency)); }
        ComPtr<ID3DBlob> code, err; OK(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err));
        OK(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs));
        D3D11_BUFFER_DESC b{16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0}; OK(dev->CreateBuffer(&b, nullptr, &cb));
        b = {4096, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0}; OK(dev->CreateBuffer(&b, nullptr, &data));
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{}; u.Format = DXGI_FORMAT_R32_TYPELESS; u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; u.Buffer.NumElements = 1024; u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW; OK(dev->CreateUnorderedAccessView(data.Get(), &u, &uav));
    }
    void Draw(int k, unsigned loops) override {
        D3D11_MAPPED_SUBRESOURCE m; OK(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); *static_cast<unsigned*>(m.pData) = loops; ctx->Unmap(cb.Get(), 0);
        ctx->CSSetShader(cs.Get(), nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr); ctx->Dispatch(1024, 1, 1);
        if (chain) { ComPtr<ID3D11Texture2D> t; OK(chain->GetBuffer(0, IID_PPV_ARGS(&t))); ComPtr<ID3D11RenderTargetView> r; OK(dev->CreateRenderTargetView(t.Get(), nullptr, &r)); const float c[4] = {float(k % 60) / 60, .2f, .3f, 1}; ctx->ClearRenderTargetView(r.Get(), c); }
        OK(ctx4->Signal(fence.Get(), uint64_t(k))); ctx->Flush();
    }
    void Present() override { OK(chain->Present(o.sync, o.sync ? 0 : DXGI_PRESENT_ALLOW_TEARING)); }
    void WaitDone(uint64_t v, HANDLE e) override { if (fence->GetCompletedValue() < v) { OK(fence->SetEventOnCompletion(v, e)); WaitForSingleObject(e, 5000); } }
};
struct Card12 : Card {
    ComPtr<ID3D12Device> dev; ComPtr<ID3D12CommandQueue> queue; ComPtr<IDXGISwapChain3> chain; ComPtr<ID3D12DescriptorHeap> rtv; ComPtr<ID3D12RootSignature> root; ComPtr<ID3D12PipelineState> pso; ComPtr<ID3D12Resource> data;
    struct Slot { ComPtr<ID3D12CommandAllocator> a; ComPtr<ID3D12GraphicsCommandList> l; uint64_t used = 0; } slot[4]; ComPtr<ID3D12Fence> fence; HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Card12() {
        OK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
        D3D12_COMMAND_QUEUE_DESC q{}; OK(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))); OK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        auto d = ChainDesc(); ComPtr<IDXGISwapChain1> c1; OK(factory->CreateSwapChainForHwnd(queue.Get(), window, &d, nullptr, nullptr, &c1)); OK(c1.As(&chain));
        D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3}; OK(dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&rtv)));
        D3D12_ROOT_PARAMETER r[2]{}; r[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; r[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; r[1].Constants.Num32BitValues = 1;
        D3D12_ROOT_SIGNATURE_DESC rs{2, r}; ComPtr<ID3DBlob> b, err; OK(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &b, &err)); OK(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root)));
        ComPtr<ID3DBlob> code; OK(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err));
        D3D12_COMPUTE_PIPELINE_STATE_DESC p{}; p.pRootSignature = root.Get(); p.CS = {code->GetBufferPointer(), code->GetBufferSize()}; OK(dev->CreateComputePipelineState(&p, IID_PPV_ARGS(&pso)));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT}; D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4096, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        OK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&data)));
        for (auto& s : slot) { OK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.a))); OK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.a.Get(), nullptr, IID_PPV_ARGS(&s.l))); OK(s.l->Close()); }
    }
    void Draw(int k, unsigned loops) override {
        Slot& s = slot[k % (o.latency ? (std::min)(o.latency, 4) : 3)]; // a DX12 game limits its own frames in flight
        if (s.used) WaitDone(s.used, ev);
        s.used = uint64_t(k); OK(s.a->Reset()); OK(s.l->Reset(s.a.Get(), pso.Get()));
        s.l->SetComputeRootSignature(root.Get()); s.l->SetComputeRootUnorderedAccessView(0, data->GetGPUVirtualAddress()); s.l->SetComputeRoot32BitConstant(1, loops, 0); s.l->Dispatch(1024, 1, 1);
        const UINT i = chain->GetCurrentBackBufferIndex(); ComPtr<ID3D12Resource> t; OK(chain->GetBuffer(i, IID_PPV_ARGS(&t)));
        auto at = rtv->GetCPUDescriptorHandleForHeapStart(); at.ptr += SIZE_T(i) * dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV); dev->CreateRenderTargetView(t.Get(), nullptr, at);
        D3D12_RESOURCE_BARRIER b{}; b.Transition = {t.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET}; s.l->ResourceBarrier(1, &b);
        const float c[4] = {float(k % 60) / 60, .2f, .3f, 1}; s.l->ClearRenderTargetView(at, c, 0, nullptr); std::swap(b.Transition.StateBefore, b.Transition.StateAfter); s.l->ResourceBarrier(1, &b); OK(s.l->Close());
        ID3D12CommandList* l = s.l.Get(); queue->ExecuteCommandLists(1, &l); OK(queue->Signal(fence.Get(), uint64_t(k)));
    }
    void Present() override { OK(chain->Present(o.sync, o.sync ? 0 : DXGI_PRESENT_ALLOW_TEARING)); }
    void WaitDone(uint64_t v, HANDLE e) override { if (fence->GetCompletedValue() < v) { OK(fence->SetEventOnCompletion(v, e)); WaitForSingleObject(e, 5000); } }
};
struct Gate { std::mutex m; std::condition_variable cv; int n = 0; void To(int k) { { std::lock_guard l(m); n = k; } cv.notify_all(); } void Until(int k) { std::unique_lock l(m); cv.wait(l, [&] { return n >= k || stop; }); } };
Gate thought, drawn, shown; // the last picture each stage finished

void ReadInput(int k) { // the first call of the kind chosen is the moment that counts
    P[k].clock = Now();
    MSG m;
    if (o.input == "raw") { UINT n = 0; GetRawInputBuffer(nullptr, &n, sizeof(RAWINPUTHEADER)); P[k].read = Now(); }
    else if (o.input == "pad") { XINPUT_STATE s; pad(0, &s); P[k].read = Now(); }
    else if (o.input == "lib") { library_keys(); P[k].read = Now(); }
    else if (o.input == "keys") { (void)GetAsyncKeyState('W'); P[k].read = Now(); for (int i = 1; i < 250; ++i) (void)GetAsyncKeyState(i); }
    else if (o.input == "mixed") { (void)GetAsyncKeyState('W'); P[k].read = Now(); Spin(o.think / 2); } // keys, work, then the message loop
    bool first = o.input == "messages";
    if (o.extra != "pump") for (;;) { const BOOL any = PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE); if (first) { P[k].read = Now(); first = false; } if (!any) break; DispatchMessageW(&m); }
}
void Think(int k) {
    if (o.jobs) { std::thread helper([&] { Spin(P[k].think); }); helper.join(); } // the thread stands still while its helper works
    else Spin(P[k].think);
}
int main(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; i += 2) { const std::string a = argv[i]; const char* v = argv[i + 1];
        if (a == "--dll") { if (!LoadLibraryA(v)) { printf("no dll %lu\n", GetLastError()); return 3; } }
#define INT(x) else if (a == "--" #x) o.x = atoi(v);
#define NUM(x) else if (a == "--" #x) o.x = atof(v);
        INT(api) INT(threads) INT(ahead) INT(sync) INT(hitch) INT(steps) INT(latency) INT(jobs) INT(inside) NUM(loops) NUM(think) NUM(draw) NUM(submit) NUM(card) NUM(noise) NUM(seconds) NUM(skip)
        else if (a == "--input") o.input = v; else if (a == "--extra") o.extra = v; else if (a == "--out") o.out = v; }
    timeBeginPeriod(1);
    std::atomic<bool> window_ready{false};
    auto make_window = [&] { WNDCLASSW c{}; c.lpfnWndProc = DefWindowProcW; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"PacerGame"; RegisterClassW(&c);
        window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, c.lpszClassName, L"PacerGame", WS_POPUP, GetEnvironmentVariableA("PACER_SHOW", nullptr, 0) ? 0 : 30000, 0, 1280, 720, nullptr, nullptr, c.hInstance, nullptr); ShowWindow(window, SW_SHOWNOACTIVATE); /* visible to Windows, as a game is, but far outside the screen */ };
    std::thread pump;
    if (o.extra == "pump") { pump = std::thread([&] { make_window(); window_ready = true; MSG m; while (!stop) { while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(5); } }); while (!window_ready) Sleep(1); }
    else make_window();
    std::thread mouse; if (o.extra == "poll1000") mouse = std::thread([] { while (!stop) { (void)GetAsyncKeyState('E'); POINT p; GetCursorPos(&p); Sleep(1); } });
    if (o.extra == "send") mouse = std::thread([] { while (!stop) { const double a = Now(); DWORD_PTR r = 0; SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_NORMAL, 2000, &r); const double ms = Now() - a; if (ms > longest_send) longest_send = ms; Sleep(3); } });
    if (o.input == "lib") { HMODULE l = LoadLibraryW(L"input_lib.dll"); library_keys = l ? reinterpret_cast<void (*)()>(GetProcAddress(l, "ReadKeys")) : nullptr; if (!library_keys) { puts("no input_lib.dll"); return 4; } }
    if (HMODULE x = LoadLibraryW(L"xinput1_4.dll")) pad = reinterpret_cast<XState>(GetProcAddress(x, "XInputGetState"));
    OK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    std::unique_ptr<Card> card; if (o.api == 12) card = std::make_unique<Card12>(); else card = std::make_unique<Card11>();
    // How many loops make one millisecond on this card, beside whatever else runs on it.
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); unsigned loops = 2000; double per_ms = 0;
    int k0 = 0; std::vector<double> t; for (int i = 0; i < 40; ++i) { ++k0; const double a = Now(); card->Draw(k0, loops); card->WaitDone(uint64_t(k0), ev); const double ms = Now() - a; if (i < 8) { if (ms < 8) loops *= 2; } else t.push_back(ms); card->Present(); }
    std::sort(t.begin(), t.end()); per_ms = loops / (std::max)(.05, t[t.size() / 4] - .15);
    if (o.loops > 0) per_ms = o.loops; // the same work in every run, whatever else used the card a moment ago
    std::mt19937 g(7); std::lognormal_distribution<double> z(-o.noise * o.noise / 2, o.noise);
    for (size_t k = 0; k < P.size(); ++k) { const double heavy = o.steps && (int(k) / o.steps) % 2 ? 1.6 : 1.; P[k].think = o.think * z(g) * heavy + (o.hitch && k % size_t(o.hitch) == 0 ? 60 : 0); P[k].draw = o.draw * z(g) * heavy; P[k].submit = o.submit * z(g) * heavy; P[k].card = unsigned((std::max)(1., o.card * z(g) * heavy * per_ms)); }
    thought.n = drawn.n = shown.n = k0; const int first = k0 + 1; std::atomic<int> submitted{k0}; std::atomic<int> last{INT_MAX}; std::mutex pm; std::condition_variable pcv;
    std::thread clock([&] { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr); for (int k = first; k <= last; ++k) { { std::unique_lock l(pm); pcv.wait(l, [&] { return submitted >= k || k > last; }); } if (k > last) break; card->WaitDone(uint64_t(k), e); P[k].done = Now(); } });
    auto present = [&](int k) { card->Draw(k, P[k].card); { std::lock_guard l(pm); submitted = k; } pcv.notify_all(); P[k].begin = Now(); card->Present(); P[k].back = Now(); };
    std::thread drawer, submitter;
    if (o.threads >= 2) drawer = std::thread([&] { for (int k = first; !stop; ++k) { thought.Until(k); if (stop) break; Spin(P[k].draw); if (o.threads == 2) { present(k); shown.To(k); } else shown.Until(k - 1); drawn.To(k); } });
    if (o.threads >= 3) submitter = std::thread([&] { for (int k = first; !stop; ++k) { drawn.Until(k); if (stop) break; Spin(P[k].submit); present(k); shown.To(k); } });
    const double start = Now(); int k = first;
    for (; Now() - start < 1000 * (o.seconds + o.skip) && k + 1 < int(P.size()); ++k) { ReadInput(k); Think(k);
        if (o.threads == 1) { if (o.inside) card->WaitDone(uint64_t(k - 1), ev); /* for the last picture, in the middle of its own frame */ Spin(P[k].draw); present(k); shown.To(k); }
        else { drawn.Until(k - o.ahead); thought.To(k); } }
    if (o.threads > 1) shown.Until(k - 1);
    { std::lock_guard l(pm); last = k - 1; } pcv.notify_all(); clock.join(); stop = true; thought.To(k + 9); drawn.To(k + 9); shown.To(k + 9); if (drawer.joinable()) drawer.join(); if (submitter.joinable()) submitter.join(); if (mouse.joinable()) { if (o.extra == "send") mouse.detach(); else mouse.join(); } if (pump.joinable()) pump.join();
    int from = first; while (from < k - 2 && P[from].done < start + 1000 * o.skip) ++from;
    std::vector<double> d; double sum = 0, uneven = 0, worst = 1e9, wait = 0; int secs = from; for (int i = from + 1; i < k; ++i) { const double v = P[i].done - P[i].read; d.push_back(v); sum += v; wait += P[i].read - P[i].clock; uneven += std::fabs((P[i].done - P[i - 1].done) - (P[i].clock - P[i - 1].clock)); while (P[i].done - P[secs].done > 1000) { worst = (std::min)(worst, double(i - secs)); ++secs; } }
    const double n = double(d.size()); std::sort(d.begin(), d.end());
    char line[512]; snprintf(line, sizeof line, "RESULT pictures=%d fps=%.2f worst_second=%.0f delay_mean=%.3f delay_p50=%.3f delay_p99=%.3f wait_at_read=%.3f uneven=%.3f loops_per_ms=%.0f longest_send=%.1f", int(n), 1000 * n / (P[k - 1].done - P[from].done), worst, sum / n, d[size_t(n * .5)], d[size_t(n * .99)], wait / n, uneven / n, per_ms, longest_send.load());
    puts(line); fflush(stdout); if (!o.out.empty()) if (FILE* f = fopen(o.out.c_str(), "a")) { fprintf(f, "%s\n", line); fclose(f); }
    ExitProcess(0);
}
