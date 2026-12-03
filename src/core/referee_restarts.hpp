// How often DLSS's history is restarted, and why (Referee part 11: restarts and cuts).
//
// A restart is right when the picture really starts over (a cut, a new size, a pause). It is also what the
// player sees when it happens all the time: for the first frames after one, DLSS shows its input almost as it
// is, and the anti-aliasing has to build up again ("like jitter viewed straight on", Hearts of Iron IV
// 2026-11-27: 104 restarts in a run). Each route counted some of its own causes in its own log line; nothing
// said, for the game on screen, how often the history starts over and which cause leads. This is that account,
// kept by the one sampler both routes report to, so it reads the same on DirectX 11 and DirectX 12.
//
// It also names the kinds of game that restart for a reason no single frame shows:
//   extent      the game changes its render size by itself (dynamic resolution): every change restarts
//   scene_cut   a camera that jumps all the time, or two views taking turns in the same pictures
//   gap         DLSS is not given every frame (the scene is found only on some frames)
//   no_pair     measured motion keeps losing its previous picture
// A "storm" is restarts that keep coming so often that the history spends much of its time building up.
// The Referee publishes it (core/referee_belief.hpp) and logs it; it changes no picture by itself.
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>

namespace na::referee {

enum class RestartWhy : uint8_t {
    Unsaid,       // the route did not say
    SceneCut,     // the camera or the pictures say a new scene
    SceneChanged, // the game draws the scene into other pictures now
    Gap,          // frames went by that DLSS was not given
    Resume,       // after a pause, a menu or a change of route
    Size,         // the pictures have a new size or format
    Extent,       // the part of the pictures the game draws into changed (dynamic resolution)
    JitterChange, // jitter was switched on, off or to another sequence
    NoPair,       // measured motion had no previous picture
    Level,        // DLAA, Quality, Balanced or Performance was changed
    Motion,       // this frame's motion could not be used
    Feature,      // DLSS's own working set was made anew (its first frame, a level, a size, DLSS | FSR 3.1)
    Count
};
constexpr unsigned kRestartCauses = unsigned(RestartWhy::Count);
constexpr const char* RestartName(RestartWhy w)
{
    constexpr const char* names[kRestartCauses] = {"unsaid", "scene_cut", "scene_changed", "gap", "resume", "size", "extent",
                                                   "jitter_change", "no_pair", "level", "motion", "new_feature"};
    return unsigned(w) < kRestartCauses ? names[unsigned(w)] : "unsaid";
}

class RestartLedger {
public:
    static constexpr uint64_t kWindowMs = 10000;
    // A restart every two seconds, kept up: at 60 frames a second the history is building up for a
    // quarter of the time or more (the ramp after a restart and DLSS's own first frames).
    static constexpr float kStormPerMinute = 30.f, kCalmPerMinute = 10.f;
    static constexpr unsigned kRaise = 2, kDrop = 3; // windows in a row

    struct Window {
        uint32_t total = 0;
        std::array<uint32_t, kRestartCauses> by{};
        float per_minute = 0;
        RestartWhy lead = RestartWhy::Unsaid;
    };

