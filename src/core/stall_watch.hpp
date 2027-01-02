#pragma once
// Stall watch: when a game thread is held inside one of our entry points
// (Present, command submission) for a long time, the log says for how long
// and which named step took it.
//
// It only observes. It never changes what is drawn, never waits and never
// takes a lock: a few atomics the watcher thread may read, and thread-local
// bookkeeping for the calling thread itself. Steps named on a thread that
// is not inside an entry point (our workers) are ignored.
//
// Two reports:
//  - Leave(): after a slow stay returned (a hitch that recovered).
//  - Peek(): from another thread while the call has still not returned
//    (a freeze in progress), once per stall.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace na::stall {

constexpr uint64_t kSlowMs = 250;    // a returned Present this long is reported
constexpr uint64_t kSlowStepMs = 100; // ... or one in which a single named step of ours took this long: a hitch we made
constexpr uint64_t kFrozenMs = 2000; // a Present still inside after this long is reported once

inline uint64_t NowMs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count()) + 1; // never 0: 0 means "not inside"
}

// One slot per thread that ever entered (the presenting thread and the game's
// submitting threads). A thread beyond the table still gets its own slow
// report; only the watcher cannot see it.
struct Slot {
    std::atomic<uint64_t> entered_ms{0};     // 0 = not inside
    std::atomic<const char*> where{nullptr}; // string literal: which entry point
    std::atomic<const char*> step{nullptr};  // string literal of the step in progress
    std::atomic<uint64_t> step_ms{0};
    std::atomic<uint64_t> serial{0}, peeked{0};
};
constexpr unsigned kSlots = 32;
struct Shared {
    Slot slots[kSlots];
    std::atomic<unsigned> claimed{0};
    std::atomic<uint64_t> slow{0}, frozen{0};
};
inline Shared& State() { static Shared s; return s; }

struct Local {
    unsigned depth = 0;
    uint64_t entered_ms = 0, worst_ms = 0;
    uint64_t inner_ms = 0;  // time of the steps that ended inside the one now open
    uint64_t longest_ms = 0; // the longest step with what ran inside it
    const char* worst = nullptr;
    const char* where = "";
    Slot* slot = nullptr;
    bool asked = false;
};
inline Local& Mine() { thread_local Local l; return l; }

struct Report {
    uint64_t total_ms = 0, slowest_ms = 0;
    const char* slowest = "";
    const char* where = "";
};
constexpr const char* kUnnamed = "no named step (the game's own call, or the driver)";

// `where` must be a string literal.
inline void Enter(const char* where, uint64_t now = NowMs())
{
    auto& l = Mine();
    if (l.depth++) return; // entered again from inside ours: one stay
    l.entered_ms = now; l.worst_ms = 0; l.inner_ms = 0; l.longest_ms = 0; l.worst = nullptr; l.where = where;
    if (!l.asked) {
        l.asked = true;
        auto& s = State();
        const unsigned i = s.claimed.fetch_add(1, std::memory_order_relaxed);
        if (i < kSlots) l.slot = &s.slots[i];
        else s.claimed.store(kSlots, std::memory_order_relaxed);
    }
    if (auto* slot = l.slot) {
        slot->step.store(nullptr, std::memory_order_relaxed);
        slot->where.store(where, std::memory_order_relaxed);
        slot->serial.fetch_add(1, std::memory_order_relaxed);
        slot->entered_ms.store(now, std::memory_order_release);
    }
}
// True when this stay was slow enough to report.
inline bool Leave(Report& out, uint64_t now = NowMs())
{
    auto& l = Mine();
    if (!l.depth || --l.depth) return false;
    if (auto* slot = l.slot) {
        slot->entered_ms.store(0, std::memory_order_release);
        slot->step.store(nullptr, std::memory_order_relaxed);
    }
    const uint64_t total = now >= l.entered_ms ? now - l.entered_ms : 0;
    if (total < kSlowMs && l.longest_ms < kSlowStepMs) return false;
    State().slow.fetch_add(1, std::memory_order_relaxed);
    out.total_ms = total; out.slowest_ms = l.worst_ms; out.where = l.where;
    out.slowest = l.worst ? l.worst : kUnnamed;
    return true;
}

