#pragma once
// Which optical flow engine measured, counted per pair and written every few seconds. The `flow_engine`
// event speaks only when the engine changes and at most once in 120 frames, so the tester's WWII logs of
// 2026-12-10 showed NVIDIA's and AMD's engines taking turns but not how often. Deltas of this line
// answer that for any stretch of a run. One line for the program: the flow and its counters are one.
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include <atomic>
#include <cstdint>

namespace na::flow_pairs {

inline void Frame(const char* api)
{
    static std::atomic<uint32_t> calls{0};
    if (calls.fetch_add(1, std::memory_order_relaxed) % 300u != 299u) return;
    const auto cf = j2::compute_flow::GetStats();
    const auto nf = j2::flow::GetStats();
    na::eventlog::Emit("flow_pairs", "api=%s pairs=%llu from_nvidia=%llu from_amd=%llu nvidia{pairs=%llu taken=%llu skipped_busy=%llu skipped_reset=%llu stood_down=%llu latched=%u}",
                       api, static_cast<unsigned long long>(cf.pairs), static_cast<unsigned long long>(cf.engine_pairs),
                       static_cast<unsigned long long>(cf.pairs >= cf.engine_pairs ? cf.pairs - cf.engine_pairs : 0),
                       static_cast<unsigned long long>(nf.pairs), static_cast<unsigned long long>(nf.taken),
                       static_cast<unsigned long long>(nf.skipped_busy), static_cast<unsigned long long>(nf.skipped_reset),
                       static_cast<unsigned long long>(nf.stood_down), nf.latched);
}

} // namespace na::flow_pairs
