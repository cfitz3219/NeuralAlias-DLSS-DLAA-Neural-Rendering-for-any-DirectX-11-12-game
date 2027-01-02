#pragma once
// The Referee's rule for a camera search that never ends (2026-12-24).
//
// A camera found in a game's data improves the motion; nothing depends on it. Finding it is dear at first (every upload
// of constants is kept and read) and cheap once its place is known. In some games the search never becomes cheap: the
// data moves to another buffer every picture, or the learned place fails every time, so each picture pays for a search
// from the start, on every draw. Such a search is stopped, and the motion is measured on the pictures.
// One such window is not enough: a camera that was gone for a few seconds (a cutscene's own, a loading scene) makes one or
// two of a search that settles right after. kDear in a row say that it does not settle.
//
// The rule: delivered pictures are judged kWindow at a time. When fewer than half of a window were cheap AND the camera
// took more than kCostMs of a picture, measured by the program itself, the camera is not looked for again in this
// session unless the player changes the camera setting, on either API, exactly as if the setting said "never" (EffectiveCamera). A search that never settles but
// costs little stays on: the camera's motion gives the better picture. Every later window is judged again, so a game
// that reaches a heavy view after an hour of light ones is still caught. The
// next start tries again. Pictures just after a scene change are set aside, since a fresh scene has to be searched, but
// only kAsideMost a window, so that a game that changes scenes all the time is judged too. A camera the setting
// requires is never stopped.
//
// kWindow: the slowest step of a search that does settle takes 120 pictures (the per-draw votes standing down); 300
// leaves room for it twice.
// kCostMs: a fixed time and not a share of the picture, because the shares lie close together where the times do not:
// 7 ms of a 40 ms picture is 17 percent, 0.8 ms of a 6.4 ms one is 12 percent. 2.0: a DX12 search reads at most 256
// blocks, 1.2 to 1.6 ms on a fast processor, and is worth that; the searches that weigh a game down measured 2.8 to 7 ms.
// VARIANT: camera/endless-search-stops ([diagnostics] camera_endless_stop, on)
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace na::referee {

struct CameraSearchState {
    std::atomic<bool> enabled{true}, stopped{false};
    std::atomic<int> setting{-1}; // the player's choice the stop was made under
    std::atomic<uint64_t> motion_camera{0}, motion_measured{0}; // delivered pictures by whose motion they got
    void NoteMotion(bool measured) { (measured ? motion_measured : motion_camera).fetch_add(1, std::memory_order_relaxed); }
};
inline CameraSearchState g_camera_search;

class CameraSearchTrial { // one for each API, used under that API's own lock
public:
    static constexpr uint32_t kWindow = 300, kAsideAfterScene = 30, kAsideMost = 120;
    static constexpr uint32_t kDear = 3;
    static constexpr double kCostMs = 2.0;
    struct Result { uint32_t pictures = 0, cheap = 0; uint64_t camera = 0, measured = 0; double cost_ms = 0; };
    // The camera's own time so far: clock ticks, the pictures they were taken on, and ticks in a millisecond (0: not known yet).
    struct Cost { uint64_t ticks = 0, pictures = 0; double per_ms = 0; };
    enum class Verdict { Nothing, Stopped, KeptCheap }; // the last two once each; Last() has the counts

    // One delivered picture. `searching`: every upload was kept, or every block read, for it.
    Verdict Note(uint64_t scene, bool searching, const Cost& cost)
    {
        auto& state = g_camera_search;
        if (!state.enabled.load(std::memory_order_relaxed) || state.stopped.load(std::memory_order_relaxed)) return Verdict::Nothing;
        if (!begun_) Begin();
        if (scene != scene_) { scene_ = scene; aside_left_ = kAsideAfterScene; }
        if (aside_left_ && aside_ < kAsideMost) { --aside_left_; ++aside_; return Verdict::Nothing; }
        aside_left_ = 0;
        if (!now_.pictures) cost_from_ = cost;
        now_.cheap += searching ? 0 : 1;
        if (++now_.pictures < kWindow) return Verdict::Nothing;
        const uint64_t timed = cost.pictures - cost_from_.pictures;
        now_.cost_ms = timed && cost.per_ms > 0 ? double(cost.ticks - cost_from_.ticks) / cost.per_ms / double(timed) : 0;
        now_.camera = state.motion_camera.load(std::memory_order_relaxed) - camera_from_;
        now_.measured = state.motion_measured.load(std::memory_order_relaxed) - measured_from_;
        last_ = now_;
        begun_ = false;
        const uint32_t before = std::exchange(dear_, 0u);
        if (last_.cheap * 2 >= last_.pictures) return Verdict::Nothing;
        if (last_.cost_ms <= kCostMs) return std::exchange(kept_said_, true) ? Verdict::Nothing : Verdict::KeptCheap;
        dear_ = before + 1;
        if (dear_ < kDear) return Verdict::Nothing;
        return state.stopped.exchange(true, std::memory_order_relaxed) ? Verdict::Nothing : Verdict::Stopped;
    }
    const Result& Last() const { return last_; }

private:
    void Begin()
    {
        now_ = {};
        aside_ = 0;
        camera_from_ = g_camera_search.motion_camera.load(std::memory_order_relaxed);
        measured_from_ = g_camera_search.motion_measured.load(std::memory_order_relaxed);
        begun_ = true;
    }
    Result now_{}, last_{};
    Cost cost_from_{};
    bool kept_said_ = false;
    uint32_t dear_ = 0; // windows in a row that say it should be stopped
    uint64_t scene_ = ~uint64_t{0}, camera_from_ = 0, measured_from_ = 0;
    uint32_t aside_ = 0, aside_left_ = 0;
    bool begun_ = false;
};

// VARIANT: camera/look-long-enough
// When the camera an optional search looks for stays missing, the search rests and looks again now and then. A look used to
// be one picture. That is enough for a camera proven by its inverse; one without an inverse is proven by lasting several
// pictures in a row (camera_admission.hpp StartWithoutInverse), so it could never be taken back once the search had rested:
// a game that lost it for a moment had its motion measured on the pictures for the rest of the session. A look now goes on
// while such a camera is being proven. Used by the DX11 provider under its own lock; DX12 looks at every picture.
class CameraSearchRest {
public:
    static constexpr uint32_t kMisses = 8;   // delivered pictures in a row without the camera before the search rests
    // Scene pictures it rests: a camera lost for a moment is back soon, and at 20 pictures a second the longest rest is six
    // seconds of motion without it. Twice as long after each look that found nothing.
    static constexpr uint32_t kFirstRest = 8, kRest = 120;
    static constexpr uint32_t kProving = 5;  // more pictures one look may take while a camera is being proven
    struct Picture {
        bool drawn = false;     // the scene was drawn
        bool handed = false;    // ... and handed over
        bool delivered = false; // ... and delivered without waiting for a camera
        bool found = false;     // with its camera
        bool proving = false;   // no camera yet, but one is on its way to being proven
    };
    enum class Step { Nothing, Rest, Look, Back }; // Back: found again after a rest

    bool Resting() const { return resting_; }
    uint32_t Misses() const { return misses_; }
    uint32_t Left() const { return left_; }
    uint32_t Looks() const { return looks_; } // since the camera was lost
    void Reset() { *this = {}; }

    // One picture ended.
    Step Note(const Picture& p)
    {
        if (resting_) {
            if (p.drawn && left_) --left_;
            if (left_ && !(p.handed && !p.delivered)) return Step::Nothing;
            resting_ = false;
            misses_ = kMisses - 1; // one picture, unless the camera returns or is being proven
            proving_left_ = kProving;
            ++looks_;
            return Step::Look;
        }
        if (p.found) {
            misses_ = 0;
            const bool back = looks_ && !back_said_;
            back_said_ = true;
            return back ? Step::Back : Step::Nothing;
        }
        if (!p.handed || !p.delivered) return Step::Nothing;
        if (misses_ + 1 >= kMisses && p.proving && proving_left_) { --proving_left_; return Step::Nothing; }
        if (++misses_ < kMisses) return Step::Nothing;
        if (back_said_) looks_ = 0;
        back_said_ = false;
        resting_ = true;
        left_ = (std::min)(kFirstRest << (std::min)(looks_, 4u), kRest);
        return Step::Rest;
    }

private:
    uint32_t misses_ = 0, left_ = 0, proving_left_ = kProving, looks_ = 0;
    bool resting_ = false, back_said_ = false;
};

// VARIANT: camera/buffers-in-turns
// Many games write their camera into another buffer every picture and take a few buffers in turns. The place the shaders
// read it from stays the same, but the buffer learned last is never the next one, so every upload of every draw had to be
// kept for good, and a camera that was found and in use was given up for what that cost (CameraSearchTrial above).
// This remembers the buffers that stood in the camera's place. Once each picture's buffers had all been there before for
// long enough, only theirs are kept. A camera missing on such a picture means a buffer not met before: everything is kept
// again, and the next proof takes twice as long. A game that makes new buffers all the time never gets through the proof.
// DX12 has no need of it: there the learned place is a root parameter and no buffer is part of it.
class CameraBufferRing {
public:
    static constexpr size_t kKeep = 16;          // buffers in turns
    static constexpr uint32_t kForget = 64;      // pictures a buffer may stay away
    static constexpr uint32_t kProof = 24;       // pictures in a row without a new buffer
    static constexpr uint32_t kProofMost = 3840; // the longest proof; as many good pictures forgive earlier misses
    struct Picture {
        bool direct = false; // the camera came from its place and nothing else had to be looked at
        bool missed = false; // only the ring's buffers were kept, and the camera was not found in them
        uint64_t place = 0;  // slot and size of its range
        const uint64_t* buffers = nullptr; // the buffers it was read from
        size_t count = 0;
    };
    // One picture with a scene. True: the ring's buffers are enough for the next one.
    bool Note(const Picture& p)
    {
        ++picture_;
        if (p.missed) needed_ = (std::min)(needed_ * 2, kProofMost);
        if (!p.direct || p.missed) { streak_ = 0; return false; }
        bool known = p.place == place_;
        place_ = p.place;
        for (auto& e : entries_)
            if (e.buffer && picture_ - e.last > kForget) e = {};
        for (size_t i = 0; i < p.count; ++i) {
            if (!p.buffers[i]) continue;
            auto at = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.buffer == p.buffers[i]; });
            if (at == entries_.end()) {
                known = false;
                at = std::min_element(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) { return a.last < b.last; });
            }
            *at = {p.buffers[i], picture_};
        }
        streak_ = known ? streak_ + 1 : 0;
        if (streak_ >= kProofMost) needed_ = kProof;
        return Settled();
    }
    bool Settled() const { return streak_ >= needed_; }
    uint32_t Needed() const { return needed_; }
    // The scene changed: the buffers may well be the same, but that has to be seen again.
    void Restart() { streak_ = 0; }
    void Reset() { *this = {}; }
    // Calls `keep` with each buffer; returns how many there are.
    template <class F> size_t Each(F&& keep) const
    {
        size_t n = 0;
        for (const auto& e : entries_)
            if (e.buffer) { keep(e.buffer); ++n; }
        return n;
    }

private:
    struct Entry { uint64_t buffer = 0, last = 0; };
    std::array<Entry, kKeep> entries_{};
    uint64_t picture_ = 0, place_ = 0;
    uint32_t streak_ = 0, needed_ = kProof;
};

// The camera setting in force: 0 never looked for, 1 used when found, 2 required.
inline int EffectiveCamera(int setting)
{
    // Another choice in the menu is a new wish: the search may start again, and is judged again.
    const int before = g_camera_search.setting.exchange(setting, std::memory_order_relaxed);
    if (before != -1 && before != setting) g_camera_search.stopped.store(false, std::memory_order_relaxed);
    return setting == 1 && g_camera_search.stopped.load(std::memory_order_relaxed) ? 0 : setting;
}

} // namespace na::referee
