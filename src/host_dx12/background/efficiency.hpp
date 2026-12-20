#pragma once
// Our own long-lived background threads ask Windows to run them on the processor's efficiency cores, so the
// performance cores stay free for the game's threads. Header only: threads in every module use it, including
// modules the background pool itself depends on.
//
// The mechanism is a hint, never a rule. Each thread sets EcoQoS (SetThreadInformation, ThreadPowerThrottling,
// execution speed) for itself. On a hybrid processor Windows then prefers the efficiency cores for it; on a
// processor with one kind of core it only lowers that thread's clock preference. No affinity is set, so the
// scheduler can still move the thread anywhere. It is never called on a game thread, on the presenter's thread,
// or on any thread a frame waits for.
//
// Off-switch: [diagnostics] background_efficiency_cores=0 (default on). Proof: the usage line in the status log
// ([observe] usage_log=1) adds "background_efficiency{...}": threads asked, threads the hint took on, their
// processor use, and how many efficiency and performance cores the processor has.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

namespace na::background {

inline std::atomic<bool> g_efficiency_on{true};
inline std::atomic<uint32_t> g_efficiency_asked{0}, g_efficiency_applied{0};
constexpr uint32_t kEfficiencyThreads = 32;
inline std::atomic<DWORD> g_efficiency_tids[kEfficiencyThreads]{}; // the hinted threads, for the usage line

inline void SetEfficiencyCores(bool on) { g_efficiency_on.store(on, std::memory_order_relaxed); }
inline bool EfficiencyCoresOn() { return g_efficiency_on.load(std::memory_order_relaxed); }

// At the top of one of our long-lived background threads. Returns true when Windows took the hint.
inline bool PreferEfficiencyCores()
{
    if (!g_efficiency_on.load(std::memory_order_relaxed)) return false;
    g_efficiency_asked.fetch_add(1, std::memory_order_relaxed);
    THREAD_POWER_THROTTLING_STATE state{};
    state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    if (!SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof state)) return false;
    g_efficiency_applied.fetch_add(1, std::memory_order_relaxed);
    const DWORD tid = GetCurrentThreadId();
    for (auto& slot : g_efficiency_tids) {
        DWORD empty = 0;
        if (slot.compare_exchange_strong(empty, tid, std::memory_order_relaxed)) break;
    }
    return true;
}

// The processor's cores by kind: the highest efficiency class is the performance cores. One class = not hybrid.
struct CoreKinds { uint32_t efficiency = 0, performance = 0; bool hybrid = false; };
inline CoreKinds GetCoreKinds()
{
    CoreKinds k;
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    if (!bytes) return k;
    std::vector<uint8_t> buffer(bytes);
    auto* first = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data());
    if (!GetSystemCpuSetInformation(first, bytes, &bytes, GetCurrentProcess(), 0)) return k;
    BYTE lowest = 255, highest = 0;
    for (ULONG at = 0; at < bytes;) {
        const auto* s = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
        if (!s->Size) break;
        if (s->Type == CpuSetInformation) {
            lowest = (std::min)(lowest, s->CpuSet.EfficiencyClass);
            highest = (std::max)(highest, s->CpuSet.EfficiencyClass);
        }
        at += s->Size;
    }
    for (ULONG at = 0; at < bytes;) {
        const auto* s = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
        if (!s->Size) break;
        if (s->Type == CpuSetInformation) {
            if (s->CpuSet.EfficiencyClass == highest) ++k.performance;
            else ++k.efficiency;
        }
        at += s->Size;
    }
    k.hybrid = lowest != highest;
    return k;
}

} // namespace na::background
