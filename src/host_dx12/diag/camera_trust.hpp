#pragma once
// A found camera is judged by the pictures (core/referee_camera_trust.hpp holds the rule and says why).
// Each route asks Frame() once per game frame before it decides whose motion the frame gets. A few times
// a second this reads the flow's own counters of the pairs measured against the camera since the last
// look (corrected, agreed, all) and hands them to the judge; a scene cut the pictures showed while the
// camera was dropped gives it a new hearing. One judge for the program: the flow and its counters are
// one, whichever route feeds them. Every verdict is logged with its reason (`camera_trust`).
#include "core/referee_camera_trust.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/settings.hpp"
#include <atomic>
#include <cstdint>

namespace na::camera_trust {

inline std::atomic<uint32_t>& Dropped() { static std::atomic<uint32_t> v{0}; return v; }

// True while the camera may supply the frame's motion.
inline bool Frame(bool native11)
{
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;
    if (!settings::Get().referee_enabled.load(std::memory_order_relaxed)) return true;
    if (busy.test_and_set(std::memory_order_acquire)) return Dropped().load(std::memory_order_relaxed) == 0;
    struct Release { ~Release() { busy.clear(std::memory_order_release); } } release;
    static referee::CameraTrust trust;
    static uint64_t last_corrected = 0, last_agreed = 0, last_all = 0, last_pairs = 0, last_cuts = 0;
    static uint32_t calls = 0;
    if (++calls % 6u != 0) return trust.Trusted(); // the counters are read a few times a second, not every frame
    const auto cf = j2::compute_flow::GetStats();
    uint64_t all = 0;
    for (unsigned j = 0; j < 7; ++j) all += cf.sum[j];
    const char* const api = native11 ? "dx11" : "dx12";
    if (cf.sum_pairs > last_pairs && cf.sum[0] >= last_corrected && cf.sum[2] >= last_agreed && all >= last_all) {
        const uint64_t pairs = cf.sum_pairs - last_pairs;
        if (trust.Pairs(cf.sum[0] - last_corrected, cf.sum[2] - last_agreed, all - last_all, pairs > 64 ? 64u : unsigned(pairs))) {
            Dropped().store(1, std::memory_order_relaxed);
            const auto& told = trust.Told();
            na::eventlog::Emit("camera_trust",
                "api=%s verdict=dropped why=\"optical flow had to correct the camera on %.0f%% of the picture it could judge, in at least %u of the last %u pairs with motion: "
                "this camera does not describe the picture; motion is now measured on the pictures alone\" drops=%llu pairs_judged=%llu against=%llu",
                api, double(told.drop_share) * 100.0, trust.Rules().needed, trust.Rules().window,
                static_cast<unsigned long long>(told.drops), static_cast<unsigned long long>(told.speaking), static_cast<unsigned long long>(told.against));
        }
    }
    last_corrected = cf.sum[0]; last_agreed = cf.sum[2]; last_all = all; last_pairs = cf.sum_pairs;
    if (cf.total_cuts > last_cuts && trust.NewScene()) {
        Dropped().store(0, std::memory_order_relaxed);
        na::eventlog::Emit("camera_trust", "api=%s verdict=heard_again why=\"the pictures showed a new scene: the camera is judged afresh there\" hearing=%llu of %u",
                           api, static_cast<unsigned long long>(trust.Told().rehearings + 1), trust.Rules().hearings);
    }
    last_cuts = cf.total_cuts;
    return trust.Trusted();
}

} // namespace na::camera_trust
