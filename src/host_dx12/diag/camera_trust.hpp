#pragma once

#include "core/camera_shadow_vote.hpp"
#include "core/referee_camera_trust.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/settings.hpp"
#include "providers/camera/lens_watch.hpp"
#include <cstdio>
#include <mutex>

namespace na::camera_trust {

using j2::compute_flow::CameraLane;
struct Stream {
    std::mutex mutex;
    referee::CameraTrust judge;
    referee::CameraCutRecovery cut_recovery;
    uint64_t source = 0, began = 0, latest = 0, last_result = 0;
    bool shielding = false;      // our own experiment is shielding the camera (for the log: one line when it starts and ends)
    bool trial_seen = false;     // an experiment was live at the last pair (its end may give a new hearing)
    uint64_t aside_at_start = 0; // set_aside when the shielding began
    uint64_t shadow_logged_ms = 0; // the last summary line of the votes on a dropped camera (one a second)
    uint64_t shadow_votes_since = 0, shadow_against_since = 0; // since that line
};

// What one retired pair knows besides its counters: the camera the frame had (also when it was dropped), and
// on a measured pair the pictures' own whole-picture movement (j2/compute_flow's screen fit, far group).
struct PairFacts {
    referee::ShadowCamera camera;
    motion::screen::Model fit;
    bool fit_not_one = false, split = false;
    uint32_t width = 0, height = 0;
};

inline Stream& State(CameraLane lane)
{
    static Stream dx11, dx12;
    return lane == CameraLane::Dx11 ? dx11 : dx12;
}

enum class Decision { Camera, Measured, VerifyCut };

inline bool PoseJump(uint8_t cut_reason) { return cut_reason >= 3 && cut_reason <= 5; }

inline Decision Frame(CameraLane lane, uint64_t source, uint64_t frame, bool new_scene)
{
    auto& s = State(lane);
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.source != source || frame < s.latest || !s.latest) {
        s.source = source;
        s.began = frame;
        s.last_result = 0;
        referee::CameraTrust::Config rules;
        rules.in_time = settings::Get().camera_trust_in_time.load(std::memory_order_relaxed) != 0;
        s.judge = referee::CameraTrust(rules);
        s.cut_recovery = {};
        s.shadow_logged_ms = s.shadow_votes_since = s.shadow_against_since = 0;
    }
    s.latest = frame;
    const bool enabled = settings::Get().referee_enabled.load(std::memory_order_relaxed);
    if (new_scene || !enabled) s.cut_recovery = {};
    if (!enabled) return Decision::Camera;
    if (s.cut_recovery.Pending()) return Decision::VerifyCut;
    return s.judge.Trusted() ? Decision::Camera : Decision::Measured;
}

// A failed recording or evaluation does not enter camera history and cannot
// start the hold. The cut frame itself already uses the measured-cut path.
inline void CommitCut(CameraLane lane, uint64_t source, uint64_t frame)
{
    auto& s = State(lane);
    std::lock_guard<std::mutex> lock(s.mutex);
    if (source != s.source || frame != s.latest || !settings::Get().referee_enabled.load(std::memory_order_relaxed)) return;
    if (!s.cut_recovery.Pending())
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=verify_cut why=\"a delivered camera pose jumped; waiting for matching picture pairs\"",
                           lane == CameraLane::Dx11 ? "dx11" : "dx12", static_cast<unsigned long long>(frame));
    s.cut_recovery.Hold(frame);
}

inline void Moving(char* out, size_t size, const referee::Movement& m)
{
    if (!m.camera_known) { std::snprintf(out, size, "moving{camera=unknown}"); return; }
    if (!m.picture_known)
        std::snprintf(out, size, "moving{camera_px=%.2f camera_at_centre=(%.2f,%.2f)}", m.camera_px, m.camera_dx, m.camera_dy);
    else
        std::snprintf(out, size, "moving{camera_px=%.2f pictures_px=%.2f apart_px=%.2f places_apart_pct=%.0f camera_at_centre=(%.2f,%.2f) pictures_at_centre=(%.2f,%.2f) near_layer=%d places=%u}",
                      m.camera_px, m.picture_px, m.differ_px, 100.0 * m.disagree, m.camera_dx, m.camera_dy, m.picture_dx, m.picture_dy, m.near_layer ? 1 : 0, m.places);
}

