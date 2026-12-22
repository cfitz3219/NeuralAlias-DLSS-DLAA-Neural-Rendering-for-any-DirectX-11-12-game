// Windows stretching the game's finished picture (core/window_stretch.hpp): measured in the running game, said once on
// screen and in both menus, and put right with Windows' own per-program setting when the player asks. DX11 and DX12.
#pragma once
#include <dxgi.h>

namespace na::overlay::stretch {

// The game's Present, on its own thread. Cheap; the first call starts the measuring thread.
void Note(IDXGISwapChain* chain, UINT flags);

struct Notice {
    char text[260] = {};    // empty: nothing to say now
    bool offered = false;   // the switch has a meaning here: the game is stretched, or our setting is on
    bool on = false;        // our setting is on for this game
};
Notice Get();
// Turns the setting on or takes it back. It counts from the game's next start.
void Toggle();

} // namespace na::overlay::stretch
