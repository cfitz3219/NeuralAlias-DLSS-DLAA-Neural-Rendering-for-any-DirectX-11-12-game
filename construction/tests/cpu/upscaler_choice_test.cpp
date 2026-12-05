// DLSS or FSR 3.1 on the added route: what the menu offers, what is used, when the program may
// switch while the game runs, and the menu's duck-under swap (core/upscaler_choice.hpp).
#include "test_support.hpp"
#include "core/upscaler_choice.hpp"
#include <cstring>
using namespace na::upscaler;

int main() { return test::run({
    {"the stored choice is DLSS unless it says FSR 3.1", [] {
        CHECK(FromStored(0) == Family::Dlss && FromStored(1) == Family::Fsr && FromStored(7) == Family::Dlss);
        CHECK(ToStored(Family::Fsr) == 1 && ToStored(Family::Dlss) == 0);
        CHECK(!std::strcmp(Name(Family::Fsr), "FSR 3.1") && !std::strcmp(Name(Family::Dlss), "DLSS"));
    }},
    {"FSR 3.1 is greyed out when it was not installed, DLSS when the card is not NVIDIA's", [] {
        Facts rtx; rtx.nvidia_card = true;
        CHECK(Offered(Family::Dlss, rtx) && !Offered(Family::Fsr, rtx));
        rtx.fsr_installed = true;
        CHECK(Offered(Family::Dlss, rtx) && Offered(Family::Fsr, rtx));
        Facts other; other.fsr_installed = true;
        CHECK(!Offered(Family::Dlss, other) && Offered(Family::Fsr, other));
    }},
    {"the player's choice is used where it can be, otherwise the family that can", [] {
        Facts rtx; rtx.nvidia_card = true; rtx.fsr_installed = true;
        CHECK(Use(Family::Dlss, rtx) == Family::Dlss && Use(Family::Fsr, rtx) == Family::Fsr);
        rtx.fsr_installed = false;
        CHECK(Use(Family::Fsr, rtx) == Family::Dlss); // chosen in an earlier install, files gone: DLSS keeps working
        Facts other; other.fsr_installed = true;
        CHECK(Use(Family::Dlss, other) == Family::Fsr && Use(Family::Fsr, other) == Family::Fsr);
        other.fsr_installed = false;
        CHECK(Use(Family::Dlss, other) == Family::Fsr); // never DLSS on a card that cannot have it; the menu says the files are missing
        Facts warp; warp.software_card = true; warp.fsr_installed = true;
        CHECK(Use(Family::Fsr, warp) == Family::Dlss && !Offered(Family::Fsr, warp));
    }},
    {"the program switches only when the graphics card is done with the old family", [] {
        Busy b;
        CHECK(NextStep(b) == Step::Switch);
        b.uses_running = 1; CHECK(NextStep(b) == Step::Wait);
        b = Busy{}; b.being_made = 1; CHECK(NextStep(b) == Step::Wait);
        b = Busy{}; b.frame_generation_holds = true; CHECK(NextStep(b) == Step::Wait);
    }},
    {"the menu ducks under, waits out of sight for the program, then slides back", [] {
        CHECK(SwapStage(-1, false) == Swap::Idle);
        CHECK(SwapStage(0.0, false) == Swap::Down && SwapStage(0.49, true) == Swap::Down); // always fully down first
        CHECK(SwapStage(0.6, false) == Swap::Hidden);
        CHECK(SwapStage(0.6, true) == Swap::Up);
        CHECK(SwapStage(kSwapDownSeconds + kSwapWaitSeconds + 0.01, false) == Swap::Up); // comes back anyway and shows what is true
    }},
}); }
