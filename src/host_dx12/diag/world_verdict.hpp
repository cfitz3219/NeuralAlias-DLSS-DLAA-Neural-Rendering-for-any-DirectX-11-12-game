#pragma once
// The world drawn small, decided once per level (core/referee_world_verdict.hpp): the steps both APIs take
// the same way, with their logs. DX11: native11/provider.cpp (WorldRouteFrame). DX12: scale/auto_scene.cpp
// (WorldPresent). Called on the presenting thread, under each route's own lock.
#include "core/referee_world_verdict.hpp"
#include "host_dx12/diag/event_log.hpp"
#include "host_dx12/diag/referee_recovery.hpp"
#include "host_dx12/settings.hpp"

#include <atomic>
#include <cstdio>

namespace na::referee {

// A new reader of a full-size picture met while the route is live is looked at (two full-size comparison frames
// on screen) at most once in this many frames (settings world_relook_gap, 3600 by default); one met sooner waits on
// the Fold for the next look.
inline uint64_t WorldRelookGapFrames() { return na::settings::Get().world_relook_gap.load(std::memory_order_relaxed); }

// TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
// The method picked in the menu (settings world_method). Only Automatic decides, remembers or ends anything: a
// verdict is never given, read or kept while a method is picked by hand, so going back to Automatic carries on
// where it was.
inline bool WorldMethodAutomatic() { return na::settings::WorldMethod() == na::settings::kWorldMethodAutomatic; }
inline bool WorldMethodDrawnSmall() { return na::settings::WorldMethod() == na::settings::kWorldMethodDrawnSmall; }
// A level decided Fold for this run, unless the world drawn small is picked by hand (it is drawn small anyway).
inline bool WorldFoldedNow(const WorldVerdicts& v, uint32_t level) { return v.Folded(level) && !WorldMethodDrawnSmall(); }
// Called once per presented frame by either route: the log is told once when the method changes.
inline void NoteWorldMethod()
{
    static std::atomic<uint32_t> told{na::settings::kWorldMethodAutomatic};
    const uint32_t now = na::settings::WorldMethod();
    if (told.exchange(now, std::memory_order_relaxed) == now) return;
    if (now == na::settings::kWorldMethodDrawnSmall)
        eventlog::Emit("world_method", "mode=small why=\"forced from the menu for comparison\"");
    else if (now == na::settings::kWorldMethodFold)
        eventlog::Emit("world_method", "mode=fold why=\"forced from the menu for comparison\"");
    else
        eventlog::Emit("world_method", "mode=automatic why=\"chosen from the menu: the usual rules again\"");
}

inline const char* WorldVerdictEvent(bool dx12) { return dx12 ? "dx12_world_verdict" : "native11_world_verdict"; }
inline const char* WorldTrialEvent(bool dx12) { return dx12 ? "dx12_world_trial" : "native11_world_trial"; }

// Once per level and run: what an earlier launch of this game decided about the level (memory::NoteWorldVerdict).
inline void RecallWorldVerdict(WorldVerdicts& v, bool dx12, uint32_t level)
{
    if (!level || level >= WorldVerdicts::kLevels) return;
    if (!WorldMethodAutomatic()) return; // TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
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

// The level stays on the shaders method for the rest of the run. `remember`: the reason is also kept for this
// game (a frame that mixed, a slower timing). A reason that says nothing lasting about the game (a new reader met
// too soon after the last look) is not kept: the next launch tries again. False when already decided Fold, or
// when a method is picked by hand in the menu (nothing is ended then).
inline bool FoldWorldLevel(WorldVerdicts& v, bool dx12, uint32_t level, const char* code, const char* why, bool remember = true)
{
    // TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
    // A method picked by hand ends no level: the world drawn small stays (the Referee's picture check still holds
    // a picture that is wrong every way), or the Fold shows anyway.
    if (!WorldMethodAutomatic()) return false;
    if (!v.Decide(level, WorldVerdict::Fold, code, why)) return false;
    if (v.trial_level == level) { v.trial.Stop(); v.trial_level = 0; }
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=fold remembered=0 kept_for_game=%d code=%s why=\"%s\"", level, remember ? 1 : 0, code, why);
    if (remember) memory::NoteWorldVerdict(dx12, level, false, code);
    return true;
}

// world/speed-trial. Called once per presented frame of `level` before the coming frame is planned.
// `trial_frame`: the frame that ended was planned as part of the live route at this level (small, or a Fold
// block of the trial). Returns the verdict this call gave, Open for none.
inline WorldVerdict WorldTrialFrame(WorldVerdicts& v, bool dx12, uint32_t level, bool trial_frame, double interval_ms)
{
    if (!v.trial.Running()) return WorldVerdict::Open;
    if (!WorldMethodAutomatic()) {
        // TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
        // A method picked by hand: the trial ends unfinished, nothing is decided. Back on Automatic it starts again.
        eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=abandoned block=%u frame_in_block=%u why=\"%s\"", v.trial_level, v.trial.Block(),
                       v.trial.InBlock(), "a method was picked by hand in the menu");
        v.trial.Stop();
        v.trial_level = 0;
        return WorldVerdict::Open;
    }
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
        return WorldVerdict::Open;
    }
    if (v.trial_level != level) {
        // Another level was asked for: the timing would compare different things. It starts again from the
        // first block when this level is live again.
        eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=abandoned block=%u frame_in_block=%u why=\"%s\"", v.trial_level, v.trial.Block(),
                       v.trial.InBlock(), "another level was asked for");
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
    std::snprintf(why, sizeof why, "timing trial: median frame interval %.2f ms drawn small, %.2f ms with the shaders method; drawn small is kept unless it is more than %.0f %% slower "
                  "(it runs whatever limits the game; a tie is normal when the processor or a frame cap sets the pace)",
                  v.trial.SmallMedian(), v.trial.FoldMedian(), double(WorldSpeedTrial::kTie) * 100.0);
    eventlog::Emit(WorldTrialEvent(dx12), "level=%u state=done small_ms=%.2f fold_ms=%.2f small_samples=%u fold_samples=%u verdict=%s",
                   level, v.trial.SmallMedian(), v.trial.FoldMedian(), v.trial.SmallSamples(), v.trial.FoldSamples(), keep ? (v.trial.Tied() ? "small-tied" : "small") : "fold");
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
    if (!WorldMethodAutomatic()) return false; // TEMPORARY: comparison control, remove before merge (Cort 2026-12-16)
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
