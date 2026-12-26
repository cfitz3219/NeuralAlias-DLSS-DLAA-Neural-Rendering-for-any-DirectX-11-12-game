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
    void (*save_proof)(const referee::Coordinator::ProvenRecipe&) = nullptr;
    uint64_t first_present = 0, next_verification = 0;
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
        eventlog::Emit("referee_ledger", "one_at_a_time=coordinator calm_ms=%llu %s", static_cast<unsigned long long>(referee::Ledger::kCalmMs), line);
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



// Is one of our own experiments that change the picture live? (core/referee_coordinator.hpp PictureTrial)
// `now`: the ledger's clock, for the caller to compare against.
inline bool PictureTrial(uint64_t& since, uint64_t& ended, uint64_t& now)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    now = GetTickCount64();
    return b.ledger.PictureTrial(since, ended);
}

inline bool Claim(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Claim(control, lane, referee::Urgency(control), GetTickCount64()) != 0;
}

inline uint64_t Restore(Control control, unsigned lane, uint64_t fallback)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Restore(control, lane, fallback);
}

inline void EndScope(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.EndScope(control, lane, GetTickCount64());
}

inline referee::TrialPermission Permission(Control control, unsigned lane)
{
    return {&Claim, control, lane, &Restore};
}

inline bool TransferJitterMove(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.Transfer(Control::JitterAmount, control, lane, GetTickCount64());
}

inline void NewUserSetting(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.NewUserSetting(control, lane);
}

// The Referee for DLAA in the place of the game's own TAA (core/temporal_aa_referee.hpp).
struct GameTaa {
    unsigned lane = 0;
    bool Claim() const { return referee_ledger::Claim(Control::GameTaa, lane); }
    void State(uint64_t value, bool experimenting) const { StateInLane(Control::GameTaa, lane, value, experimenting); }
    void NewSetting() const { NewUserSetting(Control::GameTaa, lane); }
};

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

inline bool BeginChange(Control control, unsigned lane, uint64_t incumbent, const char* why)
{
    if (!Claim(control, lane)) return false;
    StateInLane(control, lane, incumbent, true);
    eventlog::Emit("referee_change", "control=%s lane=%s decision=%llu why=\"%s\"",
        referee::ControlName(control), referee::LaneName(lane),
        static_cast<unsigned long long>(Decision(control, lane)), why);
    return true;
}

inline void JudgeShared(Control control, uint64_t value, bool experimenting, bool judged_by_value = true)
{
    StateInLane(control, referee::kLaneShared, value, experimenting, judged_by_value);
}

template<class WorldCheck>
bool BeginWorld(WorldCheck& check, bool dx12)
{
    const unsigned lane = dx12 ? 1u : 0u;
    if (!Claim(Control::WorldRoute, lane)) return false;
    const bool first = !check.Looks();
    check.Begin();
    if (first)
        WorldInquiry(check, dx12, "opened", "the route has enough clean draws for a picture comparison");
    WorldInquiry(check, dx12, "check chosen", "compare the candidate with the two reference pictures");
    return true;
}

template<class Split>
bool BeginHudSearch(Split& split, bool dx12)
{
    const unsigned lane = dx12 ? 1u : 0u;
    if (split.holds_permit && !Expired(Control::HudSplit, lane)) return true;
    if (split.holds_permit) {
        split.holds_permit = false;
        Judge(Control::HudSplit, dx12, 0, false, false, false);
    }
    const bool granted = BeginChange(Control::HudSplit, lane, 0, "the HUD is not yet separated; check another copy point while showing real pictures");
    split.holds_permit = granted;
    return granted;
}

template<class Split>
void EndHudSearch(Split& split, bool dx12)
{
    if (!split.holds_permit) return;
    split.holds_permit = false;
    Judge(Control::HudSplit, dx12, 0, false, false, false);
}

inline void Exposed(Control control, unsigned lane)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.Exposed(control, lane);
}

inline bool MayLook(bool settled, bool damage = false)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    return b.ledger.MayLook(GetTickCount64(), settled, damage);
}

inline void ObserveRecipe(Control control, unsigned lane, uint64_t value)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.ObserveRecipe(control, lane, value, GetTickCount64());
}

inline void CancelRecipe(Control control, unsigned lane, uint64_t value)
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.ledger.CancelRecipe(control, lane, value);
}

inline void SetRecipeWriter(void (*writer)(const referee::Coordinator::ProvenRecipe&))
{
    auto& b = Get();
    std::lock_guard<std::mutex> lock(b.m);
    b.save_proof = writer;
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
    char line[8192];
    bool due;
    referee::Coordinator::ProvenRecipe proofs[referee::kSlots];
    unsigned count = 0;
    uint64_t first = 0, verified_at = 0;
    referee::Coordinator::Verification verification;
    void (*save)(const referee::Coordinator::ProvenRecipe&) = nullptr;
    {
        auto& b = Get();
        std::lock_guard<std::mutex> lock(b.m);
        const uint64_t now = GetTickCount64();
        b.ledger.Tick(now);
        if (!b.first_present) b.first_present = now;
        if (now >= b.next_verification) {
            b.next_verification = now + referee::Ledger::kSummaryMs;
            first = b.first_present;
            verified_at = now;
            verification = b.ledger.Verify();
        }
        save = b.save_proof;
        if (save) while (count < referee::kSlots && b.ledger.TakeProof(proofs[count])) ++count;
        due = b.ledger.SummaryDue(now);
        if (due) b.ledger.Format(line, sizeof line);
    }
    if (verified_at)
        eventlog::Emit("referee_ledger", "verification=1 pid=%lu first_ms=%llu present_ms=%llu frames=%llu overlaps=%llu rapid=%llu exposed_unqualified=%llu looks=%llu",
            GetCurrentProcessId(), static_cast<unsigned long long>(first), static_cast<unsigned long long>(verified_at),
            static_cast<unsigned long long>(verification.frames), static_cast<unsigned long long>(verification.overlaps),
            static_cast<unsigned long long>(verification.rapid), static_cast<unsigned long long>(verification.exposed),
            static_cast<unsigned long long>(verification.looks));
    Summary(due, line);
    for (unsigned i = 0; i < count; ++i) save(proofs[i]);
}

} // namespace na::referee_ledger
