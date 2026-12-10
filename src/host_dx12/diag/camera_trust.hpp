#pragma once

#include "core/referee_camera_trust.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/settings.hpp"
#include <mutex>

namespace na::camera_trust {

using j2::compute_flow::CameraLane;
struct Stream {
    std::mutex mutex;
    referee::CameraTrust judge;
    uint64_t source = 0, began = 0, latest = 0, last_result = 0;
};

inline Stream& State(CameraLane lane)
{
    static Stream dx11, dx12;
    return lane == CameraLane::Dx11 ? dx11 : dx12;
}

inline bool Frame(CameraLane lane, uint64_t source, uint64_t frame)
{
    auto& s = State(lane);
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.source != source || frame < s.latest || !s.latest) {
        s.source = source;
        s.began = frame;
        s.last_result = 0;
        s.judge = {};
    }
    s.latest = frame;
    return !settings::Get().referee_enabled.load(std::memory_order_relaxed) || s.judge.Trusted();
}

// Called only after the individual pair's GPU work retired. Never turn a sum
// across dissimilar pictures into multiple identical votes.
inline void Observe(CameraLane lane, uint64_t source, uint64_t frame, bool measured, const unsigned* counts)
{
    if (lane == CameraLane::None || !settings::Get().referee_enabled.load(std::memory_order_relaxed)) return;
    auto& s = State(lane);
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.latest || source != s.source || frame < s.began || frame <= s.last_result) return;
    s.last_result = frame;
    const char* api = lane == CameraLane::Dx11 ? "dx11" : "dx12";
    if (measured) {
        if (counts[8] && s.judge.NewScene())
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=heard_again why=\"the pictures showed a new scene\"", api, frame);
        return;
    }
    uint64_t pixels = 0;
    for (unsigned i = 0; i < 7; ++i) pixels += counts[i];
    if (s.judge.Pair(counts[0], counts[2], pixels))
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=dropped corrected_pct=%.1f pairs_judged=%llu against=%llu "
                           "why=\"individually measured picture pairs repeatedly contradicted the camera\"",
                           api, frame, 100.0 * s.judge.Told().drop_share, s.judge.Told().speaking, s.judge.Told().against);
}

} // namespace na::camera_trust
