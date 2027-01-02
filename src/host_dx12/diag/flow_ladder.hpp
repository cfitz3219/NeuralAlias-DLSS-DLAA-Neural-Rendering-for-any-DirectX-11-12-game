#pragma once
// The Referee's choice of optical flow engine for this game (core/referee_flow_ladder.hpp), fed and applied
// for both APIs from one place: called once per frame the route evaluates, after its motion is recorded.
// It reads the flow's own counters every tenth of a second (no extra GPU work; one reading = one sample of the ladder), holds NVIDIA's engine back when the ladder says
// AMD (j2::flow::SetHeld), and remembers each picture's verdict per game install (Referee memory, named choices
// "flow.engine4.p<picture>.amd" / ".nvidia-tried" / ".nvidia"). The record outlives an update, so a verdict taken by an
// earlier rule is left behind by its name: "flow.engine3" counted plain spots as failures (referee/plain-is-not-failing),
// the names before it held one verdict for every picture.
// NVIDIA's engine that gives up ends its part for the rest of this launch (no cycling). What is remembered of it:
// "flow.nvidia.never" when this card cannot have it at all, and "flow.nvidia.runs", kept = launches in which it measured
// for a good while, harm = launches in which it stopped. One launch that stopped does not decide the next
// (FlowLadder::KeepsStopping). "flow.engine3.cannot" held both as one and for good: left behind.
#include "core/asked_for.hpp"
#include "core/referee_flow_ladder.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/j2/compute_flow.hpp"
#include "host_dx12/j2/j2_flow.hpp"
#include "host_dx12/j2/live_dlaa.hpp"
#include "host_dx12/settings.hpp"
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <mutex>

