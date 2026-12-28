// VARIANT: point/native11-ordinary-returns
// The scene is handed to DLSS before the game's first read of its finished picture (the ordinary point): everything the
// game makes from that picture afterwards, a glow above all, is then made from DLSS's calm picture. When that point was
// not delivered for some frames, the screen check proves another reader of the picture and hands over there instead. That
// reader is often the last one, after the glow was made from the rough picture: the rough glow is added back over DLSS's
// picture, and small bright things flash (measured on 2026-12-27: twice the flicker on screen).
// So a proven reader holds the hand-over only while the ordinary point is really gone. While it holds, the ordinary point
// is still watched; when it has come by after the whole scene for a run of frames, the hand-over goes back to it, on
// trial: if it then does not deliver, the reader takes over again at once (its proof still stands, no frames are lost to
// proving it anew) and the next way back asks for a longer run, so the two never take turns. A way back that held for at
// least as long as it had been waited for was right: what ends it later is a new event, and the wait starts short again.
// The same holds after the order of the scene's draws had changed from frame to frame (screen_check.hpp, adaptive): once it
// is steady again, the hand-over goes back too, after a longer run, because that game has shown that its order can change.
// Portable C++17 (Linux-tested); called under the provider's frame lock.
#pragma once

#include <algorithm>
#include <cstdint>

namespace na::native11 {

class OrdinaryReturn {
public:
    static constexpr uint32_t kRun = 16;         // frames the ordinary point must come by before it takes over
    static constexpr uint32_t kSteadyRun = 120;  // the same after the draw order had changed
    static constexpr uint32_t kLongestRun = 4096;
    static constexpr uint32_t kTrial = 64;       // frames it must then deliver before the reader is forgotten
    static constexpr uint32_t kMisses = 2;       // undelivered frames of the trial that end it

    enum class Step { Stay, ToOrdinary, BackToReader };

    // The ordinary point came by with `scene_draws` drawn, while a proven reader holds the hand-over.
    // `draws`: all of the frame's draws so far.
    void Reached(uint32_t scene_draws, uint64_t draws) { reached_ = scene_draws; at_draw_ = draws; }
    // The proven reader hands over; its own draw is the last of `draws`. With no other draw since the ordinary point, both
    // are the same place and there is nothing to go back to.
    void ReaderHandsOver(uint64_t draws) { if (draws <= at_draw_ + 1) reached_ = 0; }

    // The frame ended. `holding`: proven readers may hold the hand-over. With a changing draw order they let go of it for
    // a frame now and then; the ordinary point then delivers by itself, which proves it as well as coming by.
    // `delivered`: the ordinary point handed the whole scene over on this frame. `at_least`: the shortest run asked for.
    Step EndFrame(uint32_t scene_draws, bool holding, bool delivered, uint32_t at_least = kRun)
    {
        const uint32_t reached = reached_;
        reached_ = 0;
        if (!scene_draws) return Step::Stay; // no scene (a menu, loading): says nothing about the point
        if (holding) {
            trial_ = 0;
            // More of the scene was drawn after it: the point would have been too early on this frame.
            if (reached != scene_draws && !delivered) { run_ = 0; return Step::Stay; }
            if (++run_ < (std::max)(need_, at_least)) return Step::Stay;
            asked_ = run_;
            run_ = misses_ = 0;
            trial_ = kTrial;
            returned_ = true;
            held_ = 0;
            return Step::ToOrdinary;
        }
        run_ = 0;
        if (delivered && held_ < kLongestRun) ++held_;
        if (!trial_) return Step::Stay;
        if (delivered) {
            misses_ = 0;
            --trial_;
            return Step::Stay;
        }
        if (++misses_ < kMisses) return Step::Stay;
        Failed();
        return Step::BackToReader;
    }

    // The ordinary point was wrong after all (the draw order changed again): the next way back takes twice as long,
    // unless this one had held for as long as it was waited for.
    void Failed()
    {
        if (returned_) need_ = held_ >= (std::max)(asked_, kTrial) ? kRun : (std::min)(asked_ * 2, kLongestRun);
        returned_ = false;
        reached_ = run_ = trial_ = misses_ = 0;
    }
    // The scene went on after the place this frame had been handed over at: the order is not steady.
    void Unsteady() { reached_ = run_ = 0; }

    bool OnTrial() const { return trial_ != 0; }
    uint32_t Needed() const { return need_; }
    void Reset() { *this = {}; }

private:
    uint64_t at_draw_ = 0;
    uint32_t reached_ = 0, run_ = 0, need_ = kRun, asked_ = kRun, trial_ = 0, misses_ = 0;
    uint32_t held_ = 0; // frames delivered since the hand-over went back
    bool returned_ = false;
};

// Whether the frame is searched for a reader that brings the scene to another size. Only the world drawn small needs that
// reader (it hands DLSS a small picture where the game would scale it), and the search moves the hand-over to it. A level
// alone is no reason: with the world drawn small switched off, every level hands over where DLAA does.
constexpr bool WantsScaledReader(bool on, uint32_t level, bool world_small_offered)
{
    return on && level != 0 && world_small_offered;
}

} // namespace na::native11
