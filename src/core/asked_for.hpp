#pragma once
// What the player and the Referee asked for, against what happens to be running. Plain rules for DX11 and DX12
// (asked_for_test.cpp).
#include <atomic>
#include <cstdint>

namespace na::asked {

// The on/off switch, and the saved settings that come on a few seconds after the start: a click made before that counts.
class PowerSwitch {
public:
    void ByPlayer() { clicked_.store(true, std::memory_order_release); }
    bool SavedSettingsMaySetIt() const { return !clicked_.load(std::memory_order_acquire); }
private:
    std::atomic<bool> clicked_{false};
};

// Can a part be chosen in the menu? What is on can always be switched off, and a part that stopped after a failure can be
// chosen again: that tries it once more.
constexpr bool CanChoose(bool offered, bool on, bool files_here, bool stopped_after_failure)
{
    (void)stopped_after_failure; // says something in the menu, forbids nothing
    return offered && (on || files_here);
}

// The level the smaller window's pictures are made at (1 Quality, 2 Performance), 0: inside the frame. On the way back to DLAA
// the level asked for is 0 already while the last smaller pictures are shown: they keep the level they had.
class ShownLevel {
public:
    uint32_t Of(int level_asked, bool shows_small)
    {
        if (level_asked) last_ = level_asked == 2 ? 2u : 1u;
        return shows_small ? last_ : 0u;
    }
private:
    uint32_t last_ = 1;
};

// The picture a cost belongs to: 1 DLAA, then one for each level, whichever way the level is made. With the smaller window the
// Fold is off, so the Fold's setting alone would say DLAA at every level.
constexpr uint32_t CostOf(uint32_t small_window_level, uint32_t fold_level) { return 1u + (small_window_level ? small_window_level : fold_level); }

// The Referee's repair trials run in ordinary play. `smear_test`: the diagnosis running, -1: none (0 is the first of them).
constexpr bool RepairsMayRun(bool referee_on, int smear_test) { return referee_on && smear_test < 0; }

// Several cameras are compared whenever the Referee is on, at DLAA too.
constexpr bool ComparesCameras(bool referee_on, uint32_t /*level*/) { return referee_on; }

// A small draw without the scene's depth bound, into the scene's picture or onto one side picture: fog, haze and their
// copy-back are commonly made so. The Referee is asked about it, although no depth test marks it as a draw of the scene.
struct SmallDraw {
    bool scene_shifted = false;    // the scene is drawn on our sample this picture
    bool state_known = false;      // the depth state of its pipeline is known
    bool scene_depth_bound = false;
    bool has_target = false, one_target = false, into_scene_picture = false;
    uint64_t vertices = 0;         // 0: not known
};
constexpr bool AsksUnbound(const SmallDraw& d)
{
    return d.scene_shifted && !d.state_known && !d.scene_depth_bound && d.has_target && (d.one_target || d.into_scene_picture);
}
constexpr bool TwoTriangles(uint64_t vertices, uint64_t most) { return vertices && vertices <= most; }

// The size the search for the game's TAA works with: the scene's own (above 100 %, or a smaller one the game stretches), and
// the screen's only where the scene is not known.
struct Size { uint32_t w = 0, h = 0; };
constexpr Size SearchSize(Size scene, Size screen) { return scene.w && scene.h ? scene : screen; }

// This picture's sample was chosen with the last picture's way beside the game's TAA. When the way has changed since, it would
// add to the game's own shift instead of filling its pattern: it is left out this once. Words: way in the low 8 bits, then
// two bits of how much of the sample is ours; `none`: the way that leaves the game's TAA alone.
constexpr bool SampleIsLeftOut(uint32_t word_before, uint32_t word_now, uint32_t none, bool sample_chosen)
{
    return sample_chosen && ((word_before ^ word_now) & 0x3ffu) && (word_now & 0xffu) != none;
}

} // namespace na::asked
