#pragma once

#include "core/referee_camera_trust.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/settings.hpp"
#include <mutex>

namespace na::camera_trust {

using j2::compute_flow::CameraLane;
struct Stream {
    std::mutex mutex;
    referee::CameraTrust judge;
    uint64_t source = 0, began = 0, latest = 0, last_result = 0;
    bool shielding = false;      // our own experiment is shielding the camera (for the log: one line when it starts and ends)
    bool trial_seen = false;     // an experiment was live at the last pair (its end may give a new hearing)
    uint64_t aside_at_start = 0; // set_aside when the shielding began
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
    // VARIANT camera/own-trials-not-evidence: pairs measured while our own experiment changes the picture are set aside.
    uint64_t since = 0, ended = 0, now = 0;
    const bool live = referee_ledger::PictureTrial(since, ended, now);
    if (s.trial_seen && !live && s.judge.TrialEnded())
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=heard_again why=\"our own experiment that was live when the camera was dropped has ended\"", api, frame);
    s.trial_seen = live;
    const bool shielded = s.judge.Trusted() && s.judge.Shielded(live, since, ended, now);
    if (shielded != s.shielding) {
        const auto& t = s.judge.Told();
        if (shielded) {
            s.aside_at_start = t.set_aside;
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu votes=set_aside why=\"our own experiment is changing the picture; its pairs are not evidence about the camera\" live=%d",
                               api, frame, live ? 1 : 0);
        } else
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu votes=counted again set_aside=%llu why=\"our own experiment ended and its pictures have settled%s\"",
                               api, frame, t.set_aside - s.aside_at_start, live ? " (or it stayed live too long to shield the camera)" : "");
        s.shielding = shielded;
    }
    const uint64_t against_before = s.judge.Told().against;
    const bool dropped = s.judge.PairDuring(counts[0], counts[2], pixels, live, since, ended, now);
    const auto& t = s.judge.Told();
    if (t.against != against_before) // every vote against the camera, with what was going on
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu vote=against corrected_pct=%.1f trial_live=%d speaking=%llu against=%llu set_aside=%llu",
                           api, frame, 100.0 * t.last_share, live ? 1 : 0, t.speaking, t.against, t.set_aside);
    if (dropped)
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=dropped corrected_pct=%.1f pairs_judged=%llu against=%llu set_aside=%llu trial_live=%d "
                           "why=\"individually measured picture pairs repeatedly contradicted the camera\"",
                           api, frame, 100.0 * t.drop_share, t.speaking, t.against, t.set_aside, live ? 1 : 0);
}

} // namespace na::camera_trust
