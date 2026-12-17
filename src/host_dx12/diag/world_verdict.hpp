#pragma once
// The world drawn small, decided once per level (core/referee_world_verdict.hpp): the steps both APIs take
// the same way, with their logs. DX11: native11/provider.cpp (WorldRouteFrame). DX12: scale/auto_scene.cpp
// (WorldPresent). Called on the presenting thread, under each route's own lock.
#include "core/referee_world_verdict.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_recovery.hpp"

#include <cstdio>

namespace na::referee {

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

// The level stays on the shaders method for the rest of the run, and the reason is remembered for this game.
// False when the level was already decided Fold.
inline bool FoldWorldLevel(WorldVerdicts& v, bool dx12, uint32_t level, const char* code, const char* why)
{
    if (!v.Decide(level, WorldVerdict::Fold, code, why)) return false;
    if (v.trial_level == level) { v.trial.Stop(); v.trial_level = 0; }
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=fold remembered=0 code=%s why=\"%s\"", level, code, why);
    memory::NoteWorldVerdict(dx12, level, false, code);
    return true;
}

// world/speed-trial. Called once per presented frame of `level` before the coming frame is planned.
// `trial_frame`: the frame that ended was planned as part of the live route at this level (small, or a Fold
// block of the trial). Returns the verdict this call gave, Open for none.
inline WorldVerdict WorldTrialFrame(WorldVerdicts& v, bool dx12, uint32_t level, bool trial_frame, double interval_ms)
{
    if (!v.trial.Running()) return WorldVerdict::Open;
    if (v.trial_level != level || !trial_frame) {
        // The route stopped being live (another level, a frame held as a whole, a new world): the timing
        // would compare different things. It starts again from the first block when the level is live again.
        eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=abandoned block=%u frame_in_block=%u why=\"%s\"", v.trial_level, v.trial.Block(),
                       v.trial.InBlock(), v.trial_level != level ? "another level was asked for" : "the route stopped being live at this level before the trial ended");
        v.trial.Stop();
        v.trial_level = 0;
        return WorldVerdict::Open;
    }
    const uint32_t block = v.trial.Block();
    v.trial.Frame(interval_ms);
    if (v.trial.Running()) {
        if (v.trial.Block() != block)
            eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=block block=%u shows=%s", level, v.trial.Block(), v.trial.SmallNow() ? "small" : "fold");
        return WorldVerdict::Open;
    }
    const bool keep = v.trial.KeepSmall();
    char why[200];
    std::snprintf(why, sizeof why, "timing trial: median frame interval %.2f ms drawn small, %.2f ms with the shaders method; drawn small is kept only when at least %.0f %% faster",
                  v.trial.SmallMedian(), v.trial.FoldMedian(), double(WorldSpeedTrial::kGain) * 100.0);
    eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=done small_ms=%.2f fold_ms=%.2f small_samples=%u fold_samples=%u verdict=%s",
                   level, v.trial.SmallMedian(), v.trial.FoldMedian(), v.trial.SmallSamples(), v.trial.FoldSamples(), keep ? "small" : "fold");
    v.trial_level = 0;
    if (!keep) {
        FoldWorldLevel(v, dx12, level, "slower", why);
        return WorldVerdict::Fold;
    }
    v.Decide(level, WorldVerdict::Small, "", why);
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=small remembered=0 why=\"%s\"", level, why);
    memory::NoteWorldVerdict(dx12, level, true, nullptr);
    return WorldVerdict::Small;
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
