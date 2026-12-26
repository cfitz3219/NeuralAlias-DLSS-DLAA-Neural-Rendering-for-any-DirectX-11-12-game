#pragma once
// Why DLAA could not start: which step refused, kept as a short code for the menu's sign. The full reason, with the
// system's or NVIDIA's own code, is in the log. The same numbers on DX11 and DX12.
#include <cstdint>
#include <cstdio>

namespace na::start_failure {

enum class Step : uint32_t {
    None = 0,
    Device = 1,    // DL-01 our DX12 device on the game's graphics card
    Queue = 2,     // DL-02 its command queue
    Sharing = 3,   // DL-03 the fences shared between the game's DX11 device and ours
    Passes = 4,    // DL-04 our own GPU passes
    Folder = 5,    // DL-05 the runtime's working folder
    Runtime = 6,   // DL-06 the NVIDIA or FSR runtime did not start
    NotHere = 7,   // DL-07 the runtime started and says it cannot run on this card or driver
    Companion = 8, // DL-08 the helper program
};

// "Failed to start (DL-03)"; `words` says more than that when it is not empty.
inline void Sign(Step step, const char* words, char* out, size_t capacity)
{
    const char* said = words && *words ? words : "Failed to start";
    if (step == Step::None) std::snprintf(out, capacity, "%s", words ? words : "");
    else std::snprintf(out, capacity, "%s (DL-%02u)", said, static_cast<unsigned>(step));
}

} // namespace na::start_failure