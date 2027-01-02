#pragma once
// dx12_cpu_split: what our hooks cost a DX12 game, by kind of call, and how long the game's threads stood still for one
// another at our lock. Log only; the DX11 side has native11_cpu_frame_split. One picture in eight is measured: in it every
// call is counted and about one in sixteen timed for all of them, submissions and Map/Unmap every time; the driver's own
// part of a call is taken out. In every other picture a hook reads one flag.
#include "core/call_turns.hpp"

#include <atomic>
#include <cstdint>
#include <iterator>

namespace na::observe::cpu_split {

enum class Kind : uint32_t { Draws, RootData, Tables, Barriers, Targets, Copies, States, Descriptors, Maps, Submits, Count };
inline constexpr const char* kNames[] = {"draws", "root_data", "tables", "barriers", "targets", "copies", "states", "descriptors", "maps", "submits"};
constexpr uint32_t kKinds = uint32_t(Kind::Count);
static_assert(std::size(kNames) == kKinds, "one name a kind");
constexpr uint32_t kApart = 16, kPicturesApart = 8;
constexpr bool EveryTime(Kind k) { return k == Kind::Maps || k == Kind::Submits; }

struct Totals { std::atomic<uint64_t> calls{0}, ticks{0}; };
inline Totals g_totals[kKinds];
inline std::atomic<bool> g_measured{false}; // this picture is one of the measured

// Each thread adds up for itself and hands over now and then: many threads record at once, and a shared number written by
// all of them on every call would cost more than what is measured.
struct Mine {
    uint64_t ticks[kKinds]{};
    uint32_t calls[kKinds]{}, held = 0;
    sampling::Turns turns;
    void HandOver()
    {
        held = 0;
        for (uint32_t i = 0; i < kKinds; ++i) {
            if (!calls[i]) continue;
            g_totals[i].calls.fetch_add(calls[i], std::memory_order_relaxed);
            g_totals[i].ticks.fetch_add(ticks[i], std::memory_order_relaxed);
            calls[i] = 0; ticks[i] = 0;
        }
    }
};
inline thread_local Mine t_mine;
constexpr uint32_t kHeld = 32; // timed calls between two hand-overs

// Around a hook. `game`: the game's own call, not our work and not the runtime forwarding one.
class CallTimer {
public:
    CallTimer(Kind kind, bool game)
    {
        if (!g_measured.load(std::memory_order_relaxed) || !game) return;
        ++t_mine.calls[uint32_t(kind)];
        if (!EveryTime(kind) && !t_mine.turns.Next(kApart)) return;
        kind_ = kind;
        since_ = sampling::Ticks();
    }
    ~CallTimer()
    {
        if (!since_) return;
        const uint64_t all = sampling::Ticks() - since_, ours = all > driver_ ? all - driver_ : 0;
        const bool every = EveryTime(kind_);
        t_mine.ticks[uint32_t(kind_)] += every ? ours : ours * kApart;
        if (++t_mine.held >= kHeld || every) t_mine.HandOver();
    }
    CallTimer(const CallTimer&) = delete;
    CallTimer& operator=(const CallTimer&) = delete;
    bool Timed() const { return since_ != 0; }
    void Driver(uint64_t ticks) { driver_ += ticks; }
private:
    Kind kind_ = Kind::Draws;
    uint64_t since_ = 0, driver_ = 0;
};

// Around the driver's part of that call.
class DriverPart {
public:
    explicit DriverPart(CallTimer& call) : call_(call), since_(call.Timed() ? sampling::Ticks() : 0) {}
    ~DriverPart() { if (since_) call_.Driver(sampling::Ticks() - since_); }
    DriverPart(const DriverPart&) = delete;
    DriverPart& operator=(const DriverPart&) = delete;
private:
    CallTimer& call_;
    const uint64_t since_;
};

} // namespace na::observe::cpu_split
