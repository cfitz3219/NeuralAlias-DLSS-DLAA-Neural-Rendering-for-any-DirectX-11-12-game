#pragma once
// Which inputs belong to the picture being shown, and when a history of pictures goes on. Used by Frame Generation, by the
// smaller window and by the draw replay, on DX11 and DX12. Plain rules: no graphics card needed (picture_handover_test.cpp).
#include "core/referee_restarts.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace na::handover {

// The history holds the picture before this one, or it starts again: a picture may have been skipped at a level switch, or
// shown without Frame Generation being asked.
constexpr uint64_t kNoPicture = UINT64_MAX;
constexpr bool GoesOn(uint64_t newest_in_history, uint64_t picture)
{
    return newest_in_history == kNoPicture || (picture >= newest_in_history && picture <= newest_in_history + 1);
}

// A new history knows one picture, and nothing lies between it and the one before: such a picture is shown as the game drew it.
constexpr bool ShowsGenerated(bool history_starts, bool inputs_start, bool camera_valid, bool camera_starts)
{
    return !history_starts && !inputs_start && !(camera_valid && camera_starts);
}

// VARIANT: fg/camera-jump-shows-the-games-picture. The camera is known before the picture is made, the pictures' own verdict on
// a cut only a picture or two later, and it misses cuts between scenes that look alike. So the first jump after a quiet time
// starts Frame Generation's history over: at worst one generated picture is left out. A camera that jumps again and again
// (a map being panned, a wrong camera) says nothing about cuts and is not listened to until it has been quiet. The very next
// picture is the exception: there and back again is two cuts, and the way back would otherwise be generated across.
class CameraJumps {
public:
    static constexpr uint64_t kQuietMs = 500;
    bool Counts(uint64_t now_ms, uint64_t picture)
    {
        const bool quiet = !known_ || now_ms - last_ >= kQuietMs;
        const bool back = known_ && picture == counted_ + 1;
        known_ = true;
        last_ = now_ms;
        if (quiet) counted_ = picture;
        return quiet || back;
    }

private:
    bool known_ = false;
    uint64_t last_ = 0, counted_ = 0;
};

// Whether a jump of the found camera (camera::CameraFrame::jumped) may speak for the picture: not that of a camera the Referee
// has dropped because the pictures contradict it, nor one it is withholding. A camera under a check only because it has just
// jumped still may: the way back comes at that very moment.
constexpr bool CameraJumpSpeaks(bool jumped, bool dropped, bool withheld) { return jumped && !dropped && !withheld; }

// The place for what a command list has just recorded: its own from before, an empty one, else that of the oldest list. Games
// throw lists away without submitting them, and one that is only let go is never heard of again. `forgets`: the place found
// belongs to such a list. Place: `list` (compares with the list's identity, null when empty) and `order` (of recording).
template <class Place, size_t N, class List>
Place* PlaceFor(Place (&places)[N], const List* list, bool& forgets)
{
    forgets = false;
    for (auto& p : places) if (p.list == list) return &p;
    for (auto& p : places) if (!p.list) return &p;
    Place* oldest = &places[0];
    for (auto& p : places) if (p.order < oldest->order) oldest = &p;
    forgets = true;
    return oldest;
}

// The smaller window enlarges picture `showing` (the picture counter is one further: `counter`). Its inputs are the newest
// ones, or the ones before them where the game recorded its next picture first; those are still in the shared textures until
// that next picture's list went to the graphics card (`given`).
enum class Inputs { Newest, Before, TooLate, None };
constexpr Inputs InputsOf(uint64_t counter, bool newest_valid, uint64_t newest, bool before_valid, uint64_t before, uint64_t given)
{
    if (newest_valid && newest + 1 == counter) return Inputs::Newest;
    const bool kept = before_valid && before + 1 == counter;
    if (given >= counter) return kept ? Inputs::TooLate : Inputs::None;
    return kept ? Inputs::Before : Inputs::None;
}

// The draws the replay takes: of the picture asked for (0: the newest). `kept_now`: the one draws are being kept for, 0: none.
constexpr uint64_t DrawsOf(uint64_t asked, uint64_t kept_now) { return asked && kept_now ? asked : kept_now; }

// The draw replay has no picture before this one: also where the pictures themselves show a cut, or have no pair yet.
constexpr bool ReplayStartsOver(bool history_restarts, bool no_pair, bool cut_in_the_pictures) { return history_restarts || no_pair || cut_in_the_pictures; }

// What is carried from picture to picture (the camera) goes back to how the last delivered picture left it, when a picture after
// that changed it and was then refused: such a picture gives nothing to the next one's history. Pictures by number, 0: none.
constexpr bool ComesBack(uint64_t changed_by, uint64_t last_delivered, uint64_t kept_from)
{
    return last_delivered && changed_by != last_delivered && kept_from == last_delivered;
}

// Why DLSS started over in the smaller window. `asked`: we asked for it (else DLSS did by itself); `with_inputs`: the inputs
// brought the restart, and `why` with it.
struct SmallRestart {
    bool asked = false, with_inputs = false;
    na::referee::RestartWhy why = na::referee::RestartWhy::Unsaid;
    bool first = false, size_changed = false, gap = false;
};
constexpr na::referee::RestartWhy WhyOf(const SmallRestart& r)
{
    using na::referee::RestartWhy;
    if (!r.asked || (!r.with_inputs && r.first)) return RestartWhy::Feature;
    if (r.with_inputs) return r.why != RestartWhy::Unsaid ? r.why : RestartWhy::Feature;
    return r.size_changed ? RestartWhy::Size : r.gap ? RestartWhy::Gap : RestartWhy::JitterChange;
}

// The length of the screen's queue: the game's own value and room for the generated pictures. 0: leave it as it is. A chain
// with a waitable object starts at 1, so a game that waits on it without naming a value (`game` 0) has that one (`untouched`).
// Never lowered: a game waiting for the longer queue would wait for ever.
constexpr uint32_t QueueLength(uint32_t game, uint32_t untouched, bool waits_on_queue, uint32_t generated, uint32_t applied)
{
    if (!game && generated && waits_on_queue) game = untouched ? untouched : 1u;
    if (!game) return 0;
    const uint32_t wanted = (std::min)(game + generated, 16u);
    return wanted > applied ? wanted : 0u;
}

// The pacer's own part of a wait. The screen's ceiling is not in it: it is the real interval between the game's pictures, and
// the generated ones are spaced across it (VARIANT: fg/hold-stays-in-the-interval).
constexpr float OwnWait(float whole, float screens_part) { return whole > screens_part ? whole - screens_part : 0.f; }

} // namespace na::handover
