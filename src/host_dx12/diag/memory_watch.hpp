#pragma once
// Graphics memory watch, shared by the DirectX 11 and DirectX 12 routes. Each route's DLAA calls Tick()
// with its D3D12 device every frame; once a second the card's budget and this process's use of it are read
// (DXGI QueryVideoMemoryInfo: the game's memory and ours together, which is what Windows judges) and
// core/memory_pressure.hpp decides whether memory is short. Owners of optional parts read Short():
// Object Replay (diag/replay_auto.hpp) releases its memory while it is short and comes back when it is enough
// again. Every change is one `memory` event with the numbers and our own share (diag/vram_ledger.hpp).
// Header-only, like the event log.
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "core/memory_pressure.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/vram_ledger.hpp"
#include "host_dx12/host_boot/host_boot.hpp"

namespace na::memory_watch {

struct State {
    std::mutex m;
    memory_pressure::Watch watch;
    LUID luid{};
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    bool adapter_failed = false;
    uint64_t last_ms = 0;
};
inline State& St() { static State* s = new State; return *s; } // never destroyed: late frames may still call in
inline std::atomic<bool>& ShortFlag() { static std::atomic<bool> v{false}; return v; }
inline std::atomic<uint32_t>& UsageMb() { static std::atomic<uint32_t> v{0}; return v; }
inline std::atomic<uint32_t>& BudgetMb() { static std::atomic<uint32_t> v{0}; return v; }

// True while the card's memory is short: optional parts stay released.
inline bool Short() { return ShortFlag().load(std::memory_order_relaxed); }

// The card is getting full (as of the last second), before it is short: what is only kept for a quick return to an earlier
// size goes at once instead of after a few seconds. Five changes of level in a few seconds otherwise add up to a GB.
inline bool Tight()
{
    const uint32_t budget = BudgetMb().load(std::memory_order_relaxed);
    return budget && UsageMb().load(std::memory_order_relaxed) >= budget / 5 * 4;
}

// Another program holds most of the card, or the game fills it: under 2 GB are left of what Windows allows this program.
// Measured there (2026-12-28, a second game beside the test scene): a DLSS feature made beside the frame, on a queue and
// list of its own, then ran at 36 ms a picture against 10 ms for the same feature made with the frame's own list; with
// room on the card both run alike (0.9 ms). Why is not known. So where the card is crowded, features are made on the frame.
inline bool Crowded()
{
    const uint32_t budget = BudgetMb().load(std::memory_order_relaxed), usage = UsageMb().load(std::memory_order_relaxed);
    return budget && usage + 2048 > budget;
}

// Whether a full-size picture of these pixels fits beside what is in use (as of the last second): DLSS, the motion working
// set and the game's own larger pictures came to 1,000 to 1,250 MB at 3440x1440. True where the budget is not known.
inline bool RoomForFullSize(uint64_t pixels)
{
    const uint64_t budget = BudgetMb().load(std::memory_order_relaxed);
    return !budget || UsageMb().load(std::memory_order_relaxed) + pixels * 1300 / (3440ull * 1440) <= budget;
}

// Once a frame from each route's DLAA, on its own D3D12 device. Reads at most once a second; never waits.
inline void Tick(ID3D12Device* device)
{
    if (!device) return;
    State& s = St();
    std::unique_lock<std::mutex> lk(s.m, std::try_to_lock);
    if (!lk.owns_lock()) return; // the other route is reading this second
    const uint64_t now = GetTickCount64();
    if (s.last_ms && now - s.last_ms < 1000) return;
    s.last_ms = now;
    const LUID luid = device->GetAdapterLuid();
    if (!s.adapter || luid.LowPart != s.luid.LowPart || luid.HighPart != s.luid.HighPart) {
        s.adapter.Reset();
        s.luid = luid;
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        na::host::InternalFactoryScope internal; // our own factory, never the game's
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory ||
            FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&s.adapter))) || !s.adapter) {
            s.adapter.Reset();
            if (!s.adapter_failed) na::eventlog::Emit("memory", "graphics memory budget cannot be read on this card: optional parts are never released for memory");
            s.adapter_failed = true;
            return;
        }
        s.adapter_failed = false;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(s.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) return;
    const double usage = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
    const double budget = static_cast<double>(info.Budget) / (1024.0 * 1024.0);
    UsageMb().store(static_cast<uint32_t>(usage), std::memory_order_relaxed);
    BudgetMb().store(static_cast<uint32_t>(budget), std::memory_order_relaxed);
    if (!s.watch.Step(usage, budget)) return;
    const bool now_short = s.watch.Short();
    ShortFlag().store(now_short, std::memory_order_relaxed);
    const double ours = na::vram::Mb(na::vram::TotalBytes());
    if (now_short)
        na::eventlog::Emit("memory", "SHORT: this game and NeuralAlias use %.0f of the %.0f MB budget Windows gives it on this card (ours %.0f MB, time %u): "
                                     "Object Replay is released until use stays at or under 85%% for %u s",
                           usage, budget, ours, s.watch.TimesShort(), s.watch.Hold());
    else
        na::eventlog::Emit("memory", "ENOUGH: %.0f of %.0f MB budget for %u s: optional parts may come back (ours %.0f MB)", usage, budget, s.watch.Hold(), ours);
}

} // namespace na::memory_watch
