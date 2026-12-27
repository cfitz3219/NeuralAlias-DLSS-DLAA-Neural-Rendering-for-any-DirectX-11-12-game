#pragma once
// The order in which a game's threads hand work to one queue, held while the call goes on to the runtime.
//
// The runtime has a lock of its own, and it may call back: DXGI hands a queue a Wait from inside D3D12's own ExecuteCommandLists,
// on its own thread, with that lock held. If the hooked Wait then asks for our lock while another thread holds ours and
// waits for the runtime's, both stand still for good and the game with them (2026-12-27: DX12, two Presents a picture, the
// moment the picture size changed). So:
//   - a call that comes from inside another one (this thread is in a submission, whoever's queue it was) never asks for it;
//   - nobody waits for it without end. Past kLongest the call goes on without it. All that is lost is the certainty of the
//     order seen, and the caller must say so (the same as for a nested call).
#include <chrono>
#include <mutex>

namespace na {

class SubmissionOrder {
public:
    static constexpr std::chrono::milliseconds kLongest{250};
    enum class Entry { Held, Nested, Late };

    // Held: Leave() must follow on this thread.
    Entry Enter(bool nested, std::chrono::milliseconds longest = kLongest)
    {
        if (nested || t_held > 0) return Entry::Nested;
        if (!lock_.try_lock_for(longest)) return Entry::Late;
        ++t_held;
        return Entry::Held;
    }
    void Leave()
    {
        --t_held;
        lock_.unlock();
    }
    // Nobody is between Enter and Leave right now; `then` runs while that is so.
    template <class F>
    bool WhileQuiet(F&& then)
    {
        const std::unique_lock<std::timed_mutex> quiet(lock_, std::try_to_lock);
        then();
        return quiet.owns_lock();
    }

private:
    inline static thread_local int t_held = 0; // the queues whose order this thread holds: 0 or 1
    std::timed_mutex lock_;
};

} // namespace na