// A named step on a thread that is inside. `name` must be a string literal.
class Step {
public:
    explicit Step(const char* name, uint64_t now = NowMs()) : name_(name)
    {
        auto& l = Mine();
        if (!l.depth) return;
        active_ = true; start_ = now;
        inner_before_ = l.inner_ms; l.inner_ms = 0;
        if (auto* slot = l.slot) {
            previous_ = slot->step.load(std::memory_order_relaxed);
            previous_ms_ = slot->step_ms.load(std::memory_order_relaxed);
            slot->step_ms.store(now, std::memory_order_relaxed);
            slot->step.store(name, std::memory_order_release);
        }
    }
    void End(uint64_t now = NowMs())
    {
        if (!active_) return;
        active_ = false;
        auto& l = Mine();
        const uint64_t took = now >= start_ ? now - start_ : 0;
        // Its own time counts, without the steps inside it: the report names the one that waited, not the one around it.
        const uint64_t own = took > l.inner_ms ? took - l.inner_ms : 0;
        if (own > l.worst_ms) { l.worst_ms = own; l.worst = name_; }
        if (took > l.longest_ms) l.longest_ms = took;
        l.inner_ms = inner_before_ + took;
        if (auto* slot = l.slot) {
            slot->step_ms.store(previous_ms_, std::memory_order_relaxed);
            slot->step.store(previous_, std::memory_order_release);
        }
    }
    ~Step() { End(); }
    Step(const Step&) = delete;
    Step& operator=(const Step&) = delete;
private:
    const char* name_;
    const char* previous_ = nullptr;
    uint64_t previous_ms_ = 0, start_ = 0, inner_before_ = 0;
    bool active_ = false;
};

// From any other thread: a game thread has been inside one of our entry points for at least `ms`. Whatever the game was
// asked meanwhile, it cannot answer.
inline bool Held(uint64_t ms, uint64_t now = NowMs())
{
    auto& s = State();
    const unsigned n = (std::min)(s.claimed.load(std::memory_order_relaxed), kSlots);
    for (unsigned i = 0; i < n; ++i) {
        const uint64_t entered = s.slots[i].entered_ms.load(std::memory_order_acquire);
        if (entered && now >= entered && now - entered >= ms) return true;
    }
    return false;
}

// From any other thread: true once per stay that is still inside after kFrozenMs.
// Call again until it returns false (more than one thread can be held).
inline bool Peek(Report& out, uint64_t now = NowMs())
{
    auto& s = State();
    const unsigned n = (std::min)(s.claimed.load(std::memory_order_relaxed), kSlots);
    for (unsigned i = 0; i < n; ++i) {
        auto& slot = s.slots[i];
        const uint64_t entered = slot.entered_ms.load(std::memory_order_acquire);
        if (!entered || now < entered || now - entered < kFrozenMs) continue;
        const uint64_t serial = slot.serial.load(std::memory_order_relaxed);
        if (slot.peeked.exchange(serial, std::memory_order_relaxed) == serial) continue;
        if (slot.entered_ms.load(std::memory_order_acquire) != entered) continue; // it returned meanwhile
        s.frozen.fetch_add(1, std::memory_order_relaxed);
        const char* step = slot.step.load(std::memory_order_acquire);
        const uint64_t step_ms = slot.step_ms.load(std::memory_order_relaxed);
        const char* where = slot.where.load(std::memory_order_relaxed);
        out.total_ms = now - entered;
        out.where = where ? where : "";
        out.slowest = step ? step : kUnnamed;
        out.slowest_ms = step && now >= step_ms ? now - step_ms : 0;
        return true;
    }
    return false;
}

} // namespace na::stall
