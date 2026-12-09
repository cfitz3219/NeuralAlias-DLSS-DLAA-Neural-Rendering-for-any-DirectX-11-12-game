#pragma once
// The Referee's ledger on the host (core/referee_ledger.hpp holds the counting and its tests).
// Every decider that changes the picture by itself reports its control here as a state: the value in
// force and whether it is experimenting. Watching only: nothing waits on this and nothing is decided
// here. Frame() is called once per accepted real presentation the Referee has a receipt for. The totals go
// to the log (`referee_ledger`) at most every ten seconds, and only when something changed.
// The calls are made where a state changes, not per draw, so the one lock is taken rarely.
#include "core/referee_ledger.hpp"
#include "host_dx12/diag/event_log.hpp"
#include <cstdint>
#include <mutex>

namespace na::referee_ledger {

using referee::Control;

struct Book {
    std::mutex m;
    referee::Ledger ledger;
};
inline Book& Get()
{
    static Book book;
    return book;
}

// Writes the totals when they are due. Called with the lock released.
inline void Summary(bool due, const char* line)
{
    if (due)
        eventlog::Emit("referee_ledger", "watching_only=1 calm_ms=%llu %s", static_cast<unsigned long long>(referee::Ledger::kCalmMs), line);
}

inline void StateInLane(Control control, unsigned lane, uint64_t value, bool experimenting)
{
    char line[1536];
    bool due;
    {
        auto& b = Get();
        std::lock_guard<std::mutex> lock(b.m);
        const uint64_t now = GetTickCount64();
        b.ledger.State(control, lane, value, experimenting, now);
        due = b.ledger.SummaryDue(now);
        if (due) b.ledger.Format(line, sizeof line);
    }
    Summary(due, line);
}

inline void State(Control control, bool dx12, uint64_t value, bool experimenting) { StateInLane(control, dx12 ? 1u : 0u, value, experimenting); }
// For code both APIs share that does not know which one it serves.
inline void StateShared(Control control, uint64_t value, bool experimenting) { StateInLane(control, referee::kLaneShared, value, experimenting); }

inline void Refused(Control control, bool dx12)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.Refused(control, dx12 ? 1u : 0u);
}

// One accepted real presentation.
inline void Frame()
{
    char line[1536];
    bool due;
    {
        auto& b = Get();
        std::lock_guard<std::mutex> lock(b.m);
        const uint64_t now = GetTickCount64();
        b.ledger.Tick(now);
        due = b.ledger.SummaryDue(now);
        if (due) b.ledger.Format(line, sizeof line);
    }
    Summary(due, line);
}

} // namespace na::referee_ledger
