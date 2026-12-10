#pragma once
// The Referee's ledger on the host (core/referee_ledger.hpp holds the counting and its tests).
// Every decider that changes the picture by itself reports its control here as a state: the value in
// force and whether it is experimenting. The judges inside the Referee also ask here before they begin
// an experiment (Free): one at a time, a hold after a change, a growing rest after a take-back. The
// deciders outside it are recorded only. Frame() is called once per accepted real presentation the Referee has a receipt for. The totals go
// to the log (`referee_ledger`) at most every ten seconds, and only when something changed.
// The calls are made where a state changes, not per draw, so the one lock is taken rarely.
#include "core/referee_coordinator.hpp"
#include "host_dx12/diag/event_log.hpp"
#include <cstdint>
#include <mutex>

namespace na::referee_ledger {

using referee::Control;

struct Book {
    std::mutex m;
    referee::Coordinator ledger; // the ledger with the one-at-a-time rule on top (core/referee_coordinator.hpp)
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
        eventlog::Emit("referee_ledger", "one_at_a_time=inside_judges calm_ms=%llu %s", static_cast<unsigned long long>(referee::Ledger::kCalmMs), line);
}

inline void StateInLane(Control control, unsigned lane, uint64_t value, bool experimenting, bool judged_by_value = true, bool held_back = false)
{
    char line[3072];
    bool due;
    {
        auto& b = Get();
        std::lock_guard<std::mutex> lock(b.m);
        const uint64_t now = GetTickCount64();
        b.ledger.State(control, lane, value, experimenting, now, judged_by_value, held_back);
        due = b.ledger.SummaryDue(now);
        if (due) b.ledger.Format(line, sizeof line);
    }
    Summary(due, line);
}

inline void State(Control control, bool dx12, uint64_t value, bool experimenting) { StateInLane(control, dx12 ? 1u : 0u, value, experimenting); }
// A judge under the coordinator: `held_back` when it had the evidence to begin and Free() had said no;
// `judged_by_value` false when its experiment only looks and changes no value of its own.
inline void Judge(Control control, bool dx12, uint64_t value, bool experimenting, bool held_back, bool judged_by_value = true)
{
    StateInLane(control, dx12 ? 1u : 0u, value, experimenting, judged_by_value, held_back);
}
// May this control's judge begin an experiment on its next sample? (one at a time, hold, rest)
inline bool Free(Control control, bool dx12)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Free(control, dx12 ? 1u : 0u, GetTickCount64());
}
// For code both APIs share that does not know which one it serves.
inline void StateShared(Control control, uint64_t value, bool experimenting) { StateInLane(control, referee::kLaneShared, value, experimenting); }

inline unsigned Urgency(Control c)
{
    switch (c) {
    case Control::StillMeshMove:
    case Control::Overlays:
    case Control::StageRecovery: return 3;
    case Control::WorldRoute:
    case Control::DepthCopy:
    case Control::HudSplit:
    case Control::FrameGen:
    case Control::StartRetry: return 2;
    case Control::Anisotropic: return 0;
    default: return 1;
    }
}

inline bool Claim(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Claim(control, lane, Urgency(control), GetTickCount64()) != 0;
}

inline referee::TrialPermission Permission(Control control, unsigned lane)
{
    return {&Claim, control, lane};
}

inline bool TransferJitterMove(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Transfer(Control::JitterAmount, control, lane, GetTickCount64());
}

inline void Withdraw(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.Withdraw(control, lane);
}

inline uint64_t Decision(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Decision(control, lane);
}

inline bool Expired(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Expired(control, lane, GetTickCount64());
}

inline bool SampleFor(Control control, unsigned lane, uint64_t decision)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.SampleFor(control, lane, decision, GetTickCount64());
}

template<class WorldCheck>
void WorldInquiry(const WorldCheck& check, bool dx12, const char* event, const char* why)
{
    char line[160];
    check.Questions().Format(line, sizeof line);
    eventlog::Emit("referee_inquiry", "path=%s event=\"%s\" %s cost_ms=unmeasured why=\"%s\"",
        dx12 ? "dx12" : "native11", event, line, why);
}

inline void Refused(Control control, bool dx12)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.Refused(control, dx12 ? 1u : 0u);
}

// One accepted real presentation.
inline void Frame()
{
    char line[3072];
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
