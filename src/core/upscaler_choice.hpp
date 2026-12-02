// Which upscaler family works on the route where NeuralAlias adds it itself: NVIDIA DLSS or
// AMD FSR 3.1. The pure decisions, kept apart from D3D12 and from the menu so tests can check them.
//
//  - The player's choice (Cort 2026-12-02): More has one control, "DLSS | FSR 3.1". A family that
//    cannot be used here is shown greyed out and cannot be picked: FSR 3.1 when it was not installed,
//    DLSS when the graphics card is not NVIDIA's.
//  - What is used: the choice where it can be used; otherwise the family that can.
//  - The menu's change of family: every menu ducks under the bottom of the screen, the program
//    switches while nothing of the menu is seen, and the menu slides back out with the other
//    family's controls.
//  - When the program may switch: only once the graphics card has finished every piece of work
//    the old family was given, and Frame Generation has let go of what it made.
#pragma once

#include <cstdint>

namespace na::upscaler {

// Stored per game ([j2] upscaler): 0 = DLSS, 1 = FSR 3.1. Anything else is read as DLSS.
enum class Family : uint32_t { Dlss = 0, Fsr = 1 };
inline Family FromStored(uint32_t stored) { return stored == 1 ? Family::Fsr : Family::Dlss; }
inline uint32_t ToStored(Family f) { return f == Family::Fsr ? 1u : 0u; }
inline const char* Name(Family f) { return f == Family::Fsr ? "FSR 3.1" : "DLSS"; }

// What this PC and this install allow.
struct Facts {
    bool nvidia_card = false;   // the card the game draws on is NVIDIA's
    bool software_card = false; // a software device (tests): keeps the earlier behaviour, DLSS's path
    bool fsr_installed = false; // AMD's files are in fsr316\ beside NeuralAlias
};
inline bool Offered(Family f, const Facts& facts)
{
    if (f == Family::Fsr) return facts.fsr_installed && !facts.software_card;
    return facts.nvidia_card || facts.software_card;
}
// The family that works: the player's where it is offered, otherwise the one that is. A card that is
// not NVIDIA's gets FSR even when its files are missing, so the menu can say that they are missing
// instead of trying DLSS on a card that cannot have it.
inline Family Use(Family wanted, const Facts& facts)
{
    if (facts.software_card) return Family::Dlss;
    if (!facts.nvidia_card) return Family::Fsr;
    return wanted == Family::Fsr && facts.fsr_installed ? Family::Fsr : Family::Dlss;
}

// ---- Switching while the game runs (no restart) ------------------------------------------------
// The old family is let go only when nothing of it can still be running on the graphics card.
struct Busy {
    uint32_t uses_running = 0;      // evaluations recorded or submitted and not yet finished on the GPU
    uint32_t being_made = 0;        // features being created or released off the frame
    bool frame_generation_holds = false; // Frame Generation still has what it made with the old family
};
enum class Step { Wait, Switch };
inline Step NextStep(const Busy& b) { return b.uses_running || b.being_made || b.frame_generation_holds ? Step::Wait : Step::Switch; }

// ---- The menu's swap ---------------------------------------------------------------------------
// Down: More closes and the strip slides under the screen's edge. Hidden: the program is told and the
// menu waits until it reports the new family (or gives up waiting and shows what is true). Up: the
// ordinary entrance. Times in seconds since the swap was asked for.
enum class Swap { Idle, Down, Hidden, Up };
constexpr double kSwapDownSeconds = 0.5;    // the strip's fade ends at 0.45 s; it is out of sight by then
constexpr double kSwapWaitSeconds = 5.0;    // longest wait for the program before the menu comes back anyway (NVIDIA's runtime takes about 1.5 s to start)
inline Swap SwapStage(double since_asked, bool program_reports_wanted)
{
    if (since_asked < 0) return Swap::Idle;
    if (since_asked < kSwapDownSeconds) return Swap::Down;
    if (!program_reports_wanted && since_asked < kSwapDownSeconds + kSwapWaitSeconds) return Swap::Hidden;
    return Swap::Up;
}

} // namespace na::upscaler