    // One restart of DLSS's history. Returns true when this call closed a window (see Tick).
    bool Note(RestartWhy why, uint64_t now_ms)
    {
        const bool closed = Tick(now_ms);
        ++open_.total;
        ++open_.by[unsigned(why) < kRestartCauses ? unsigned(why) : 0u];
        ++total_;
        return closed;
    }
    // Called now and then (restarts or not). True when a window closed: Last() and Storm() are new.
    bool Tick(uint64_t now_ms)
    {
        if (!began_) {
            began_ = now_ms ? now_ms : 1;
            last_tick_ = now_ms;
            return false;
        }
        if (now_ms >= last_tick_ && now_ms - last_tick_ > 3 * kWindowMs) {
            // A half-filled window followed by a long pause is still a pause.
            began_ = last_tick_ = now_ms;
            open_ = {};
            busy_ = calm_ = 0;
            changed_ = false;
            return false;
        }
        if (now_ms > last_tick_) last_tick_ = now_ms;
        if (now_ms < began_ + kWindowMs) return false;
        const uint64_t span = now_ms - began_;
        // A long silence (a pause, the Referee switched off) is not a window of calm frames: it is dropped
        // without moving the verdict, and the count starts again.
        const bool silence = span > 3 * kWindowMs && !open_.total;
        if (!silence) {
            last_ = open_;
            last_.per_minute = float(double(open_.total) * 60000.0 / double(span));
            uint32_t most = 0;
            for (unsigned c = 0; c < kRestartCauses; ++c)
                if (open_.by[c] > most) { most = open_.by[c]; last_.lead = RestartWhy(c); }
            const bool was = storm_;
            if (last_.per_minute >= kStormPerMinute) { calm_ = 0; if (++busy_ >= kRaise) storm_ = true; }
            else if (last_.per_minute <= kCalmPerMinute) { busy_ = 0; if (++calm_ >= kDrop) storm_ = false; }
            else busy_ = calm_ = 0; // in between: the verdict stays as it is
            if (storm_ && last_.total) storm_lead_ = last_.lead;
            changed_ = was != storm_;
            ++windows_;
        }
        open_ = {};
        began_ = now_ms;
        return !silence;
    }
    const Window& Last() const { return last_; }
    bool Storm() const { return storm_; }
    bool StormChanged() const { return changed_; } // by the window that closed last
    RestartWhy StormLead() const { return storm_ ? storm_lead_ : RestartWhy::Unsaid; }
    uint64_t Total() const { return total_; }
    uint32_t Windows() const { return windows_; }
    void Clear() { *this = RestartLedger{}; }

    // What the leading cause of a storm means, in a sentence for the log.
    static constexpr const char* Meaning(RestartWhy lead)
    {
        switch (lead) {
        case RestartWhy::Extent: return "the game changes its render size by itself (dynamic resolution) and each change restarts the history";
        case RestartWhy::SceneCut: return "the camera keeps jumping, or two views take turns in the same pictures";
        case RestartWhy::SceneChanged: return "the game keeps drawing the scene into other pictures";
        case RestartWhy::Gap: return "DLSS is not given every frame";
        case RestartWhy::NoPair: return "measured motion keeps losing its previous picture";
        case RestartWhy::Resume: return "the picture keeps being paused and resumed";
        case RestartWhy::Size: return "the pictures keep changing size";
        case RestartWhy::JitterChange: return "jitter keeps being switched";
        case RestartWhy::Level: return "the level keeps being changed";
        case RestartWhy::Motion: return "the frames' motion keeps being unusable";
        case RestartWhy::Feature: return "DLSS's own working set keeps being made anew";
        default: return "the route did not say why";
        }
    }
    int Format(char* out, size_t size) const
    {
        char causes[256] = "";
        int n = 0;
        for (unsigned c = 0; c < kRestartCauses && n < int(sizeof causes) - 32; ++c)
            if (last_.by[c]) n += std::snprintf(causes + n, sizeof causes - size_t(n), "%s%s=%u", n ? " " : "", RestartName(RestartWhy(c)), last_.by[c]);
        return std::snprintf(out, size, "restarts=%u per_minute=%.1f lead=%s storm=%d causes{%s} total=%llu%s%s", last_.total, last_.per_minute,
                             RestartName(last_.lead), storm_ ? 1 : 0, causes, static_cast<unsigned long long>(total_),
                             storm_ ? " why=" : "", storm_ ? Meaning(storm_lead_) : "");
    }

private:
    Window open_{}, last_{};
    uint64_t began_ = 0, last_tick_ = 0, total_ = 0;
    uint32_t windows_ = 0;
    unsigned busy_ = 0, calm_ = 0;
    bool storm_ = false, changed_ = false;
    RestartWhy storm_lead_ = RestartWhy::Unsaid;
};

} // namespace na::referee
