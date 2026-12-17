#pragma once
// NVIDIA Reflex for every DX11 and DX12 game.
//
// A game that ships Reflex calls the driver's Sleep at the start of each frame and marks its frame
// phases itself. Most games do neither, so NeuralAlias times Reflex at the one point every game has:
// its Present. Right after the game's Present returns, the next frame begins; the driver's Sleep is
// called there. The first observed game input read and first use of the bound graphics context
// or queue refine this estimate. Neither callback sleeps.
//
// An API read cannot establish when the engine consumed an input or finished simulation.
// A game's own Reflex, when present, always wins.
//
// Plain logic only (no Windows or Direct3D), so the CPU tests can run it.
#include <array>
#include <cmath>
#include <cstdio>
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

// Learn whether this presenting thread also submits game graphics. Only split simulation
// from submission after seeing that boundary. Lose the split on a miss and learn again.
struct FrameSignals {
    uint64_t id = 0;
    bool learned = false, waiting = false, sampled = false;
    bool Begin(uint64_t frame, bool bound)
    {
        id = frame;
        waiting = bound && learned;
        sampled = false;
        learned = false;
        return waiting;
    }
    bool Input(uint64_t frame)
    {
        if (!frame || frame != id || !waiting || sampled) return false;
        sampled = true;
        return true;
    }
    bool Render(uint64_t frame)
    {
        if (!frame || frame != id) return false;
        learned = true;
        const bool mark = waiting;
        waiting = false;
        return mark;
    }
    bool Close()
    {
        const bool missed = waiting;
        id = 0;
        waiting = false;
        return missed;
    }
};

// A bridged DX11 device can accept the mode but never report completed frames.
// Keep its presenting device as a one-way fallback, without alternating every frame.
struct RenderDeviceCheck {
    unsigned empty = 0;
    bool failed = false;
    void Poll(bool accepted, bool foreground, bool matched)
    {
        if (!accepted) failed = true;
        else if (!foreground || matched) empty = 0;
        else if (++empty >= 4) failed = true;
    }
};

// One real frame may remain in the worker (including all its generated pictures).
// Only throttle when a second real frame has actually accumulated. Bound the wait
// to one measured frame, at most 16 ms, even when the window stops presenting.
inline unsigned QueueWaitMs(bool active, unsigned generated, unsigned pending, float frame_ms)
{
    if (!active || !generated || pending <= 1 || !(frame_ms > 0.f)) return 0;
    return frame_ms >= 16.f ? 16u : static_cast<unsigned>(std::ceil(frame_ms));
}

// A poll can contain frames from before a switch, even on a return to the same
// mode. Compare only the latest batch against a recent, confirmed Off reading.
struct RecentDelay {
    struct Settings {
        int mode = -2;
        uint32_t multiplier = 0, neural = 0, level = 0, upscaler = 0;
        uint64_t timing_generation = 0;
        bool SameSetup(const Settings& b) const {
            return multiplier == b.multiplier && neural == b.neural && level == b.level &&
                   upscaler == b.upscaler && timing_generation == b.timing_generation;
        }
        bool operator==(const Settings& b) const { return mode == b.mode && SameSetup(b); }
    } settings;
    uint64_t after = 0;
    bool primed = false;
    uint32_t frames = 0;
    float sum_ms = 0;
    float off_ms = 0;
    uint64_t off_at = 0;
    uint32_t inputs = 0;
    float input_sum_ms = 0;

    void Restart(Settings current, uint64_t last_started)
    {
        if (current.mode <= 0 || !settings.SameSetup(current)) off_ms = 0;
        settings = current;
        after = last_started;
        primed = false;
        frames = 0; sum_ms = 0;
        inputs = 0; input_sum_ms = 0;
    }
    bool BeginPoll(bool succeeded)
    {
        frames = 0; sum_ms = 0;
        inputs = 0; input_sum_ms = 0;
        if (!succeeded) off_ms = 0;
        const bool ready = succeeded && primed;
        if (succeeded) primed = true;
        return ready;
    }
    void Add(uint64_t id, int frame_mode, float ms, float input_ms = 0)
    {
        if (id <= after || frame_mode < 0 || frame_mode != settings.mode || !(ms > 0.f && ms <= 1000.f)) return;
        ++frames; sum_ms += ms;
        if (input_ms > 0 && input_ms <= ms) { ++inputs; input_sum_ms += input_ms; }
    }
    float InputMean() const { return inputs ? input_sum_ms / static_cast<float>(inputs) : 0.f; }
    float Mean() const { return frames ? sum_ms / static_cast<float>(frames) : 0.f; }
    void FinishPoll(uint64_t now, bool mode_confirmed)
    {
        if (!mode_confirmed) off_ms = 0;
        else if (settings.mode == 0 && frames) {
            off_ms = Mean();
            off_at = now;
        }
    }
    float OffReference(uint64_t now) const
    {
        // Long sessions can cover unrelated scenes. Require a fresh Off sample after 30 s.
        return settings.mode > 0 && frames && now >= off_at && now - off_at <= 30000 ? off_ms : 0.f;
    }
    template<size_t N>
    bool FormatComparison(char (&text)[N], uint64_t now) const
    {
        const float baseline = OffReference(now);
        if (!baseline) return false;
        // Subtract the displayed tenths so the numbers always agree.
        const int off = static_cast<int>(baseline * 10.f + 0.5f);
        const int active = static_cast<int>(Mean() * 10.f + 0.5f);
        const int diff = active - off;
        const char* mode = settings.mode == 2 ? "Boost" : "On";
        std::snprintf(text, N, "Last Off %.1f ms | %s %.1f ms (%+.1f ms)",
                      off / 10.0, mode, active / 10.0, diff / 10.0);
        return true;
    }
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
