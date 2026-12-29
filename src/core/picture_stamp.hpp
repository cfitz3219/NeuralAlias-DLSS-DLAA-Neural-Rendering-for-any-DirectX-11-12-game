#pragma once
// The name tag of a picture: every part that makes or keeps something for a picture (depth, motion, the picture without the
// interface, a receipt, a measurement) writes the tag on it, and whoever uses it asks for the tag it needs. "The newest one"
// is not a name: some games start the next picture before they show the current one, and then the newest is the wrong one.
//
//   Clock   says which picture the game is DRAWING and which one a Present SHOWS. In an ordinary game both are the same and
//           the number moves on at Present. In a game that works ahead the next picture begins earlier: when the scene starts
//           again although the current picture was already handed to DLSS or FSR.
//   Shelf   keeps a few things by their tag until their picture is shown.
//
// Rule 2 in docs/architecture.md. No DirectX in it; the caller's lock guards both.
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace na::picture {

class Clock {
public:
    static constexpr uint64_t kMostAhead = 2;     // a game keeps at most this many pictures begun and not shown
    static constexpr uint32_t kRestarts = 8;      // that many restarts the lead has no room for: late layers, not pictures
    static constexpr uint32_t kForgive = 600;     // ordinary pictures in a row after which they are forgotten

    uint64_t Drawing() const { return drawing_; }
    uint64_t Shown() const { return shown_; }              // the last picture a Present showed (0: none yet)
    uint64_t Ahead() const { return drawing_ - shown_ - 1; } // pictures begun beyond the next one to be shown
    bool Trusts() const { return restarts_ < kRestarts; }  // false: the number moves on at Present only

    // The scene of the picture being drawn was handed to DLSS or FSR.
    void HandedOver() { handed_ = true; }

    // The scene starts from the beginning (its depth is cleared). True: that is a new picture, begun before the current one
    // was shown. A game that clears its depth again for a late layer (a weapon, a mirror) starts nothing new: such a "picture"
    // is never handed over, so the real next scene keeps its number, and the lead never grows. One whose late layer IS handed
    // over each time gains a number per picture, runs out of room, and is counted by its Presents from then on.
    bool SceneStarts()
    {
        if (!handed_) return false;
        if (!Trusts()) return false;
        if (Ahead() >= kMostAhead) {
            ++restarts_;
            ordinary_ = 0;
            return false;
        }
        ++drawing_;
        handed_ = false;
        return true;
    }

    // Present. The number of the picture it shows: the oldest one begun and not shown yet.
    uint64_t Present()
    {
        const bool led = Ahead() != 0;
        if (led && !Trusts()) shown_ = drawing_; // the lead was a mistake: this Present shows what was drawn last
        else ++shown_;
        if (drawing_ <= shown_) { drawing_ = shown_ + 1; handed_ = false; }
        if (led) ordinary_ = 0;
        else if (restarts_ && ++ordinary_ >= kForgive) restarts_ = ordinary_ = 0;
        return shown_;
    }

    // The count goes on from here (another device, a new session): nothing begun is kept.
    void Restart(uint64_t drawing)
    {
        *this = Clock{};
        drawing_ = drawing ? drawing : 1;
        shown_ = drawing_ - 1;
    }

private:
    uint64_t drawing_ = 1, shown_ = 0;
    bool handed_ = false;
    uint32_t restarts_ = 0, ordinary_ = 0;
};

// Whether this game's next picture may take its number before the current one is shown. Off until the game has shown for
// certain, several times in a short while, that it records its pictures ahead: an ordinary game keeps counting by its
// Presents and never meets any of this. Off again, for a longer while each time, when the numbers it gave turn out wrong.
class EarlyStart {
public:
    static constexpr uint32_t kProofs = 8, kMistakes = 8; // within one window
    static constexpr uint32_t kWindow = 600;              // pictures
    static constexpr uint32_t kRest = 3600;               // pictures without it after it was wrong, doubled up to 16 times that

    void Proof() { ++proofs_; }     // work recorded during one picture was given to the graphics card in a later one
    void Mistake() { ++mistakes_; } // the "next" picture went to the graphics card before the current one was shown
    bool Open() const { return open_; }

    // Every picture shown. True: the answer changed.
    bool Shown()
    {
        const bool was = open_;
        if (rest_) {
            if (!--rest_) proofs_ = 0;
        } else if (!open_ && proofs_ >= kProofs) {
            open_ = true;
            pictures_ = mistakes_ = 0;
        } else if (open_ && mistakes_ >= kMistakes) {
            open_ = false;
            rest_ = kRest << (closed_ < 4 ? closed_ : 4);
            ++closed_;
        }
        if (++pictures_ >= kWindow) pictures_ = proofs_ = mistakes_ = 0;
        return was != open_;
    }

private:
    bool open_ = false;
    uint32_t proofs_ = 0, mistakes_ = 0, pictures_ = 0, rest_ = 0, closed_ = 0;
};

// Things kept by the picture they belong to. Put() gives back what had to make room (the same picture's older one, or the
// oldest), so that its owner can let it go.
template <class T, std::size_t Places> class Shelf {
public:
    bool Put(uint64_t picture, T value, T* out = nullptr)
    {
        static_assert(Places > 0);
        std::size_t to = 0; // its own place, else a free one, else the oldest
        for (std::size_t i = 0; i < Places; ++i) {
            if (at_[i].used && at_[i].picture == picture) { to = i; break; }
            if (at_[to].used && (!at_[i].used || at_[i].picture < at_[to].picture)) to = i;
        }
        Place& place = at_[to];
        const bool pushed = place.used;
        if (pushed && out) *out = std::move(place.value);
        place = Place{true, picture, std::move(value)};
        return pushed;
    }
    T* Find(uint64_t picture)
    {
        for (auto& p : at_) if (p.used && p.picture == picture) return &p.value;
        return nullptr;
    }
    bool Take(uint64_t picture, T& value)
    {
        for (auto& p : at_) if (p.used && p.picture == picture) { value = std::move(p.value); p = Place{}; return true; }
        return false;
    }
    // Everything up to and including this picture: shown, or passed over.
    uint32_t Drop(uint64_t up_to)
    {
        uint32_t n = 0;
        for (auto& p : at_) if (p.used && p.picture <= up_to) { p = Place{}; ++n; }
        return n;
    }
    template <class F> bool Any(F&& f) const
    {
        for (const auto& p : at_) if (p.used && f(p.value)) return true;
        return false;
    }
    uint32_t Size() const { uint32_t n = 0; for (const auto& p : at_) n += p.used; return n; }
    void Clear() { at_ = {}; }

private:
    struct Place { bool used = false; uint64_t picture = 0; T value{}; };
    std::array<Place, Places> at_{};
};

} // namespace na::picture
