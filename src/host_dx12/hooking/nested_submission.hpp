#pragma once
// A queue submission that reaches our hook while this thread is already inside one, or inside a library we called, is never
// the game's: a driver library, a layer (Microsoft's debug layer hands NVIDIA's optical flow a queue it submits through
// itself) or another overlay did it as part of the work we are in. It is passed on. Looked at as the game's it would ask for
// locks this thread holds.
#include <utility>

namespace na::hooking {

inline thread_local bool t_inside_submission = false;

struct InsideSubmission {
    InsideSubmission() : before(std::exchange(t_inside_submission, true)) {}
    ~InsideSubmission() { t_inside_submission = before; }
    InsideSubmission(const InsideSubmission&) = delete;
    InsideSubmission& operator=(const InsideSubmission&) = delete;
    const bool before; // this thread was inside one already
};

} // namespace na::hooking
