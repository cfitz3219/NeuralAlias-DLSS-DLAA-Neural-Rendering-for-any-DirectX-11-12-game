#pragma once
// The Referee's choice of optical flow engine for this game (core/referee_flow_ladder.hpp), fed and applied
// for both APIs from one place: called once per frame the route evaluates, after its motion is recorded.
// It reads the flow's own counters every sixth frame (no extra GPU work; one reading = one sample of the ladder), holds NVIDIA's engine back when the ladder says
// AMD (j2::flow::SetHeld), and remembers the verdict per game install (Referee memory, named choices
// "flow.engine2.nvidia" / "flow.engine2.amd"; the first names
// are left behind with the verdicts build 154ab8da saved from opening screens; a new build or runtime starts the record afresh).
#include "core/referee_flow_ladder.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/settings.hpp"
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace na::flow_ladder {

namespace detail {
struct State {
    std::mutex m;
    referee::FlowLadder ladder;
    bool started = false, noted = false;
    LARGE_INTEGER hz{}, last{};
    double frame_ms_sum = 0; uint32_t frames = 0, calls = 0;
    uint64_t sum[7]{}, total[8]{}, sum_pairs = 0, total_pairs = 0;
    double cost_frame_ms_sum = 0, cost_since_ms = 0; uint32_t cost_frames = 0; // log only: flow_engine_cost
};
inline State& Get() { static State s; return s; }
inline const char* Name(referee::FlowLadder::Engine e) { return e == referee::FlowLadder::Engine::Nvidia ? "nvidia" : "amd"; }
inline void Apply(State& s, bool dx12, const char* what)
{
    const auto& l = s.ladder;
    const auto& t = l.Numbers();
    const bool amd = l.Running() == referee::FlowLadder::Engine::Amd;
    if (amd != j2::flow::Held()) j2::flow::SetHeld(amd, amd ? "The Referee's engine choice: AMD's search measures this game." : nullptr);
    const auto& r = l.Rules();
    na::eventlog::Emit("flow_ladder", "api=%s %s engine=%s settled=%d why=\"%s\" nvidia_ms=%.2f nvidia_share=%.3f amd_ms=%.2f distorted=%.2f changes=%u "
                       "marks{cost_share=%.2f cost_floor_ms=%.1f amd_cheaper=%.2f fail_share=%.2f fail_pairs=%.2f window=%u}",
                       dx12 ? "dx12" : "dx11", what, Name(l.Running()), l.Settled() ? 1 : 0, l.Reason(), t.nvidia_ms, t.nvidia_share, t.amd_ms,
                       t.distorted, t.changes, r.cost_share, r.cost_floor_ms, r.amd_cheaper, r.fail_share, r.fail_pairs, r.window_pairs);
    if (l.Settled() && !s.noted) { // remembered once per launch, the verdict only
        s.noted = true;
        referee::memory::NoteChoice(dx12, amd ? "flow.engine2.amd" : "flow.engine2.nvidia", true);
    }
}
} // namespace detail

inline void Frame(bool dx12)
{
    if (!settings::Get().flow_engine_ladder.load(std::memory_order_relaxed)) return;
    if (!j2::flow::Enabled()) return; // NVIDIA's flow is switched off for this game: the AMD search measures, nothing to decide
    auto& s = detail::Get();
    std::lock_guard<std::mutex> lock(s.m);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!s.started) {
        s.started = true;
        QueryPerformanceFrequency(&s.hz);
        s.last = now;
        using H = referee::Memory::Hint;
        if (referee::memory::ChoiceHint(dx12, "flow.engine2.amd") == H::Preferred) {
            s.ladder.Remembered(referee::FlowLadder::Engine::Amd); s.noted = true; detail::Apply(s, dx12, "remembered");
        } else if (referee::memory::ChoiceHint(dx12, "flow.engine2.nvidia") == H::Preferred) {
            s.ladder.Remembered(referee::FlowLadder::Engine::Nvidia); s.noted = true; detail::Apply(s, dx12, "remembered");
        } else {
            detail::Apply(s, dx12, "first launch with this build: watching");
        }
        return;
    }
    const double dt = s.hz.QuadPart ? double(now.QuadPart - s.last.QuadPart) * 1000.0 / double(s.hz.QuadPart) : 0;
    s.last = now;
    if (dt > 0 && dt < 250) { s.frame_ms_sum += dt; ++s.frames; } // a pause (menu, loading) is no frame time
    // Log only, and no part of any verdict: what the engine that measures costs now, told every few seconds, also
    // once the ladder has settled. A verdict remembered from an earlier launch is otherwise never seen beside
    // today's cost and today's frame time.
    if (dt > 0 && dt < 250) { s.cost_frame_ms_sum += dt; ++s.cost_frames; s.cost_since_ms += dt; }
    if (s.cost_since_ms >= 5000 && s.cost_frames) {
        const auto engine = j2::flow::GetStats();
        const auto stage = j2::compute_flow::GetStats();
        const bool nvidia = s.ladder.Running() == referee::FlowLadder::Engine::Nvidia && !j2::flow::Held() && engine.enabled && !engine.latched;
        const double frame = s.cost_frame_ms_sum / s.cost_frames;
        const double motion = stage.ms + (nvidia ? double(engine.ms_last) : 0.0);
        const double share = frame > 0 ? motion / frame : 0;
        const auto& r = s.ladder.Rules();
        na::eventlog::Emit("flow_engine_cost", "api=%s engine=%s settled=%d motion_stage_ms=%.2f nvidia_engine_ms=%.2f nvidia_engine_avg_ms=%.2f "
                           "motion_ms=%.2f frame_ms=%.2f share=%.3f over_marks=%d marks{cost_share=%.2f cost_floor_ms=%.1f} "
                           "why=\"the card's time for measuring motion on our own queue: the motion stage, and with NVIDIA's engine its encode, "
                           "the engine and the queue's wait for it; over_marks says whether this cost would be called extraordinary "
                           "by the ladder's cost marks today; this line decides nothing\"",
                           dx12 ? "dx12" : "dx11", nvidia ? "nvidia" : "amd", s.ladder.Settled() ? 1 : 0, stage.ms,
                           nvidia ? double(engine.ms_last) : 0.0, nvidia ? double(engine.ms_avg) : 0.0, motion, frame, share,
                           share > r.cost_share && motion > r.cost_floor_ms ? 1 : 0, r.cost_share, r.cost_floor_ms);
        s.cost_frame_ms_sum = 0; s.cost_frames = 0; s.cost_since_ms = 0;
    }
    if (s.ladder.Settled() || ++s.calls % 6u != 0u) return;       // the counters are read every sixth frame
    // Steps 1 and 2: the engine is not offered here, or it was switched off (failed, or stood down because it
    // could not keep up): AMD, for good.
    const auto nf = j2::flow::GetStats();
    if (nf.enabled && nf.latched) {
        if (s.ladder.NvidiaCannot(nf.reason) || s.ladder.Settled()) detail::Apply(s, dx12, "nvidia_cannot");
        return;
    }
    const auto cf = j2::compute_flow::GetStats();
    const uint64_t pairs = (cf.sum_pairs - s.sum_pairs) + (cf.total_sum_pairs - s.total_pairs);
    if (!pairs || !s.frames) return;
    double d[8]{}, all = 0, c[7]{}, call = 0;
    for (int k = 0; k < 8; ++k) { d[k] = double(cf.total_sum[k] - s.total[k]); all += d[k]; s.total[k] = cf.total_sum[k]; }
    for (int k = 0; k < 7; ++k) { c[k] = double(cf.sum[k] - s.sum[k]); call += c[k]; s.sum[k] = cf.sum[k]; }
    s.sum_pairs = cf.sum_pairs; s.total_pairs = cf.total_sum_pairs;
    referee::FlowLadder::Pair p;
    p.frame_ms = s.frame_ms_sum / s.frames;
    s.frame_ms_sum = 0; s.frames = 0;
    // The motion's GPU cost with the engine that measured: the motion stage, and for NVIDIA its encode and
    // engine up to the point the motion stage reads its vectors (TakeGrid's timing).
    const bool nvidia = s.ladder.Running() == referee::FlowLadder::Engine::Nvidia && !j2::flow::Held();
    p.motion_ms = cf.ms + (nvidia ? double(nf.ms_last) : 0.0);
    if (all > 0) { // no camera: share told nothing (the picture contradicted every guess); moving when the screen moves
        p.fail_share = (d[1] + d[6]) / all;
        p.moving = cf.screen_last_valid && std::hypot(cf.screen_theta[0], cf.screen_theta[3]) > 1.0f;
    } else if (call > 0) { // behind a camera: residuals refused by the picture (invalid, cost, image) of those judged
        const double judged = call - c[4];
        p.fail_share = judged > 0 ? (c[1] + c[3] + c[5]) / judged : 0;
        p.moving = judged > 0 && (c[0] + c[3] + c[5]) / judged > 0.05;
    }
    p.picture = 1u + settings::Get().j2_fold_mode.load(std::memory_order_relaxed); // the level asked for: DLAA's and a level's costs are never mixed
    if (s.ladder.Observe(p) || s.ladder.Settled()) detail::Apply(s, dx12, "verdict");
}

} // namespace na::flow_ladder
