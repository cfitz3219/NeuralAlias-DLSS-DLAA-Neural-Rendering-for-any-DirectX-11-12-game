#include "host_dx12/diag/level_change.hpp"
#include "host_dx12/diag/dred.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/gpu_breadcrumbs.hpp"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <mutex>

namespace na::level_change {
namespace {
constexpr DWORD kLongestWaitMs = 500;
constexpr ULONGLONG kBetweenWaitsMs = 200; // two views taking turns must not turn into a wait every frame
std::mutex g_m;
Shown g_shown;
bool g_known = false, g_ours = false;
uint32_t g_left = 0;
ULONGLONG g_waited_at = 0;

const char* finish(ID3D12CommandQueue* queue, ID3D12Device* device, double* ms)
{
    LARGE_INTEGER from{}, to{}, hz{};
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&from);
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    const char* how = "finished";
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || FAILED(queue->Signal(fence.Get(), 1))) how = "not possible";
    else if (fence->GetCompletedValue() < 1) {
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event || FAILED(fence->SetEventOnCompletion(1, event))) how = "not possible";
        else if (WaitForSingleObject(event, kLongestWaitMs) != WAIT_OBJECT_0) how = "NOT finished in time";
        if (event) CloseHandle(event);
    }
    QueryPerformanceCounter(&to);
    *ms = double(to.QuadPart - from.QuadPart) * 1000.0 / double(hz.QuadPart);
    return how;
}
} // namespace

void BeforeFrame(ID3D12CommandQueue* queue, ID3D12Device* device, const Shown& level, const char* api)
{
    if (!queue || !device) return;
    std::lock_guard<std::mutex> lock(g_m);
    if (g_known && level == g_shown) {
        if (!g_left) return;
        if (FAILED(device->GetDeviceRemovedReason())) { diag::ReportIfRemoved(device); return; }
        if (--g_left == 0 && g_ours) {
            g_ours = false;
            diag::crumbs::SetEnabled(false);
            eventlog::Emit("level_change", "api=%s %u frames shown since the change: step markers off", api, kTracedFrames);
        }
        return;
    }
    const Shown before = g_shown;
    const bool changed = g_known;
    g_shown = level;
    g_known = true;
    if (!changed) return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_waited_at < kBetweenWaitsMs) return;
    double ms = 0;
    const char* how = finish(queue, device, &ms);
    g_waited_at = GetTickCount64();
    if (!diag::crumbs::Enabled()) { diag::crumbs::SetEnabled(true); g_ours = true; }
    diag::crumbs::OnPresent(device); // this frame's steps are marked already
    g_left = kTracedFrames;
    eventlog::Emit("level_change", "api=%s view=0x%llx quality=%u -> view=0x%llx quality=%u: the card's earlier frames %s in %.1f ms; step markers on for %u frames",
                   api, static_cast<unsigned long long>(before.view), before.quality, static_cast<unsigned long long>(level.view), level.quality,
                   how, ms, kTracedFrames);
    diag::ReportIfRemoved(device);
}

} // namespace na::level_change