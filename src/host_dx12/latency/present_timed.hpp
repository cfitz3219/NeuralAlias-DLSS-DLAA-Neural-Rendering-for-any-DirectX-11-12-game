#pragma once
// NVIDIA Reflex for every DX11 and DX12 game.
//
// A game that ships Reflex calls the driver's Sleep at the start of each frame and marks its frame
// phases itself. Most games do neither, so NeuralAlias times Reflex at the one point every game has:
// its Present. Right after the game's Present returns, the next frame begins; the driver's Sleep is
// called there, so the game starts its next frame as late as the graphics card allows instead of
// queueing finished frames in front of the card. Markers go around the game's Present.
//
// Honest limit: NeuralAlias does not know the moment the game reads input inside its frame, so this
// removes the waiting line in front of the graphics card (the largest share of the delay when the
// card is the limit), not the game's own internal delay. A game's own Reflex, when present, always
// wins: NeuralAlias then only sets its mode.
//
// Plain logic only (no Windows or Direct3D), so the CPU tests can run it.
#include <array>
#include <cstdint>
#include "host_dx12/latency/policy.hpp"

namespace na::latency {

// Who times Reflex in this game. Exactly one at a time; written to the log by name.
enum class Timing : uint8_t { None, Game, Engine, Present };

inline const char* TimingName(Timing t)
{
    switch (t) {
    case Timing::Game: return "game";
    case Timing::Engine: return "engine_adapter";
    case Timing::Present: return "neuralalias_present";
    case Timing::None: break;
    }
    return "none";
}

struct TimingFacts {
    bool driver = false;     // nvapi64.dll answered and Sleep/markers/mode could be reached
    bool game_calls = false; // the game called the driver's Sleep or a marker itself
    bool engine = false;     // a per-game engine adapter supplies true frame timings
    bool allowed = true;     // hidden switch [latency] present_timed (default on)
    bool effects = false;    // the program's effects may run (renderer ready, no comparison baseline)
};

// The choice and its reason (for the log and the menu). Checked in this order on purpose: the game's
// own Reflex is never doubled, and an engine adapter's exact timings beat timing at Present.
inline Timing ChooseTiming(const TimingFacts& f, const char** why)
{
    const char* reason;
    Timing t;
    if (!f.driver) { t = Timing::None; reason = "Needs an NVIDIA graphics card and driver with Reflex; the driver's low-latency functions did not answer."; }
    else if (f.game_calls) { t = Timing::Game; reason = "The game has its own Reflex; NeuralAlias only sets its mode."; }
    else if (f.engine) { t = Timing::Engine; reason = "Timed by the game's engine timings (engine adapter)."; }
    else if (!f.allowed) { t = Timing::None; reason = "Turned off by [latency] present_timed=0."; }
    else if (!f.effects) { t = Timing::None; reason = "Waiting for the game's renderer to be ready."; }
    else { t = Timing::Present; reason = "Timed by NeuralAlias at the game's Present."; }
    if (why) *why = reason;
    return t;
}

// Keeps the method on one swap chain: the game's own window. Another chain (a launcher, a second
// window, a video) takes over only once the bound one has stopped presenting for half a second.
struct ChainBinding {
    static constexpr uint64_t kIdleUs = 500000;
    uintptr_t chain = 0;
    uint64_t last_us = 0, switches = 0;
    bool Accept(uintptr_t c, uint64_t now_us, bool* rebound)
    {
        if (rebound) *rebound = false;
        if (!c) return false;
        if (c == chain) { last_us = now_us; return true; }
        if (chain && now_us >= last_us && now_us - last_us < kIdleUs) return false;
        chain = c; last_us = now_us; ++switches;
        if (rebound) *rebound = true;
        return true;
    }
};

// Frame IDs and marker order for timing at Present. A frame runs from the wake-up after the previous
// Present to the end of its own Present. IDs only ever increase (the driver requires it), also across
// a change of swap chain or device.
struct PresentFrames {
    uint64_t frame = 0; // the newest frame started
    bool open = false;  // its start markers were sent; its Present has not begun yet
    uint64_t wake_us = 0;
    int wake_mode = -1;
    uint64_t Start(uint64_t now_us = 0, int mode = -1)
    {
        wake_us = now_us; wake_mode = mode; open = true;
        return ++frame;
    }
    bool CpuTimeToPresent(uint64_t now_us, int mode, float& ms) const
    {
        return open && mode >= 0 && mode == wake_mode && NativeDuration(wake_us, now_us, ms);
    }
    // The frame this Present closes, or 0 when no frame was started (the first Present, or after Reset).
    uint64_t Present() { if (!open) return 0; open = false; return frame; }
    void Reset() { open = false; }
};

// NVAPI returns a window of old frame IDs, including after a mode change. Only credit our
// completed frame to the position it actually ran under. A reused slot rejects the older ID.
struct CompletedModes {
    struct Entry { uint64_t id = 0; int mode = -1; };
    std::array<Entry, 256> frames{};
    void Record(uint64_t id, int mode) { if (id) frames[id % frames.size()] = {id, mode}; }
    int Find(uint64_t id) const {
        const auto& slot = frames[id % frames.size()];
        return id && slot.id == id ? slot.mode : -1;
    }
};

// Keep only the latest driver batch in the menu. A poll can contain frames from
// before a switch, even when the player just returned to the same Reflex mode.
struct RecentDelay {
    struct Settings {
        int mode = -2;
        uint32_t multiplier = 0, neural = 0, level = 0, upscaler = 0;
        bool operator==(const Settings& b) const {
            return mode == b.mode && multiplier == b.multiplier && neural == b.neural &&
                   level == b.level && upscaler == b.upscaler;
        }
    } settings;
    uint64_t after = 0;
    bool primed = false;
    uint32_t frames = 0;
    float sum_ms = 0;

    void Restart(Settings current, uint64_t last_started)
    {
        settings = current;
        after = last_started;
        primed = false;
        frames = 0; sum_ms = 0;
    }
    bool BeginPoll(bool succeeded)
    {
        frames = 0; sum_ms = 0;
        const bool ready = succeeded && primed;
        if (succeeded) primed = true;
        return ready;
    }
    void Add(uint64_t id, int frame_mode, float ms)
    {
        if (id <= after || frame_mode < 0 || frame_mode != settings.mode || !(ms > 0.f && ms <= 1000.f)) return;
        ++frames; sum_ms += ms;
    }
    float Mean() const { return frames ? sum_ms / static_cast<float>(frames) : 0.f; }
};

// Session totals for the diagnostic log. Different positions may cover entirely
// different scenes and workloads. They cannot establish which mode was faster.
struct ModeLatency {
    struct Slot { uint64_t frames = 0; double sum_ms = 0; Samples recent; };
    std::array<Slot, 3> slots{};
    void Add(int mode, float ms)
    {
        if (mode < 0 || mode > 2 || !(ms >= 0.f) || ms > 1000.f) return;
        auto& s = slots[static_cast<size_t>(mode)];
        ++s.frames; s.sum_ms += ms; s.recent.Add(ms);
    }
    float Mean(int mode) const
    {
        if (mode < 0 || mode > 2) return 0.f;
        const auto& s = slots[static_cast<size_t>(mode)];
        return s.frames ? static_cast<float>(s.sum_ms / static_cast<double>(s.frames)) : 0.f;
    }
    uint64_t Frames(int mode) const { return mode >= 0 && mode <= 2 ? slots[static_cast<size_t>(mode)].frames : 0; }
};

} // namespace na::latency
