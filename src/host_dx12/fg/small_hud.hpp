#pragma once
// The smaller window's side of the shared search for the interface's copy point (core/live_frame_gen.hpp SplitSearch),
// the same for both APIs. The pass that upscales at Present holds the drawn picture and the same picture without its
// interface, so it is the one place that measures them, on every frame and whether or not Frame Generation or Neural
// Rendering is on, and the search decides: the interface is kept out of DLSS only once its copy point is settled.
// Until then, and when no point fits, the interface goes through DLSS with the rest of the picture.
#include <cstdint>

#include "core/live_frame_gen.hpp"
#include "core/referee_belief.hpp"
#include "core/see_through.hpp"
#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/overlay/presenter.hpp"

namespace na::fg {

class SmallHud {
public:
    struct Sample { bool valid = false; uint32_t hits = 0, strong = 0, there = 0, lost = 0; };
    enum class Use : uint8_t { KeepOut, Searching, Dropped, MostOfTheScreen, WorldRemade };

    // The sample in flight, once its frame has completed. Counts only when it was taken of this source, in this
    // encoding, at the copy point in force now. Under the pass's own lock.
    Sample Collect(const HudPaste& paste, uint64_t completed, const void* source, uint32_t encoding)
    {
        Sample s;
        if (!fence_ || completed == UINT64_MAX || completed < fence_) return s;
        fence_ = 0;
        s.valid = source == source_ && encoding == encoding_ && epoch_ == present::HudEpoch() && paste.ReadCoverage(s.hits, &s.strong, &s.there, &s.lost);
        return s;
    }
    // Asks the shared search what to do with this frame's picture. Never under a lock the HUD-free route takes.
    Use Decide(const Sample& s)
    {
        const float limit = fglive::CoverLimit(.5f, referee::belief::InterfaceShare());
        // A layer that drew the world anew (a pause menu's blur) is part of the picture, not of the interface: it goes
        // through DLSS from the first measurement on, however little it changed the colours, and the judge looks at once
        // for a copy point after it, so that the menu over it is kept out of DLSS again and stays sharp.
        const bool remade = s.valid && see_through::RemakesTheWorld(s.hits, s.there, s.lost, HudPaste::kCoverageSamples, limit);
        if (remade) present::NoteHudWorldRemade();
        const uint32_t decision = s.valid ? present::JudgeHudCover(s.hits, HudPaste::kCoverageSamples, 1) : present::JudgeHudCover(0, 0, 0);
        if (decision == fglive::kCoverDropped) { over_ = 0; return Use::Dropped; }
        const bool leak = decision == fglive::kCoverLeak; // settled, with an effect over the screen just now
        // While a point after the blur is looked for, every picture keeps its interface out of DLSS, at the point being tried:
        // the menu's text stays as the game drew it. Through DLSS it was ragged until the search was over (0.7 to 1.6 s at
        // the first pause, test game 2026-12-29). The effects that need the right point wait, as in any search.
        if (remade) blur_search_ = true;
        if (decision != fglive::kCoverShow && !leak) {
            over_ = 0;
            if (!blur_search_) return Use::Searching;
            present::UpscaleHudSearching();
            return Use::KeepOut;
        }
        blur_search_ = false;
        // Settled, or a variant without a copy point to move. More than half of the screen, and more than what stands
        // still on it explains, is a map or a pause screen: that looks better through DLSS than enlarged. Measured on
        // every frame, so it ends as soon as the screen does. Only what is changed much counts: of a tint or a flash
        // the paste lays on just the change, so the interface stays sharp and in its place while that lasts.
        if (s.valid) {
            const bool most = remade || float(s.strong) > limit * float(HudPaste::kCoverageSamples);
            if (most) remade_ = remade;
            if (most == most_) over_ = 0;
            else if (++over_ >= kInARow || (leak && most) || remade) { most_ = most; over_ = 0; }
        }
        return !most_ ? Use::KeepOut : remade_ ? Use::WorldRemade : Use::MostOfTheScreen;
    }
    bool WantsSample() const { return !fence_; }
    // A measurement was recorded; `fence` is its submission's value.
    void Submitted(uint64_t fence, const void* source, uint32_t encoding, uint64_t epoch)
    {
        fence_ = fence; source_ = source; encoding_ = encoding; epoch_ = epoch;
    }
    static const char* Why(Use use)
    {
        switch (use) {
        case Use::Searching: return "finding where the game's interface starts";
        case Use::Dropped: return "no point separates the interface from the scene; looked for again later";
        case Use::MostOfTheScreen: return "what was separated as interface covers most of the screen (a map or a pause screen)";
        case Use::WorldRemade: return "a layer over the screen drew the world anew (a blur behind a menu): it belongs to the picture, not to the interface";
        default: return "";
        }
    }

private:
    static constexpr uint32_t kInARow = 3;
    uint64_t fence_ = 0, epoch_ = 0;
    const void* source_ = nullptr;
    uint32_t encoding_ = 0, over_ = 0;
    bool most_ = false, remade_ = false, blur_search_ = false;
};

} // namespace na::fg