#pragma once
// The world drawn small, decided once per level (core/referee_world_verdict.hpp): the steps both APIs take
// the same way, with their logs. DX11: native11/provider.cpp (WorldRouteFrame). DX12: scale/auto_scene.cpp
// (WorldPresent). Called on the presenting thread, under each route's own lock.
#include "core/referee_world_verdict.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/settings.hpp"

#include <cstdio>

namespace na::referee {

// A new reader of a full-size picture met while the route is live is looked at (two full-size comparison frames
// on screen) at most once in this many frames (settings world_relook_gap, 3600 by default); one met sooner waits on
// the Fold for the next look.
inline uint64_t WorldRelookGapFrames() { return na::settings::Get().world_relook_gap.load(std::memory_order_relaxed); }

inline const char* WorldVerdictEvent(bool dx12) { return dx12 ? "dx12_world_verdict" : "native11_world_verdict"; }
inline const char* WorldTrialEvent(bool dx12) { return dx12 ? "dx12_world_trial" : "native11_world_trial"; }

// Once per level and run: what an earlier launch of this game decided about the level (memory::NoteWorldVerdict).
inline void RecallWorldVerdict(WorldVerdicts& v, bool dx12, uint32_t level)
{
    if (!level || level >= WorldVerdicts::kLevels) return;
    auto& l = v.At(level);
    if (l.asked_memory) return;
    l.asked_memory = true;
    const auto remembered = memory::RememberedWorldVerdict(dx12, level);
    if (!remembered.known) return;
    // Earlier builds ended a level because the timing did not favour it. Timing no longer ends a level
    // (world/speed-trial), so such a record says nothing about this game: the level is tried afresh.
    if (!remembered.kept_small && remembered.code == "slower") {
        eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=open remembered=1 code=slower why=\"an earlier build ended this level on timing alone; timing no longer decides, the level is tried again\"", level);
        return;
    }
    char why[200];
    if (remembered.kept_small) {
        std::snprintf(why, sizeof why, "an earlier launch of this game kept the world drawn small at this level: the Referee still looks before the first small frame, no timing trial");
        v.Decide(level, WorldVerdict::Small, "", why, true);
        eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=small remembered=1 why=\"%s\"", level, why);
        return;
    }
    std::snprintf(why, sizeof why, "an earlier launch of this game ended the world drawn small at this level (%s): the level goes straight to the shaders method, no rehearsal, no comparison frames",
                  remembered.code.c_str());
    v.Decide(level, WorldVerdict::Fold, remembered.code.c_str(), why, true);
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=fold remembered=1 code=%s why=\"%s\"", level, remembered.code.c_str(), why);
}

// The level stays on the shaders method for the rest of the run. `remember`: the reason is also kept for this
// game (a frame that mixed). A reason that says nothing lasting about the game (a new reader met
// too soon after the last look) is not kept: the next launch tries again. False when already decided Fold.
inline bool FoldWorldLevel(WorldVerdicts& v, bool dx12, uint32_t level, const char* code, const char* why, bool remember = true)
{
    if (!v.Decide(level, WorldVerdict::Fold, code, why)) return false;
    if (v.trial_level == level) { v.trial.Stop(); v.trial_level = 0; }
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=fold remembered=0 kept_for_game=%d code=%s why=\"%s\"", level, remember ? 1 : 0, code, why);
    if (remember) memory::NoteWorldVerdict(dx12, level, false, code);
    return true;
}

// world/speed-trial. Called once per presented frame of `level` before the coming frame is planned.
// `trial_frame`: the frame that ended was planned as part of the live route at this level (small, or a Fold
// block of the trial). A trial that ends keeps the level small, whatever it measured.
inline void WorldTrialFrame(WorldVerdicts& v, bool dx12, uint32_t level, bool trial_frame, double interval_ms)
{
    if (!v.trial.Running()) return;
    if (v.trial_level == level && !trial_frame) {
        // The route stopped being live at this level for a while (a look at a new reader, a wait on the Fold, a
        // frame held as a whole): the trial waits. The block in progress starts again when the level is live
        // again, and the samples already taken are kept, so a game that keeps meeting new shaders still gets
        // its verdict.
        if (v.trial.InBlock()) {
            eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=paused block=%u frame_in_block=%u why=\"the route stopped being live at this level for a while; the block starts again when it is live\"",
                           level, v.trial.Block(), v.trial.InBlock());
            v.trial.Pause();
        }
        return;
    }
    if (v.trial_level != level) {
        // Another level was asked for: the timing would compare different things. It starts again from the
        // first block when this level is live again.
        eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=abandoned block=%u frame_in_block=%u why=\"%s\"", v.trial_level, v.trial.Block(),
                       v.trial.InBlock(), "another level was asked for");
        v.trial.Stop();
        v.trial_level = 0;
        return;
    }
    const uint32_t block = v.trial.Block();
    v.trial.Frame(interval_ms);
    if (v.trial.Running()) {
        if (v.trial.Block() != block)
            eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=block block=%u shows=%s", level, v.trial.Block(), v.trial.SmallNow() ? "small" : "fold");
        return;
    }
    char why[280];
    std::snprintf(why, sizeof why, "timing: median frame interval %.2f ms drawn small, %.2f ms with the shaders method (%s); the timing is only measured, a level that draws right stays small whatever holds the frame rate",
                  v.trial.SmallMedian(), v.trial.FoldMedian(), v.trial.Outcome());
    eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=done small_ms=%.2f fold_ms=%.2f small_samples=%u fold_samples=%u outcome=%s",
                   level, v.trial.SmallMedian(), v.trial.FoldMedian(), v.trial.SmallSamples(), v.trial.FoldSamples(), v.trial.Outcome());
    v.trial_level = 0;
    v.Decide(level, WorldVerdict::Small, "", why);
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=small remembered=0 why=\"%s\"", level, why);
    memory::NoteWorldVerdict(dx12, level, true, nullptr);
}

// The level is live (Referee Steady) and nothing is decided or remembered: the timing trial starts. True while
// it runs for this level.
inline bool WorldTrialBegin(WorldVerdicts& v, bool dx12, uint32_t level)
{
    if (v.Trialling(level)) return true;
    if (v.Of(level) != WorldVerdict::Open || v.trial.Running()) return false;
    v.trial.Start();
    v.trial_level = level;
    eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=start blocks=%u frames_per_block=%u settle_frames=%u why=\"first time this level qualified and nothing is remembered: "
                   "the world drawn small and the shaders method are timed against each other once (small, shaders, small, shaders)\"",
                   level, WorldSpeedTrial::kBlocks, WorldSpeedTrial::kBlockFrames, WorldSpeedTrial::kSettleFrames);
    return true;
}

} // namespace na::referee
