#pragma once
// The smaller window's side of the shared search for the interface's copy point (core/live_frame_gen.hpp SplitSearch),
// the same for both APIs. The pass that upscales at Present holds the drawn picture and the same picture without its
// interface, so it is the one place that measures them, on every frame and whether or not Frame Generation or Neural
// Rendering is on, and the search decides: the interface is kept out of DLSS only once its copy point is settled.
// Until then, and when no point fits, the interface goes through DLSS with the rest of the picture.
#include <cstdint>

#include "core/live_frame_gen.hpp"
#include "core/referee_belief.hpp"
#include "host_dx12/fg/hud_paste.hpp"
#include "host_dx12/overlay/presenter.hpp"

namespace na::fg {

class SmallHud {
public:
    struct Sample { bool valid = false; uint32_t hits = 0, strong = 0; };
    enum class Use : uint8_t { KeepOut, Searching, Dropped, MostOfTheScreen };

    // The sample in flight, once its frame has completed. Counts only when it was taken in this encoding, at the copy
    // point in force now. Of which texture does not matter: a game that records pictures ahead has a picture without the
    // interface for each, and they take turns. Under the pass's own lock.
    Sample Collect(const HudPaste& paste, uint64_t completed, uint32_t encoding)
    {
        Sample s;
        if (!fence_ || completed == UINT64_MAX || completed < fence_) return s;
        fence_ = 0;
        s.valid = encoding == encoding_ && epoch_ == present::HudEpoch() && paste.ReadCoverage(s.hits, &s.strong);
        return s;
    }
    // Asks the shared search what to do with this frame's picture. Never under a lock the HUD-free route takes.
    Use Decide(const Sample& s)
    {
        const uint32_t decision = s.valid ? present::JudgeHudCover(s.hits, HudPaste::kCoverageSamples, 1) : present::JudgeHudCover(0, 0, 0);
        if (decision == fglive::kCoverDropped) { over_ = 0; return Use::Dropped; }
        const bool leak = decision == fglive::kCoverLeak; // settled, with an effect over the screen just now
        if (decision != fglive::kCoverShow && !leak) { over_ = 0; return Use::Searching; }
        // Settled, or a variant without a copy point to move. More than half of the screen, and more than what stands
        // still on it explains, is a map or a pause screen: that looks better through DLSS than enlarged. Measured on
        // every frame, so it ends as soon as the screen does. Only what is changed much counts: of a tint or a flash
        // the paste lays on just the change, so the interface stays sharp and in its place while that lasts.
        if (s.valid) {
            const bool most = float(s.strong) > fglive::CoverLimit(.5f, referee::belief::InterfaceShare()) * float(HudPaste::kCoverageSamples);
            if (most == most_) over_ = 0;
            else if (++over_ >= kInARow || (leak && most)) { most_ = most; over_ = 0; }
        }
        return most_ ? Use::MostOfTheScreen : Use::KeepOut;
    }
    bool WantsSample() const { return !fence_; }
    // A measurement was recorded; `fence` is its submission's value.
    void Submitted(uint64_t fence, uint32_t encoding, uint64_t epoch)
    {
        fence_ = fence; encoding_ = encoding; epoch_ = epoch;
    }
    static const char* Why(Use use)
    {
        switch (use) {
        case Use::Searching: return "finding where the game's interface starts";
        case Use::Dropped: return "no point separates the interface from the scene; looked for again later";
        case Use::MostOfTheScreen: return "what was separated as interface covers most of the screen (a map or a pause screen)";
        default: return "";
        }
    }

private:
    static constexpr uint32_t kInARow = 3;
    uint64_t fence_ = 0, epoch_ = 0;
    uint32_t encoding_ = 0, over_ = 0;
    bool most_ = false;
};

} // namespace na::fg