// Called only after the individual pair's GPU work retired. Never turn a sum
// across dissimilar pictures into multiple identical votes. `facts` may be null (nothing besides the counters).
inline void Observe(CameraLane lane, uint64_t source, uint64_t frame, bool measured, const unsigned* counts, const PairFacts* facts = nullptr)
{
    if (lane == CameraLane::None || !settings::Get().referee_enabled.load(std::memory_order_relaxed)) return;
    auto& s = State(lane);
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.latest || source != s.source || frame < s.began || frame <= s.last_result) return;
    s.last_result = frame;
    const char* api = lane == CameraLane::Dx11 ? "dx11" : "dx12";
    // VARIANT camera/own-trials-not-evidence: pairs measured while our own experiment changes the picture are set aside.
    // Asked on measured pairs too: a camera dropped during an experiment is measured from then on, and the end of
    // that experiment (its new hearing) is only seen here.
    uint64_t since = 0, ended = 0, now = 0;
    const bool live = referee_ledger::PictureTrial(since, ended, now);
    if (s.trial_seen && !live && s.judge.TrialEnded())
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=heard_again why=\"our own experiment that was live when the camera was dropped has ended\"", api, frame);
    s.trial_seen = live;
    const auto cut_pair = [&](bool agrees) {
        if (!s.cut_recovery.Observe(frame, agrees)) return;
        na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=cut_verified why=\"%s\"", api, static_cast<unsigned long long>(frame),
                           s.cut_recovery.Agreed() ? "two consecutive measured picture pairs agree"
                                                   : "the pictures could not say for 30 of them; the camera's own votes judge it from here");
    };
    char moving[320];
    if (measured) {
        if (counts[8]) {
            cut_pair(false);
            if (s.judge.NewScene()) na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=heard_again why=\"the pictures showed a new scene\"", api, frame);
            return; // a cut pair says nothing about the camera
        }
        // VARIANT camera/kept-scoring-when-dropped: a dropped camera is still scored, against the pictures' own movement.
        const bool checking_cut = s.cut_recovery.Pending();
        if (s.judge.Trusted() && !checking_cut) return;
        if (!facts || !facts->camera.valid) {
            cut_pair(false);
            return;
        }
        bool speaks = false, against = false;
        const auto m = referee::ShadowVote(facts->camera, facts->fit, facts->fit_not_one, facts->split, facts->width, facts->height,
                                           s.judge.Rules().contradicted, speaks, against);
        if (checking_cut) {
            // A supported still scene can clear the short cut hold. The long-term
            // camera vote below still requires observable movement.
            const bool agrees = m.places >= referee::ShadowRules{}.min_places &&
                m.disagree <= s.judge.Rules().readmit_share && !s.judge.Shielded(live, since, ended, now);
            cut_pair(agrees);
        }
        if (s.judge.Trusted()) return;
        const bool back = s.judge.ShadowDuring(speaks, against, live, since, ended, now);
        const auto& t = s.judge.Told();
        if (speaks) { ++s.shadow_votes_since; if (against) ++s.shadow_against_since; }
        Moving(moving, sizeof moving, m);
        if (back) {
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=taken_back agreed_ms=%llu window_against=%u/%u held_ms=%llu readmitted=%llu %s "
                               "why=\"while dropped, the camera's movement matched the pictures' own without a break, past its holding time\"",
                               api, frame, static_cast<unsigned long long>(t.run_ms), t.window_against, t.window_votes, static_cast<unsigned long long>(t.hold_ms),
                               static_cast<unsigned long long>(t.readmitted), moving);
            s.shadow_logged_ms = now; s.shadow_votes_since = s.shadow_against_since = 0;
        } else if (now >= s.shadow_logged_ms + 1000) { // one line a second while dropped
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu dropped_votes=%llu against=%llu (last second) window_against=%u/%u agreeing_ms=%llu holding=%d vote=%s %s",
                               api, frame, static_cast<unsigned long long>(s.shadow_votes_since), static_cast<unsigned long long>(s.shadow_against_since),
                               t.window_against, t.window_votes, static_cast<unsigned long long>(t.run_ms), s.judge.Holding(now) ? 1 : 0,
                               !speaks ? (!m.picture_known ? "none(pictures_not_one_movement)" : "none(nothing_moved)") : against ? "against" : "for", moving);
            s.shadow_logged_ms = now; s.shadow_votes_since = s.shadow_against_since = 0;
        }
        return;
    }
    uint64_t pixels = 0;
    for (unsigned i = 0; i < 7; ++i) pixels += counts[i];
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
    if (t.against != against_before || dropped) {
        Moving(moving, sizeof moving, facts ? referee::CameraMovement(facts->camera, facts->width, facts->height) : referee::Movement{});
        if (t.against != against_before) // every vote against the camera, with what was going on
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu vote=against corrected_pct=%.1f trial_live=%d speaking=%llu against=%llu set_aside=%llu window_against=%u/%u contradicted_ms=%llu %s",
                               api, frame, 100.0 * t.last_share, live ? 1 : 0, t.speaking, t.against, t.set_aside, t.window_against, t.window_votes,
                               static_cast<unsigned long long>(t.run_ms), moving);
        if (dropped)
            na::eventlog::Emit("camera_trust", "api=%s frame=%llu verdict=dropped corrected_pct=%.1f pairs_judged=%llu against=%llu set_aside=%llu trial_live=%d "
                               "contradicted_ms=%llu window_against=%u/%u hold_ms=%llu drops=%llu in_time=%d %s "
                               "why=\"individually measured picture pairs kept contradicting the camera%s\"",
                               api, frame, 100.0 * t.drop_share, t.speaking, t.against, t.set_aside, live ? 1 : 0,
                               static_cast<unsigned long long>(t.run_ms), t.window_against, t.window_votes, static_cast<unsigned long long>(t.hold_ms),
                               static_cast<unsigned long long>(t.drops), s.judge.Rules().in_time ? 1 : 0, moving,
                               s.judge.Rules().in_time ? " without a break; it is still scored and taken back once it agrees again" : "");
    }
}

// Log only: how the camera got through each change of lens (aiming down sights, a scope). `fov`: the vertical field of
// view of the camera read on this picture, 0 where none was; `used`: the picture's motion comes from it.
inline void NoteLens(CameraLane lane, double fov, bool used, uint64_t frame)
{
    if (lane == CameraLane::None) return;
    static std::mutex mutex;
    static camera::LensWatch dx11, dx12;
    camera::LensWatch::Stay left;
    std::lock_guard<std::mutex> lock(mutex);
    auto& watch = lane == CameraLane::Dx11 ? dx11 : dx12;
    if (!watch.Observe(fov, used, frame, left)) return;
    constexpr double degrees = 57.29577951308232;
    na::eventlog::Emit("camera_lens", "api=%s frame=%llu left_deg=%.1f for_deg=%.1f | it came from_deg=%.1f in_pictures=%u and was held with that for pictures=%u of them without_camera=%u camera_set_aside=%u",
                       lane == CameraLane::Dx11 ? "dx11" : "dx12", static_cast<unsigned long long>(frame), left.to * degrees,
                       watch.Now().to * degrees, left.from * degrees, left.changing, left.pictures, left.without, left.aside);
}

} // namespace na::camera_trust