namespace na::flow_ladder {

namespace detail {
struct State {
    std::mutex m;
    referee::FlowLadder ladder;
    bool started = false, cannot_noted = false, worked_noted = false;
    uint32_t nvidia_frames = 0; // frames NVIDIA's engine measured in this launch
    uint32_t noted = 0; // one bit per picture whose verdict this launch has put in the record (or took from it)
    LARGE_INTEGER hz{}, last{};
    double frame_ms_sum = 0, since_read_ms = 0; uint32_t frames = 0;
    uint64_t sum[7]{}, total[8]{}, plain = 0, sum_pairs = 0, total_pairs = 0;
    bool other = false, measured = false; // a frame since the last reading was not measured by the engine chosen; NVIDIA measured the last one
    double cost_frame_ms_sum = 0, cost_since_ms = 0; uint32_t cost_frames = 0; // log only: flow_engine_cost
};
inline State& Get() { static State s; return s; }
inline const char* Name(referee::FlowLadder::Engine e) { return e == referee::FlowLadder::Engine::Nvidia ? "nvidia" : "amd"; }
inline const char* Name(referee::FlowLadder::Verdict v)
{
    using V = referee::FlowLadder::Verdict;
    return v == V::Amd ? "amd" : v == V::NvidiaTried ? "nvidia-tried" : v == V::NvidiaOrdinary ? "nvidia" : "none";
}
// The record's name of one picture's verdict.
inline const char* Choice(char (&text)[48], uint32_t picture, referee::FlowLadder::Verdict v)
{
    std::snprintf(text, sizeof text, "flow.engine4.p%u.%s", picture, Name(v));
    return text;
}
constexpr const char* kNeverChoice = "flow.nvidia.never";
constexpr const char* kRunsChoice = "flow.nvidia.runs";
constexpr uint32_t kWorkedFrames = 3600; // about a minute of play
// Every sixth frame it was: a window of the ladder then held 5 s of play at 60 fps and 1.9 s at 157.
constexpr double kReadingMs = 100;
inline void Apply(State& s, bool dx12, const char* what)
{
    const auto& l = s.ladder;
    const auto& t = l.Numbers();
    const bool amd = l.Running() == referee::FlowLadder::Engine::Amd;
    if (amd != j2::flow::Held()) j2::flow::SetHeld(amd, amd ? "The Referee's engine choice: AMD's search measures this game." : nullptr);
    const auto& r = l.Rules();
    const uint32_t picture = l.Picture();
    na::eventlog::Emit("flow_ladder", "api=%s %s picture=%u engine=%s settled=%d verdict=%s why=\"%s\" nvidia_ms=%.2f nvidia_share=%.3f amd_ms=%.2f "
                       "distorted=%.2f nvidia_fail=%.3f amd_fail=%.3f nvidia_plain=%.3f amd_plain=%.3f changes=%u "
                       "marks{cost_share=%.2f cost_floor_ms=%.1f amd_cheaper=%.2f fail_share=%.2f fail_pairs=%.2f fail_worse=%.2f window=%u}",
                       dx12 ? "dx12" : "dx11", what, picture, Name(l.Running()), l.Settled() ? 1 : 0, Name(l.VerdictFor(picture)), l.Reason(),
                       t.nvidia_ms, t.nvidia_share, t.amd_ms, t.distorted, t.nvidia_fail, t.amd_fail, t.nvidia_plain, t.amd_plain, t.changes,
                       r.cost_share, r.cost_floor_ms, r.amd_cheaper, r.fail_share, r.fail_pairs, r.fail_worse, r.window_pairs);
    // Remembered once per launch and picture, the verdict only.
    if (l.Cannot()) {
        // Noted where it happened (Frame): why it cannot decides what the next launch does.
    } else if (l.Settled() && l.VerdictFor(picture) != referee::FlowLadder::Verdict::None && !(s.noted & (1u << picture))) {
        s.noted |= 1u << picture;
        char name[48];
        referee::memory::NoteChoice(dx12, Choice(name, picture, l.VerdictFor(picture)), true);
    }
}
// The picture played now is named to the ladder with what the record holds for it. A verdict from an
// earlier launch is taken as it is (and not written again).
inline void PlayPicture(State& s, bool dx12, uint32_t picture)
{
    using L = referee::FlowLadder;
    using H = referee::Memory::Hint;
    if (picture >= L::kPictures) picture = 0;
    if (s.ladder.Cannot() || (s.started && picture == s.ladder.Picture())) return;
    L::Verdict earlier = L::Verdict::None;
    if (s.ladder.VerdictFor(picture) == L::Verdict::None) {
        char name[48];
        for (const L::Verdict v : {L::Verdict::Amd, L::Verdict::NvidiaTried, L::Verdict::NvidiaOrdinary})
            if (referee::memory::ChoiceHint(dx12, Choice(name, picture, v)) == H::Preferred) { earlier = v; break; }
        if (earlier != L::Verdict::None) s.noted |= 1u << picture;
    }
    if (s.ladder.Play(picture, earlier)) Apply(s, dx12, earlier != L::Verdict::None ? "remembered" : "picture");
}
} // namespace detail

// `nvidia_measured`: this frame's motion came from NVIDIA's engine. With NVIDIA chosen, AMD's search still measures a frame
// NVIDIA has no pair for: under FSR, where the game draws everything in one batch, in the first frames of a size. Such
// frames say nothing about NVIDIA. They used to be booked to it: AMD was then tried against AMD, and the outcome was
// remembered for this game.
inline void Frame(bool dx12, bool nvidia_measured)
{
    if (!settings::Get().flow_engine_ladder.load(std::memory_order_relaxed)) return;
    if (!j2::flow::Enabled()) return; // NVIDIA's flow is switched off for this game: the AMD search measures, nothing to decide
    auto& s = detail::Get();
    std::lock_guard<std::mutex> lock(s.m);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    // The level asked for: DLAA's and a level's costs are never mixed, and each has its own verdict.
    // With the smaller window the Fold is off, so its setting alone says DLAA at every level.
    const uint32_t picture = asked::CostOf(j2::SmallWindowLevel(), settings::Get().j2_fold_mode.load(std::memory_order_relaxed));
    if (!s.started) {
        QueryPerformanceFrequency(&s.hz);
        s.last = now;
        const auto runs = referee::memory::ChoiceCount(dx12, detail::kRunsChoice);
        const bool never = referee::memory::ChoiceHint(dx12, detail::kNeverChoice) == referee::Memory::Hint::Preferred;
        if (never || referee::FlowLadder::KeepsStopping(runs.harm, runs.kept)) {
            s.cannot_noted = true;
            s.ladder.NvidiaCannot(never ? "remembered from an earlier launch: NVIDIA's engine cannot run on this card"
                                        : "remembered from earlier launches: NVIDIA's engine keeps stopping in this game");
            detail::Apply(s, dx12, "remembered");
        } else {
            detail::PlayPicture(s, dx12, picture);
        }
        s.started = true;
        return;
    }
    const double dt = s.hz.QuadPart ? double(now.QuadPart - s.last.QuadPart) * 1000.0 / double(s.hz.QuadPart) : 0;
    s.last = now;
    if (dt > 0 && dt < 250) { s.frame_ms_sum += dt; ++s.frames; } // a pause (menu, loading) is no frame time
    s.measured = nvidia_measured;
    if (nvidia_measured && !s.worked_noted && ++s.nvidia_frames >= detail::kWorkedFrames) {
        s.worked_noted = true;
        referee::memory::NoteChoice(dx12, detail::kRunsChoice, true);
    }
    s.other |= !nvidia_measured && s.ladder.Running() == referee::FlowLadder::Engine::Nvidia;
    // Log only, and no part of any verdict: what the engine that measures costs now, told every few seconds, also
    // once the ladder has settled. A verdict remembered from an earlier launch is otherwise never seen beside
    // today's cost and today's frame time.
    if (dt > 0 && dt < 250) { s.cost_frame_ms_sum += dt; ++s.cost_frames; s.cost_since_ms += dt; }
    if (s.cost_since_ms >= 5000 && s.cost_frames) {
        const auto engine = j2::flow::GetStats();
        const auto stage = j2::compute_flow::GetStats();
        const bool nvidia = s.measured && !j2::flow::Held() && engine.enabled && !engine.latched;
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
    if (s.ladder.Cannot() || (s.since_read_ms += dt) < detail::kReadingMs) return; // the counters are read every tenth of a second
    s.since_read_ms = 0;
    // Steps 1 and 2: the engine is not offered here, or it was switched off (failed, or stood down because it
    // could not keep up): AMD, for the rest of this launch, on every picture.
    const auto nf = j2::flow::GetStats();
    if (nf.enabled && nf.latched) {
        s.ladder.NvidiaCannot(nf.reason);
        if (!s.cannot_noted) {
            s.cannot_noted = true;
            referee::memory::NoteChoice(dx12, nf.cannot ? detail::kNeverChoice : detail::kRunsChoice, nf.cannot != 0);
        }
        detail::Apply(s, dx12, "nvidia_cannot");
        return;
    }
    detail::PlayPicture(s, dx12, picture); // another level: its own verdict, or NVIDIA's engine watched afresh
    if (s.ladder.Settled()) { s.other = true; return; } // a picture judged after this one starts with numbers of its own
    const auto cf = j2::compute_flow::GetStats();
    // A reading that is not the chosen engine's, or whose counters started over (a device made anew), is not judged:
    // the next one counts from here.
    bool skip = s.other || cf.sum_pairs < s.sum_pairs || cf.total_sum_pairs < s.total_pairs || cf.sum_plain < s.plain;
    for (int k = 0; k < 8; ++k) skip |= cf.total_sum[k] < s.total[k];
    for (int k = 0; k < 7; ++k) skip |= cf.sum[k] < s.sum[k];
    if (skip) {
        for (int k = 0; k < 8; ++k) s.total[k] = cf.total_sum[k];
        for (int k = 0; k < 7; ++k) s.sum[k] = cf.sum[k];
        s.sum_pairs = cf.sum_pairs; s.total_pairs = cf.total_sum_pairs; s.plain = cf.sum_plain;
        s.frame_ms_sum = 0; s.frames = 0; s.other = false;
        return;
    }
    const uint64_t pairs = (cf.sum_pairs - s.sum_pairs) + (cf.total_sum_pairs - s.total_pairs);
    if (!pairs || !s.frames) return;
    double d[8]{}, all = 0, c[7]{}, call = 0; // all: judged without a camera; call: behind one
    for (int k = 0; k < 8; ++k) { d[k] = double(cf.total_sum[k] - s.total[k]); all += d[k]; s.total[k] = cf.total_sum[k]; }
    for (int k = 0; k < 7; ++k) { c[k] = double(cf.sum[k] - s.sum[k]); call += c[k]; s.sum[k] = cf.sum[k]; }
    const double plain = double(cf.sum_plain - s.plain);
    s.sum_pairs = cf.sum_pairs; s.total_pairs = cf.total_sum_pairs; s.plain = cf.sum_plain;
    referee::FlowLadder::Pair p;
    if (!(all > 0)) p = referee::FlowLadder::BehindCamera(c, plain);
    p.frame_ms = s.frame_ms_sum / s.frames;
    s.frame_ms_sum = 0; s.frames = 0;
    // The motion's GPU cost with the engine that measured: the motion stage, and for NVIDIA its encode and
    // engine up to the point the motion stage reads its vectors (TakeGrid's timing).
    const bool nvidia = s.ladder.Running() == referee::FlowLadder::Engine::Nvidia && !j2::flow::Held();
    p.motion_ms = cf.ms + (nvidia ? double(nf.ms_last) : 0.0);
    if (all > 0) { // no camera: share told nothing (the picture contradicted every guess); moving when the screen moves
        p.fail_share = (d[1] + d[6]) / all;
        p.moving = cf.screen_last_valid && std::hypot(cf.screen_theta[0], cf.screen_theta[3]) > 1.0f;
    }
    if (all > 0 && call > 0) p.moving = false; // the camera came or went within this reading: neither kind of check
    p.picture = s.ladder.Picture();
    if (s.ladder.Observe(p) || s.ladder.Settled()) detail::Apply(s, dx12, "verdict");
}

} // namespace na::flow_ladder
