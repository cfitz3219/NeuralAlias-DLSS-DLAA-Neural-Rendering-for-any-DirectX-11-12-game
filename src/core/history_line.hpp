#pragma once
// "Start the history over": one account of it, numbered. DLSS or FSR starts its history over at one place in the program,
// and that place says so here, once, with the picture and the reason. Everybody who builds on that history (Frame
// Generation, Neural Rendering, the Referee) reads it here with a Reader of its own. A flag carried along with one set of
// inputs is lost when that set is replaced, thrown away or never shown; a number that has not been read yet is not.
//
// A restart belongs to a picture: whoever works on the picture before it does not start over yet (a game may draw the next
// picture before it shows this one). No DirectX in it; the caller's lock guards the line and the readers.
#include "core/picture_stamp.hpp"
#include "core/referee_restarts.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace na::history {

struct Reader { uint64_t read = 0; }; // the number of the last restart this part has acted on

class Line {
public:
    static constexpr std::size_t kKept = 16;

    // The history started over with this picture. `source`: whose count the picture is in (DX11, DX12). Its number.
    uint64_t Say(uint32_t source, uint64_t picture, referee::RestartWhy why)
    {
        ++last_;
        kept_[last_ % kKept] = {last_, picture, source, why};
        return last_;
    }
    // Whether the part starts over for this picture, because of any restart up to it that it has not acted on. Those count
    // as read. `why`: the latest one's reason.
    bool Due(Reader& reader, uint32_t source, uint64_t picture, referee::RestartWhy* why = nullptr) const
    {
        bool due = false;
        if (last_ - reader.read > kKept) { reader.read = last_ - kKept; due = true; } // older ones are no longer written down
        while (reader.read < last_) {
            const Start& s = kept_[(reader.read + 1) % kKept];
            // Not yet: it belongs to a picture that is still on its way. A number far beyond is an earlier count's.
            if (s.source == source && s.picture > picture && s.picture - picture <= picture::Clock::kMostAhead) break;
            reader.read = s.number;
            due = true;
            if (why) *why = s.why;
        }
        return due;
    }
    uint64_t Last() const { return last_; }

private:
    struct Start { uint64_t number = 0, picture = 0; uint32_t source = 0; referee::RestartWhy why{}; };
    std::array<Start, kKept> kept_{};
    uint64_t last_ = 0;
};

} // namespace na::history
