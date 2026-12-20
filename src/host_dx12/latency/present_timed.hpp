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

enum class PacerSample : uint8_t { None, ManualOff, Probe, Running, NoWait };

// NVAPI returns a window of old frame IDs, including after a mode change. Only credit our
// completed frame to the position it actually ran under. A reused slot rejects the older ID.
struct CompletedModes {
    struct Entry { uint64_t id = 0; int mode = -1; uint32_t generated = 0; bool menu = false; PacerSample pacer = PacerSample::None; };
    std::array<Entry, 256> frames{};
    void Record(uint64_t id, int mode, uint32_t generated = 0, bool menu = false,
                PacerSample pacer = PacerSample::None) {
        if (id) frames[id % frames.size()] = {id, mode, generated, menu, pacer};
    }
    PacerSample Sample(uint64_t id) const {
        return Find(id) >= 0 && !Menu(id) ? frames[id % frames.size()].pacer : PacerSample::None;
    }
    bool Menu(uint64_t id) const {
        return Find(id) >= 0 && frames[id % frames.size()].menu;
    }
    uint32_t Generated(uint64_t id) const {
        return Find(id) >= 0 ? frames[id % frames.size()].generated : 0u;
    }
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

// Only count consecutive, settled foreground polls on one mode. A startup
// disagreement or a background window tells us nothing about DX11 support.
struct RenderDeviceCheck {
    unsigned empty = 0, disagreements = 0;
    bool failed = false;
    // If the driver actually paces the game, missing reports alone are not
    // grounds for switching control to a device that only copies pixels.
    static bool Pacing(bool on, bool driver_saw_sleep, unsigned interval_us, uint64_t calls, uint64_t total_us)
    {
        return on && driver_saw_sleep && (interval_us > 0 || (calls >= 4 && total_us / calls >= 100));
    }
    void ResetEvidence() { empty = disagreements = 0; }
    void Poll(bool accepted, bool foreground, bool matched)
    {
        if (!foreground) { ResetEvidence(); return; }
        if (!accepted) {
            empty = 0;
            if (++disagreements >= 3) failed = true;
        } else {
            disagreements = 0;
            if (matched) empty = 0;
            else if (++empty >= 4) failed = true;
        }
    }
};

// Only completed real presentations supply a proxy budget. A refused
// copy, test or occluded chain must never wait for a nonexistent token.
struct ProxyBudget {
    uint64_t accepted = 0, consumed = 0;
    void Presented() { ++accepted; }
    bool Take() {
        if (accepted == consumed) return false;
        consumed = accepted;
        return true;
    }
};

// Never attribute a delayed presentation to a rebuilt chain or to a
// different controller. No saved raw device pointer is dereferenced.
struct Submission {
    uint64_t frame = 0, generation = 0;
    int mode = -1;
    bool menu = false;
    PacerSample pacer = PacerSample::None;
    bool Current(uint64_t epoch) const { return frame && generation == epoch; }
};

// A poll can contain frames from before a switch, even on a return to the same
// mode. Compare only the latest batch against a recent, confirmed Off reading.
struct RecentDelay {
    struct Settings {
        int mode = -2;
        uint32_t multiplier = 0, neural = 0, level = 0, upscaler = 0;
        uint64_t timing_generation = 0;
        uint32_t fg_mode = 0, fg_target = 0;
        bool SameSetup(const Settings& b) const {
            return multiplier == b.multiplier && neural == b.neural && level == b.level &&
                   upscaler == b.upscaler && timing_generation == b.timing_generation &&
                   fg_mode == b.fg_mode && fg_target == b.fg_target;
        }
        bool operator==(const Settings& b) const { return mode == b.mode && SameSetup(b); }
    } settings;
    uint64_t after = 0;
    bool primed = false;
    uint32_t frames = 0;
    float sum_ms = 0;
    float off_ms = 0, off_input_ms = 0;
    uint32_t off_inputs = 0;
    bool confirmed = false;
    uint64_t measured_at = 0;
    // Compare real frames with the same number of accepted intermediates.
    uint32_t generated = 0, off_generated = 0, last_input_generated = 0;
    bool mixed = false;
    float last_input_ms = 0;
    uint64_t last_input_at = 0;
    uint32_t last_inputs = 0;
    uint64_t off_at = 0, off_input_at = 0;
    uint32_t inputs = 0;
    float input_sum_ms = 0;

