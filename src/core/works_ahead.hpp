#pragma once
// How often a game works a picture ahead: it hands over work of the NEXT picture before it shows the current one. Every part
// that takes "the newest" of something could then mix two pictures. Counted and logged only; nothing is decided by it.
//   recorded early  DirectX 12: a list that reads the finished scene was recorded in one picture and submitted in a later one
//   handed early    the scene was started again (its depth cleared and drawn into) after this picture's DLSS, before Present
// No DirectX in it. The caller's lock guards it.
#include <cstdint>

namespace na {

struct WorksAhead {
    static constexpr uint32_t kWindow = 600; // pictures in one report

    struct Report { uint32_t pictures = 0, recorded_early = 0, handed_early = 0, without_dlss = 0; };

    // Once per picture shown while DLAA runs. True: `Last()` holds a report worth a line: the first window, and later ones
    // only when the answer (never / sometimes / mostly) changed.
    bool Note(bool recorded_early, bool handed_early, bool with_dlss)
    {
        ++now_.pictures;
        now_.recorded_early += recorded_early;
        now_.handed_early += handed_early;
        now_.without_dlss += !with_dlss;
        if (now_.pictures < kWindow) return false;
        last_ = now_;
        now_ = {};
        const int answer = Answer(last_.recorded_early) * 3 + Answer(last_.handed_early);
        const bool say = answer != said_;
        said_ = answer;
        return say;
    }
    const Report& Last() const { return last_; }
    static const char* Word(uint32_t count) { return Answer(count) == 0 ? "never" : Answer(count) == 1 ? "sometimes" : "mostly"; }

private:
    static int Answer(uint32_t count) { return !count ? 0 : count * 2 < kWindow ? 1 : 2; }
    Report now_, last_;
    int said_ = -1;
};

} // namespace na
