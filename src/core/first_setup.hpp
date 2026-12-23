// First-time set-up (devices, DLSS start, the passes' programs, the motion working set) runs on a thread
// of its own in the product, so a game never stops drawing while it happens (the tester 2026-11-27: a game
// froze when it ran on the game's thread). Until it is there, frames are left as the game drew them.
//
// Tests that count delivered frames from the very first call ask for the old order here: set-up done
// inside the first call. Nothing in the product sets it.
#pragma once
#include <atomic>

namespace na::first_setup {
inline std::atomic<bool>& InlineForTests()
{
    static std::atomic<bool> inline_setup{false};
    return inline_setup;
}
// Held by each thread that does it, from before the thread starts until its work is over. While one is held, frames
// without DLSS are a start that is still running, not a failure (native_present/small_window.hpp gives it a time limit).
class Working {
public:
    Working() { Count().fetch_add(1, std::memory_order_acq_rel); }
    ~Working() { Count().fetch_sub(1, std::memory_order_acq_rel); }
    Working(const Working&) = delete;
    Working& operator=(const Working&) = delete;
    static bool Any() { return Count().load(std::memory_order_acquire) > 0; }
private:
    static std::atomic<int>& Count() { static std::atomic<int> count{0}; return count; }
};
} // namespace na::first_setup
