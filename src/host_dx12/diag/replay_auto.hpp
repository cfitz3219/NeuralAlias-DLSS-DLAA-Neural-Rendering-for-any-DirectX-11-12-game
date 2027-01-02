#pragma once
// Object motion (draw replay) switches itself on and off (core/replay_governor.hpp holds the rules).
// Each route calls Frame() once per game frame; once a second this counts the frames drawn, reads how
// much of the picture optical flow left unmeasured in that second, asks the route how many draws
// replay knows as moving by themselves, and writes the decision to settings j2_draw_replay, which
// both routes already follow. Every change is logged with its reason (`object_replay`).
// [j2] object_replay = auto (default) | 0 | 1: 0 and 1 hold it off or on by hand, for diagnosis.
#include "core/replay_governor.hpp"
#include "core/referee_belief.hpp"
#include "core/referee_kind.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/memory_watch.hpp"
#include "host_dx12/diag/referee_ledger.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/settings.hpp"
#include <atomic>
#include <cstdint>

namespace na::replay_auto {

struct Shown { bool automatic = false, on = false; replay_governor::Why why = replay_governor::Why::Starting; uint32_t fps = 0; int32_t unmeasured_pct = -1; };
inline std::atomic<uint64_t>& Packed() { static std::atomic<uint64_t> v{0}; return v; }
inline Shown Get()
{
    const uint64_t p = Packed().load(std::memory_order_relaxed);
    Shown s;
    s.automatic = (p & 1) != 0; s.on = (p & 2) != 0;
    s.why = replay_governor::Why(uint32_t(p >> 2) & 15u);
    s.fps = uint32_t(p >> 8) & 0xFFFFu;
    s.unmeasured_pct = int32_t(uint32_t(p >> 24) & 0xFFu) - 1;
    return s;
}

// What replay knows: `movers` the draws that move by themselves now (-1: it cannot say), `reports` the comparisons it has made so far.
struct Known { int64_t movers = -1; uint64_t reports = 0; };
// `native11`: the caller is the native DirectX 11 route. While it calls, the DirectX 12 side's calls are
// not counted (both run on that route, and one game frame must count once). `able`: replay could feed
// DLAA now (it is running on the scene, and nothing about the route stands in the way).
inline void Frame(bool native11, bool able, Known (*ask)())
{
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;
    if (busy.test_and_set(std::memory_order_acquire)) return;
    struct Release { ~Release() { busy.clear(std::memory_order_release); } } release;
    static replay_governor::Governor governor;
    static replay_governor::FrameClock clock;
    static uint64_t last_flow[2] = {}; // unmeasured, all
    static bool last_total = false;
    static bool was_automatic = false;
    static int scouting_lane = -1;
    static unsigned scouting_windows = 0;
    const auto finish_scout = [&](bool dx12, bool kept) {
        if (scouting_lane < 0) return;
        referee_ledger::Judge(referee::Control::ObjectReplay, dx12, kept ? 1u : 0u, false, false);
        scouting_lane = -1;
        scouting_windows = 0;
    };
    auto& set = settings::Get();
    const bool automatic = set.j2_object_replay_auto.load(std::memory_order_relaxed) != 0;
    if (!automatic) {
        if (was_automatic) {
            finish_scout(scouting_lane == 1, governor.On());
            was_automatic = false;
            governor = replay_governor::Governor();
            clock = {};
            Packed().store(0, std::memory_order_relaxed);
        }
        return;
    }
    if (!set.referee_enabled.load(std::memory_order_relaxed)) {
        if (was_automatic) {
            finish_scout(scouting_lane == 1, false);
            governor = replay_governor::Governor();
            clock = {};
            was_automatic = false;
        }
        set.j2_draw_replay.store(0, std::memory_order_relaxed);
        Packed().store(0, std::memory_order_relaxed);
        return;
    }
    uint32_t fps = 0;
    const auto sample = clock.Frame(native11, GetTickCount64(), fps);
    using Sample = replay_governor::FrameClock::Sample;
    if (sample == Sample::Skip) return;
    // Flow's unmeasured share over this second's completed pairs.
    const auto cf = j2::compute_flow::GetStats();
    uint64_t unmeasured, all;
    if (cf.total_mode) { // no camera: measure codes 1, 6 (nothing known), 2, 3, 4, 5 (not measurable) against 0 and 7 (measured)
        unmeasured = cf.total_sum[1] + cf.total_sum[2] + cf.total_sum[3] + cf.total_sum[4] + cf.total_sum[5] + cf.total_sum[6];
        all = unmeasured + cf.total_sum[0] + cf.total_sum[7];
    } else {             // camera: accepted and small are measured; invalid, cost, offscreen, image, flicker are not
        unmeasured = cf.sum[1] + cf.sum[3] + cf.sum[4] + cf.sum[5] + cf.sum[6];
        all = unmeasured + cf.sum[0] + cf.sum[2];
    }
    int32_t pct = -1;
    if (last_total == bool(cf.total_mode) && all > last_flow[1] && unmeasured >= last_flow[0] &&
        unmeasured - last_flow[0] <= all - last_flow[1])
        pct = int32_t(((unmeasured - last_flow[0]) * 100) / (all - last_flow[1]));
    last_flow[0] = unmeasured; last_flow[1] = all;
    last_total = bool(cf.total_mode);
    if (sample == Sample::Baseline) {
        if (scouting_lane >= 0) finish_scout(scouting_lane == 1, false);
        governor.BreakSequence();
        if (!was_automatic) eventlog::Emit("object_replay", "Referee is measuring game frames and optical-flow coverage");
        was_automatic = true;
        set.j2_draw_replay.store(governor.On() ? 1u : 0u, std::memory_order_relaxed);
        Packed().store(1u | (governor.On() ? 2u : 0u) | (uint64_t(governor.Reason()) << 2), std::memory_order_relaxed);
        return;
    }
    static uint64_t compared = 0;
    int64_t known = -1;
    if (governor.On()) {
        const Known now = ask();
        known = now.movers == 0 && now.reports == compared ? replay_governor::kNothingCompared : now.movers;
        compared = now.reports;
    }
    // VARIANT: replay/sparse-interface
    constexpr auto flat_panel = referee::Bit(referee::Trait::LowTexture) | referee::Bit(referee::Trait::Interface);
    const bool sparse_interface = (referee::belief::Traits() & flat_panel) == flat_panel;
    auto proposed = governor;
    const bool proposed_change = proposed.Step(fps, pct, known, sparse_interface, na::memory_watch::Short(), able);
    using referee::Control;
    const unsigned lane = native11 ? 0u : 1u;
    if (proposed_change && proposed.On() &&
        !referee_ledger::BeginChange(Control::ObjectReplay, lane, governor.On(), "flow leaves motion unmeasured and frame time allows a replay trial"))
        return;
    const bool changed = proposed_change;
    if (!governor.On() && proposed.On()) {
        scouting_lane = int(lane);
        scouting_windows = 0;
    } else if (scouting_lane >= 0 && (!proposed.On() || ++scouting_windows >= replay_governor::Params{}.fps_seconds)) {
        finish_scout(!native11, proposed.On());
    }
    governor = proposed;
    set.j2_draw_replay.store(governor.On() ? 1u : 0u, std::memory_order_relaxed);
    referee_ledger::Judge(Control::ObjectReplay, !native11, governor.On() ? 1u : 0u, scouting_lane >= 0, false);
    Packed().store(1u | (governor.On() ? 2u : 0u) | (uint64_t(governor.Reason()) << 2) | (uint64_t(fps > 0xFFFFu ? 0xFFFFu : fps) << 8) |
                   (uint64_t(uint32_t(pct + 1) & 0xFFu) << 24), std::memory_order_relaxed);
    if (changed)
        eventlog::Emit("object_replay", "%s: %s (fps=%u unmeasured_by_flow=%d%% movers=%lld rest_s=%u frame_rate_stops=%u)",
                       governor.On() ? "ON" : "OFF", replay_governor::Name(governor.Reason()), fps, pct,
                       static_cast<long long>(known), governor.RestLeft(), governor.FpsStops());
}

} // namespace na::replay_auto
