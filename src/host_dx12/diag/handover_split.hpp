#pragma once
// WHY log: where the game's own thread spends its time inside the DX11 hand-over (native11 Fire, the
// consumer's EvaluateFrame, and back). Log only: nothing here is read by any decision.
//
// One clock runs from the start of Fire to its end. Lap(step) gives the time since the previous lap to
// `step`, so the steps always add up to the whole and nothing is counted twice. The running frame lives on
// its thread (no lock, no allocation); a delivered frame is added to the totals in End, which the provider
// calls under its own lock. One event line about every 5 seconds, and one when the level on screen changes.
//
// On one frame in eight each lap also reads the processor time the thread really got. A step with much wall
// time and little processor time was waiting (asleep); a step with both was working (or spinning).
#include "host_dx12/diag/event_log.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <intrin.h>
#include <windows.h>

namespace na::diag::handover {

enum Step : uint32_t {
    Provider,      // Fire before the callback: the camera pick and the frame's facts
    Painter,       // the Referee's painter question closed just before Fire
    Checks,        // the consumer's checks before a frame slot is taken
    SlotWait,      // finding a free frame slot, and waiting for the graphics card when there is none
    SlotReset,     // list reset, the slot's last GPU times read
    Decide,        // camera matrices, history and level decisions before the motion work
    NvidiaFlow,    // NVIDIA's optical flow prepared for this picture
    Motion,        // the motion passes recorded
    Fold,          // the level's fold passes and decisions
    Ngx,           // DLSS's own evaluate call
    RecordRest,    // everything else recorded on the list (Frame Generation, Neural Rendering, sharpening, barriers)
    CloseList,     // the D3D12 list closed
    CopyIn,        // the D3D11 copies into the shared pictures
    SignalCall,    // the D3D11 fence signal before the flush
    FlushCall,     // the D3D11 Flush
    QueueFences,   // the D3D12 queue's fence wait and signal
    NvidiaSubmit,  // NVIDIA's optical flow submitted
    Execute,       // ExecuteCommandLists
    CopyBack,      // the D3D11 fence wait, the copy back and the retiring signal
    Rest,          // everything else in the consumer
    ProviderAfter, // Fire after the callback
    kSteps
};

inline const char* Key(uint32_t s)
{
    static const char* const k[kSteps] = {"provider", "painter", "checks", "slot_wait", "slot_reset", "decide", "nvidia_flow", "motion",
        "fold", "dlss_evaluate", "record_rest", "close_list", "d3d11_copy_in", "d3d11_signal", "d3d11_flush", "queue_fences",
        "nvidia_submit", "execute_lists", "d3d11_copy_back", "rest", "provider_after"};
    return k[s];
}

struct Frame {
    bool on = false, sampled = false;
    int64_t begin = 0, last = 0;
    int64_t ticks[kSteps]{};
    uint64_t last_tsc = 0, last_cycles = 0;
    uint64_t tsc[kSteps]{}, cycles[kSteps]{};
    uint32_t level = 0;
    const char* level_name = "DLAA";
    unsigned long long number = 0; // the provider's frame number, once it is known (log only)
};
inline thread_local Frame t_frame;
inline thread_local int64_t t_painter = 0; // the painter's question ends before Fire begins

// Guarded by the caller of End (the provider's lock).
struct Totals {
    uint64_t frames = 0, sampled = 0, dropped = 0, draws = 0;
    int64_t ticks[kSteps]{}, whole = 0, longest = 0;
    uint64_t tsc[kSteps]{}, cycles[kSteps]{};
    int64_t since = 0;
    uint32_t level = 0;
    const char* level_name = "DLAA";
};
inline Totals g_totals;
inline uint64_t g_seen = 0;

inline int64_t Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

inline void Lap(Step s)
{
    Frame& f = t_frame;
    if (!f.on) return;
    const int64_t now = Now();
    f.ticks[s] += now - f.last;
    f.last = now;
    if (f.sampled) {
        ULONG64 cycles = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
        const uint64_t tsc = __rdtsc();
        f.tsc[s] += tsc - f.last_tsc;
        f.cycles[s] += cycles - f.last_cycles;
        f.last_tsc = tsc; f.last_cycles = cycles;
    }
}

// The level this frame was shown at; `name` must outlive the program (a literal).
inline void Level(uint32_t level, const char* name)
{
    t_frame.level = level;
    t_frame.level_name = name;
}

inline void Say(Totals& t, int64_t now)
{
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    const double ms = 1000.0 / double(hz.QuadPart), n = double(t.frames);
    const auto on_cpu = [&](uint32_t s) { return t.tsc[s] ? 100.0 * double(t.cycles[s]) / double(t.tsc[s]) : 0.0; };
    char steps[900] = "", busy[700] = "";
    int a = 0, b = 0;
    uint32_t top = 0;
    uint64_t all_tsc = 0, all_cycles = 0;
    for (uint32_t s = 0; s < kSteps; ++s) {
        if (t.ticks[s] > t.ticks[top]) top = s;
        all_tsc += t.tsc[s]; all_cycles += t.cycles[s];
        if (a >= 0 && a < int(sizeof steps)) a += std::snprintf(steps + a, sizeof steps - a, "%s%s=%.4f", s ? " " : "", Key(s), double(t.ticks[s]) * ms / n);
        if (b >= 0 && b < int(sizeof busy)) b += std::snprintf(busy + b, sizeof busy - b, "%s%s=%.0f", s ? " " : "", Key(s), on_cpu(s));
    }
    const double share = t.whole ? 100.0 * double(t.ticks[top]) / double(t.whole) : 0.0, top_cpu = on_cpu(top);
    na::eventlog::Emit("native11_handover_split",
        "api=dx11 level=%s frames=%llu not_delivered=%llu seconds=%.1f scene_draws_per_frame=%.0f total_ms=%.4f longest_ms=%.3f on_cpu_percent=%.0f | "
        "ms_per_frame{%s} | on_cpu_percent{%s} cpu_frames=%llu | why=\"the game's thread spends %.2f ms a frame handing the picture over; the largest step "
        "is %s with %.0f%% of it, and the thread is %s there\"",
        t.level_name, (unsigned long long)t.frames, (unsigned long long)t.dropped, double(now - t.since) * ms / 1000.0, double(t.draws) / n,
        double(t.whole) * ms / n, double(t.longest) * ms, all_tsc ? 100.0 * double(all_cycles) / double(all_tsc) : 0.0, steps, busy,
        (unsigned long long)t.sampled, double(t.whole) * ms / n, Key(top), share,
        !t.sampled ? "not yet timed" : top_cpu >= 75.0 ? "running (work or spinning)" : top_cpu <= 25.0 ? "asleep, waiting" : "partly running, partly waiting");
}

// A single frame that took very long, on either thread: which steps the time went to. The totals above say what a frame
// costs as a rule; a standstill of 2.4 s had left nothing but its length.
inline void SaySlow(const Frame& f, int64_t whole, const char* thread, unsigned long long frame)
{
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    const double ms = 1000.0 / double(hz.QuadPart);
    if (double(whole) * ms < 100.0) return;
    static std::atomic<unsigned> said{0};
    if (said.load(std::memory_order_relaxed) >= 40 || said.fetch_add(1, std::memory_order_relaxed) >= 40) return;
    char steps[400] = "";
    int at = 0;
    for (uint32_t s = 0; s < kSteps; ++s)
        if (double(f.ticks[s]) * ms >= 5.0 && at >= 0 && at < int(sizeof steps))
            at += std::snprintf(steps + at, sizeof steps - at, "%s%s=%.0f", at ? " " : "", Key(s), double(f.ticks[s]) * ms);
    na::eventlog::Emit("native11_handover_slow", "thread=%s frame=%llu ms=%.0f steps_ms{%s}", thread, frame, double(whole) * ms, steps);
}

// The recording thread's frame: timed like the game thread's, kept out of its totals.
struct WorkerScope {
    unsigned long long frame;
    explicit WorkerScope(unsigned long long number) : frame(number)
    {
        t_frame = Frame{};
        t_frame.on = true;
        t_frame.begin = t_frame.last = Now();
    }
    ~WorkerScope()
    {
        Lap(Rest);
        t_frame.on = false;
        SaySlow(t_frame, t_frame.last - t_frame.begin, "recording", frame);
    }
    WorkerScope(const WorkerScope&) = delete;
    WorkerScope& operator=(const WorkerScope&) = delete;
};

// One per Fire. End needs the provider's lock held, as Fire holds it on every way out.
struct Scope {
    bool delivered = false;
    uint32_t draws = 0;
    Scope()
    {
        Frame& f = t_frame;
        f = Frame{};
        f.on = true;
        f.sampled = (++g_seen & 7) == 0;
        f.ticks[Painter] = t_painter;
        if (f.sampled) {
            ULONG64 cycles = 0;
            QueryThreadCycleTime(GetCurrentThread(), &cycles);
            f.last_cycles = cycles; f.last_tsc = __rdtsc();
        }
        f.begin = f.last = Now();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ~Scope()
    {
        Lap(ProviderAfter);
        Frame& f = t_frame;
        f.on = false;
        t_painter = 0;
        SaySlow(f, f.last - f.begin + f.ticks[Painter], "game", f.number);
        Totals& t = g_totals;
        if (!t.since) t.since = f.begin;
        if (!delivered) { ++t.dropped; return; }
        if (t.level != f.level) {
            if (t.frames >= 30) Say(t, f.begin);
            t = Totals{};
            t.since = f.begin;
        }
        t.level = f.level; t.level_name = f.level_name;
        const int64_t whole = f.last - f.begin + f.ticks[Painter];
        ++t.frames; t.draws += draws; t.whole += whole;
        if (whole > t.longest) t.longest = whole;
        if (f.sampled) ++t.sampled;
        for (uint32_t s = 0; s < kSteps; ++s) { t.ticks[s] += f.ticks[s]; t.tsc[s] += f.tsc[s]; t.cycles[s] += f.cycles[s]; }
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        if (f.last - t.since >= 5 * hz.QuadPart) {
            Say(t, f.last);
            t = Totals{};
            t.since = f.last; t.level = f.level; t.level_name = f.level_name;
        }
    }
};

struct PainterScope {
    int64_t from = Now();
    ~PainterScope() { t_painter += Now() - from; }
};

} // namespace na::diag::handover
