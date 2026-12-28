// VARIANT: point/native11-ordinary-returns
// The scene is handed to DLSS before the game's first read of its finished picture (the ordinary point): everything the
// game makes from that picture afterwards, a glow above all, is then made from DLSS's calm picture. When that point was
// not delivered for some frames, the screen check proves another reader of the picture and hands over there instead. That
// reader is often the last one, after the glow was made from the rough picture: the rough glow is added back over DLSS's
// picture, and small bright things flash (measured on 2026-12-27: twice the flicker on screen).
// So a proven reader holds the hand-over only while the ordinary point is really gone. While it holds, the ordinary point
// is still watched; when it has come by after the whole scene for a run of frames, the hand-over goes back to it, on
// trial: if it then does not deliver, the reader takes over again at once (its proof still stands, no frames are lost to
// proving it anew) and the next way back asks for a longer run, so the two never take turns.
// Portable C++17 (Linux-tested); called under the provider's frame lock.
#pragma once

#include <algorithm>
#include <cstdint>

namespace na::native11 {

class OrdinaryReturn {
public:
    static constexpr uint32_t kRun = 16;         // frames the ordinary point must come by before it takes over
    static constexpr uint32_t kLongestRun = 4096;
    static constexpr uint32_t kTrial = 64;       // frames it must then deliver before the reader is forgotten
    static constexpr uint32_t kMisses = 2;       // undelivered frames of the trial that end it

    enum class Step { Stay, ToOrdinary, BackToReader };

    // The ordinary point came by with `scene_draws` drawn, while a proven reader holds the hand-over.
    void Reached(uint32_t scene_draws) { reached_ = scene_draws; }

    // The frame ended. `holding`: a proven reader holds the hand-over. `delivered`: the ordinary point handed the whole
    // scene over on this frame.
    Step EndFrame(uint32_t scene_draws, bool holding, bool delivered)
    {
        const uint32_t reached = reached_;
        reached_ = 0;
        if (!scene_draws) return Step::Stay; // no scene (a menu, loading): says nothing about the point
        if (holding) {
            trial_ = 0;
            // More of the scene was drawn after it: the point would have been too early on this frame.
            if (reached != scene_draws) { run_ = 0; return Step::Stay; }
            if (++run_ < need_) return Step::Stay;
            run_ = misses_ = 0;
            trial_ = kTrial;
            return Step::ToOrdinary;
        }
        run_ = 0;
        if (!trial_) return Step::Stay;
        if (delivered) {
            misses_ = 0;
            --trial_;
            return Step::Stay;
        }
        if (++misses_ < kMisses) return Step::Stay;
        trial_ = misses_ = 0;
        need_ = (std::min)(need_ * 2, kLongestRun);
        return Step::BackToReader;
    }

    bool OnTrial() const { return trial_ != 0; }
    uint32_t Needed() const { return need_; }
    void Reset() { *this = {}; }

private:
    uint32_t reached_ = 0, run_ = 0, need_ = kRun, trial_ = 0, misses_ = 0;
};

// Whether the frame is searched for a reader that brings the scene to another size. Only the world drawn small needs that
// reader (it hands DLSS a small picture where the game would scale it), and the search moves the hand-over to it. A level
// alone is no reason: with the world drawn small switched off, every level hands over where DLAA does.
constexpr bool WantsScaledReader(bool on, uint32_t level, bool world_small_offered)
{
    return on && level != 0 && world_small_offered;
}

} // namespace na::native11
