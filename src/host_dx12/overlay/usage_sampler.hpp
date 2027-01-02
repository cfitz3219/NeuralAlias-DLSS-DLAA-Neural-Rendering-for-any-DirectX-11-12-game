#pragma once
#include <cstddef>

// Diagnostic CPU/GPU usage sampler for test packages ([observe] usage_log=1 or profile_hooks=1).
// A background thread samples every 5 s: whole-machine CPU, this process's CPU, its busiest
// threads (a CPU-bound game usually shows one thread near 100 % while the total stays low),
// and GPU engine utilisation (all processes and this process). It never touches rendering.
namespace na::usage {
// gpu_counters: also read Windows' GPU Engine / GPU Memory performance counters (system-wide, every engine of
// every process, each 5 s). Those queries are a known source of frame-time spikes, so they are off unless a
// diagnostic run asks ([observe] usage_gpu_counters=1 or profile_hooks=1). Without them the VRAM figures come
// from DXGI (this process's usage and budget), which is cheap.
void Start(bool gpu_counters = false);           // idempotent; call after boot, never from DllMain
int FormatLine(char* out, std::size_t size);    // "usage ...\r\n", or 0 when not started / no sample yet
// The latest video memory sample in MB: the whole process (the game's memory and ours) and the budget.
// False when the sampler is not running or has no sample yet.
// outside_mb: what of it lies in the computer's ordinary memory, which the card reads many times slower; below 0 = unknown.
bool VideoMemory(double* process_mb, double* budget_mb, double* outside_mb = nullptr);
}