    void Restart(Settings current, uint64_t last_started)
    {
        if (current.mode < 0 || !settings.SameSetup(current)) {
            off_ms = off_input_ms = 0;
            off_inputs = 0;
        }
        confirmed = mixed = false;
        measured_at = 0;
        last_inputs = 0;
        settings = current;
        after = last_started;
        primed = false;
        frames = 0; sum_ms = 0;
        inputs = 0; input_sum_ms = 0;
    }
    // A native game can own its frame IDs. Flush the driver's rolling report
    // once after closing Home or regaining focus, even on that path.
    bool BeginPoll(bool succeeded, bool gameplay = true)
    {
        frames = 0; sum_ms = 0;
        inputs = 0; input_sum_ms = 0;
        mixed = confirmed = false;
        const bool ready = succeeded && gameplay && primed;
        primed = succeeded && gameplay;
        return ready;
    }
    void Add(uint64_t id, int frame_mode, float ms, float input_ms = 0, uint32_t accepted = 0)
    {
        if (id <= after || frame_mode < 0 || frame_mode != settings.mode || !(ms > 0.f && ms <= 1000.f)) return;
        if (!frames) generated = accepted;
        else if (generated != accepted) mixed = true;
        ++frames; sum_ms += ms;
        if (input_ms > 0 && input_ms <= ms) { ++inputs; input_sum_ms += input_ms; }
    }
    float InputMean() const { return inputs ? input_sum_ms / static_cast<float>(inputs) : 0.f; }
    float Mean() const { return frames ? sum_ms / static_cast<float>(frames) : 0.f; }
    void FinishPoll(uint64_t now, bool mode_confirmed)
    {
        confirmed = mode_confirmed && frames >= 4;
        if (!confirmed) return;
        measured_at = now;
        if (!mixed && inputs >= 4) {
            last_input_generated = generated;
            last_input_ms = InputMean();
            last_input_at = now;
            last_inputs = inputs;
        }
        if (settings.mode == 0 && !mixed) {
            off_generated = generated;
            off_ms = Mean();
            off_at = now;
            if (inputs >= 4) { off_input_ms = InputMean(); off_inputs = inputs; off_input_at = now; }
            else if (last_input_generated != generated || now - last_input_at > 5000) off_inputs = 0;
        }
    }
    float OffReference(uint64_t now) const
    {
        return settings.mode > 0 && confirmed && !mixed && generated == off_generated && now >= off_at && now - off_at <= 120000 ? off_ms : 0.f;
    }
    bool HasInput(uint64_t now) const
    {
        // Prefer a recent observed input read when both settings have one.
        return confirmed && !mixed && generated == last_input_generated && last_inputs >= 4 && now >= last_input_at && now - last_input_at <= 5000;
    }
    template<size_t N>
    bool FormatComparison(char (&text)[N], uint64_t now) const
    {
        if (!OffReference(now)) return false;
        const bool input = off_inputs >= 4 && HasInput(now) && now >= off_input_at && now - off_input_at <= 120000;
        const float baseline = input ? off_input_ms : off_ms;
        // Use the log's precision and subtract the displayed values.
        const int off = static_cast<int>(baseline * 100.f + 0.5f);
        const int active = static_cast<int>((input ? last_input_ms : Mean()) * 100.f + 0.5f);
        const int diff = active - off;
        const char* mode = settings.mode == 2 ? "Boost" : "On";
        std::snprintf(text, N, "Last play | %s to GPU | Off %.2f ms (%llus earlier) | %s %.2f ms (%+.2f ms)",
                      input ? "Input read" : "Frame start", off / 100.0,
                      static_cast<unsigned long long>((now - (input ? off_input_at : off_at)) / 1000), mode, active / 100.0, diff / 100.0);
        return true;
    }
    // The UI reads a frozen, confirmed gameplay sample. Measure age at the
    // sample itself so inspecting Home cannot change the metric or the pair.
    template<size_t N>
    void FormatGameplay(char (&text)[N], const char* status = nullptr) const
    {
        const char* mode = settings.mode == 2 ? "Boost" : settings.mode == 1 ? "On" : "Off";
        if (status || !confirmed || mixed) {
            if (!status) status = "Return to gameplay to measure latency.";
            if (off_ms > 0)
                std::snprintf(text, N, "Last play | Frame start to GPU | Off %.2f ms | %s", off_ms, status);
            else std::snprintf(text, N, "%s", status);
            return;
        }
        if (FormatComparison(text, measured_at)) return;
        if (settings.mode > 0 && off_ms > 0 && off_generated == generated) {
            // Retain an older reference, but don't calculate a fresh delta from it.
            std::snprintf(text, N, "Last play | Frame start to GPU | Off %.2f ms (older) | %s %.2f ms | Play with Off to refresh.",
                          off_ms, mode, Mean());
            return;
        }
        const bool input = HasInput(measured_at);
        std::snprintf(text, N, "Last play | %s to GPU | %s %.2f ms%s",
                      input ? "Input read" : "Frame start", mode, input ? last_input_ms : Mean(),
                      settings.mode > 0 ? " | Play with Off to compare." : "");
    }
};

// DX11 only. Reuse the Pacer's normal no-wait measurement, without
// changing the user's switch or inserting extra unpaced frames. A poll
// may contain several phases or different numbers of accepted pictures.
// Attribute each completed frame individually and pair like with like.
struct PacerComparison {
    struct Batch {
        float sum = 0;
        unsigned n = 0, waited = 0;
        void Add(float ms, bool paced) {
            sum += ms;
            ++n;
            if (paced) ++waited;
        }
        float Mean() const { return n ? sum / float(n) : 0.f; }
    };
    struct Pair {
        Batch off, on;
        uint64_t last = 0;
        bool automatic = false;
    };
    RecentDelay::Settings setup;
    std::array<Pair, 3> pending{};
    Pair saved{};
    uint64_t after = 0, prompt_until = 0;
    bool in_menu = false;
    void Prepare(RecentDelay::Settings next, uint64_t started, uint64_t now, bool menu) {
        if (!setup.SameSetup(next)) *this = {};
        if (!(setup == next)) {
            after = started;
            prompt_until = now + 2000;
        }
        if (in_menu && !menu) {
            prompt_until = now + 2000;
            // A menu interrupts an unfinished observation. Keep the last
            // complete pair and an explicit manual Off for the same setup.
            for (auto& p : pending) if (p.automatic) p = {};
        }
        setup = next;
        in_menu = menu;
    }
    void Add(uint64_t id, uint32_t generated, PacerSample sample, float ms, uint64_t now) {
        if (in_menu || id <= after || sample == PacerSample::None || !(ms > 0 && ms <= 1000) ||
            generated >= pending.size() || bool(generated) != bool(setup.multiplier)) return;
        if ((sample == PacerSample::ManualOff) != (setup.mode == 0)) return;
        auto& p = pending[generated];
        const bool probe = sample == PacerSample::Probe;
        if (probe || sample == PacerSample::ManualOff) {
            if (p.on.n || p.automatic != probe || now - p.last > 1000 || p.off.n >= 32) {
                // Keep a full probe until the following On frames arrive.
                if (probe && p.automatic && !p.on.n && p.off.n >= 32 && now - p.last <= 1000) return;
                p = {};
            }
            p.automatic = probe;
            p.off.Add(ms, false);
            p.last = now;
            return;
        }
        if (p.off.n < 4 || now - p.last > (p.automatic ? 3000u : 120000u) || p.on.n >= 32) return;
        p.on.Add(ms, sample == PacerSample::Running);
        if (p.on.n >= 8 && (!saved.on.n || p.last > saved.last ||
            (p.last == saved.last && p.on.n >= saved.on.n))) saved = p;
    }
    template<size_t N>
    void Format(char (&text)[N]) const {
        if (saved.on.n) {
            const int off = int(saved.off.Mean() * 100.f + .5f);
            const int on = int(saved.on.Mean() * 100.f + .5f);
            const char* label = saved.automatic ? "Off (warm-up)" : "Off";
            if (!saved.on.waited)
                std::snprintf(text, N, "Last play | Frame to GPU | %s %.2f ms | On %.2f ms (no wait applied)", label, off/100., on/100.);
            else
                std::snprintf(text, N, "Last play | Frame to GPU | %s %.2f ms | On %.2f ms (%+.2f ms)",
                              label, off/100., on/100., (on-off)/100.);
            return;
        }
        const Pair* best = nullptr;
        for (const auto& p : pending) if (p.off.n >= 4 && (!best || p.last > best->last)) best = &p;
        if (best) std::snprintf(text, N, "Frame to GPU | Off %.2f ms | %s", best->off.Mean(),
            setup.mode > 0 ? "Measuring On during gameplay." : "Turn on to compare.");
        else std::snprintf(text, N, "%s", setup.mode > 0 ?
            "Off and On are measured automatically during gameplay." : "Measuring Off during gameplay.");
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
