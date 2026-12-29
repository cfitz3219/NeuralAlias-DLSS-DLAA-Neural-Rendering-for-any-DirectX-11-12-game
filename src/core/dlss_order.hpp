#pragma once
// Who may make a DLSS feature now. DLSS 310.9.16 spoils a feature that is evaluated after a smaller one was made: coloured
// bands over the whole picture, for as long as that feature is used. Two threads make features beside the game: the start-up
// warm-up, whose Quality and Performance are made only to be released again, and the one that makes the next level. So the
// warm-up comes first or not at all. Both ask here with the backend's lock held, right before they take NVIDIA's.
namespace na::dlss_order {

struct Facts {
    bool wanted = true;       // the request still stands: not outdated, DLSS neither let go nor given up
    bool warming = false;     // the warm-up has not finished
    int being_made = 0;       // real features inside NVIDIA's call, or about to be
    int in_use = 0;           // real features a view has or may still take up
};
enum class Answer { Make, Wait, GiveUp };

// A real feature. Only the thread that makes it waits; the game goes on with the picture it has.
constexpr Answer Real(const Facts& f) { return !f.wanted ? Answer::GiveUp : f.warming ? Answer::Wait : Answer::Make; }
// The warm-up, when it is asked for and again when it begins: a real feature may have come in between.
constexpr Answer WarmUp(const Facts& f) { return !f.wanted || f.being_made || f.in_use ? Answer::GiveUp : Answer::Make; }

} // namespace na::dlss_order