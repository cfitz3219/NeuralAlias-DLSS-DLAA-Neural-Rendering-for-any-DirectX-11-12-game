#pragma once
// The world drawn small, decided once per level (core/referee_world_verdict.hpp): the steps both APIs take
// the same way, with their logs. DX11: native11/provider.cpp (WorldRouteFrame). DX12: scale/auto_scene.cpp
// (WorldPresent). Called on the presenting thread, under each route's own lock.
#include "core/referee_world_check.hpp"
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

// TEMPORARY: the method chosen by hand in the menu (settings world_method).
enum class WorldMethod : uint32_t { Automatic, Small, Fold };
inline WorldMethod ChosenWorldMethod()
{
    const uint32_t v = na::settings::Get().world_method.load(std::memory_order_relaxed);
    return v == 1 ? WorldMethod::Small : v == 2 ? WorldMethod::Fold : WorldMethod::Automatic;
}

inline const char* WorldVerdictEvent(bool dx12) { return dx12 ? "dx12_world_verdict" : "native11_world_verdict"; }

// Once per level and run: what an earlier launch of this game decided about the level (memory::NoteWorldVerdict).
inline void RecallWorldVerdict(WorldVerdicts& v, bool dx12, uint32_t level)
{
    if (v.forced || !level || level >= WorldVerdicts::kLevels) return;
    auto& l = v.At(level);
    if (l.asked_memory) return;
    l.asked_memory = true;
    const auto remembered = memory::RememberedWorldVerdict(dx12, level);
    // Only a level where frames mixed is held. Earlier builds also kept "small", "slower" (a timing) and
    // "new-input": none says the picture broke, so the level is tried as usual (world/small-first).
    if (!remembered.known || remembered.kept_small || remembered.code != "mixed") return;
    char why[200];
    std::snprintf(why, sizeof why, "an earlier launch of this game ended the world drawn small at this level (%s): the level goes straight to the shaders method, no rehearsal, no comparison frames",
                  remembered.code.c_str());
    v.End(level, remembered.code.c_str(), why, true);
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=fold remembered=1 code=%s why=\"%s\"", level, remembered.code.c_str(), why);
}

// The level stays on the shaders method for the rest of the run. `remember`: the reason is also kept for this
// game (a frame that mixed). A reason that may belong to one scene only (a picture the Referee found wrong) is
// not kept: the next launch tries again. False when the level had already ended.
inline bool FoldWorldLevel(WorldVerdicts& v, bool dx12, uint32_t level, const char* code, const char* why, bool remember = true)
{
    if (!v.End(level, code, why)) return false;
    eventlog::Emit(WorldVerdictEvent(dx12), "level=%u verdict=fold remembered=0 kept_for_game=%d code=%s why=\"%s\"", level, remember ? 1 : 0, code, why);
    if (remember) memory::NoteWorldVerdict(dx12, level, false, code);
    return true;
}

// world/small-first. The Referee found the small picture wrong with every way of drawing it: the level ends for
// this run. Before, it rested and was tried again, which flipped the level between the two methods.
inline bool FoldWrongPicture(WorldVerdicts& v, bool dx12, uint32_t level, const WorldCheck& check)
{
    if (!check.Failed() || check.Inconclusive()) return false; // nothing to compare yet is a wait, not a break
    if (check.Unable())
        return FoldWorldLevel(v, dx12, level, "uncompared",
            "the picture drawn small could not be finished for the Referee to judge, neither beside the game's own nor on screen", false);
    char why[200];
    std::snprintf(why, sizeof why, "the Referee found the picture drawn small wrong with every way of drawing it (differs=%.3f moved=%.3f black=%.3f)",
                  check.LastFraction(), check.LastMotion(), check.LastBlack());
    return FoldWorldLevel(v, dx12, level, "picture", why, false);
}

} // namespace na::referee
