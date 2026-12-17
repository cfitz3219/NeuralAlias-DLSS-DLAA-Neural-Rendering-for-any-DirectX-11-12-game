#pragma once
// The world drawn small, decided once per level and kept (both APIs: native11/provider.cpp, scale/auto_scene.cpp).
//
// VARIANT: world/all-or-nothing
// A frame is either the world drawn small from its first world draw to its last, or not drawn small at all.
// Before, a few full-size draws between the small ones were tolerated (six breaks, eight returns to the
// full-size pictures a frame): what they drew was carried into the small pictures by a nearest-pixel shrink,
// and a frame whose full-size picture was the newer one at the end was shrunk whole into DLSS's input. Those
// frames were half one picture and half the other, and DLSS showed it as sway. Now a frame counts as clean
// only when nothing of the world was drawn at full size once its world run had started (WorldFrameMix below).
// While the route is live at a level, the first frame that mixes ends the route at that level for the rest
// of the run: the level stays on the shaders method (the Fold) and the reason is logged and remembered. A
// frame held at full size as a whole (the small pictures not ready, the reader not proven) is not a mix: it
// shows the Fold for that frame and nothing is shrunk.
//
// VARIANT: world/small-first
// The world drawn small is the preference at every level, whatever holds the game's frame rate back (its
// processor, the graphics card, a frame cap). It ends at a level only when it breaks: a frame that mixed (above),
// or a picture the Referee found wrong with every way of drawing it. The level then stays on the Fold for the
// rest of the run and is not tried again. Waiting is not breaking: pictures still being made, a reader not proven
// yet, or a view moving too fast to compare show the Fold meanwhile and leave the level open.
//
// Pure logic, no graphics calls.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace na::referee {

// What one frame of the world did that the all-or-nothing rule looks at. Filled by the caller from its own
// count of the frame's world draws.
struct WorldFrameMix {
    uint32_t mixing_holds = 0; // world draws held at full size for a mixing reason after the world run had started
    uint32_t breaks = 0;       // times a held draw followed a draw that went (or would go) small
    // Times the full-size pictures were brought up to date in the middle of the frame (a draw reading depth for soft
    // particles, deferred lighting reading its own depth, a copy for refraction). Logged only: a restore by itself
    // leaves the small pictures whole, and the draws after it still go small. It only spoils the picture when
    // full-size drawing follows it, and that is counted as a held draw or a late seed.
    uint32_t restores = 0;
    uint32_t late_seeds = 0;   // times full-size content was shrunk into the small pictures after the first small draw
    bool delivery_seed = false; // at hand-over the full-size picture was newer: it was shrunk whole into DLSS's input
    const char* hold_name = nullptr; // the mixing reason seen most, for the log
    uint32_t world_draws = 0;  // all world draws of the frame
    // Mixed when more than a few world draws, and more than 1 in 20, had to stay full size. The sway seen in a game
    // came from most of the world drawn full size and shrunk (WWII: 4,600 of 5,000). A handful of full-size draws,
    // late writes after the world (a mid-frame restore and a shrink at hand-over give back exactly the small
    // pixels; only what was drawn full size in between changes) or breaks between runs are logged, not mixing.
    static constexpr uint32_t kFewDraws = 8, kShareDivisor = 20;
    bool Mixed() const { return mixing_holds > kFewDraws && mixing_holds > world_draws / kShareDivisor; }
    // One line, plain words: why this frame was not all small.
    void Describe(char* out, size_t size) const
    {
        if (!size) return;
        if (mixing_holds)
            std::snprintf(out, size, "%u world draw(s) had to stay full size (%s) between the small ones", unsigned(mixing_holds), hold_name ? hold_name : "?");
        else if (late_seeds)
            std::snprintf(out, size, "full-size drawing was shrunk into the small pictures %u time(s) after the first small draw", unsigned(late_seeds));
        else if (delivery_seed)
            std::snprintf(out, size, "the full-size picture was newer than the small one at hand-over and was shrunk whole into DLSS's input");
        else if (breaks)
            std::snprintf(out, size, "the world's draws broke off %u time(s) for full-size draws", unsigned(breaks));
        else std::snprintf(out, size, "nothing mixed");
    }
};

// What this run has decided about drawing the world small, per level. Open: drawn small as soon as it can be.
// Fold: it broke, the level stays on the shaders method for the rest of the run.
enum class WorldVerdict : uint8_t { Open, Fold };

class WorldVerdicts {
public:
    static constexpr uint32_t kLevels = 8;
    struct Level {
        WorldVerdict verdict = WorldVerdict::Open;
        bool asked_memory = false; // the remembered verdict was looked up (once per run)
        bool remembered = false;   // the verdict came from an earlier launch
        bool went_live = false;    // the world was drawn small at this level in this run (after the Referee settled)
        char code[16] = "";        // short reason for the log and the memory: mixed, picture
        char why[256] = "";
    };
    Level& At(uint32_t level) { return levels_[level < kLevels ? level : 0]; }
    const Level& At(uint32_t level) const { return levels_[level < kLevels ? level : 0]; }
    WorldVerdict Of(uint32_t level) const { return At(level).verdict; }
    bool forced = false; // TEMPORARY (world_method 1): drawn small by hand, verdicts are neither used nor given
    bool Folded(uint32_t level) const { return !forced && Of(level) == WorldVerdict::Fold; }
    // The level broke. False when it had already ended (a level ends once per run).
    bool End(uint32_t level, const char* code, const char* why, bool remembered = false)
    {
        auto& l = At(level);
        if (forced || !level || level >= kLevels || l.verdict == WorldVerdict::Fold) return false;
        l.verdict = WorldVerdict::Fold;
        l.remembered = remembered;
        std::snprintf(l.code, sizeof l.code, "%s", code ? code : "");
        std::snprintf(l.why, sizeof l.why, "%s", why ? why : "");
        return true;
    }

private:
    std::array<Level, kLevels> levels_{};
};

} // namespace na::referee
