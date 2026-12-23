// What the glass Home menu shows and changes in the running program: fills a Snapshot from the
// live state and settings, and gives the Actions that do exactly what the earlier menu's rows do
// (same settings, same calls). No drawing and no RmlUi here.
#pragma once

#include "glass_model.hpp"

namespace na::glass {

// The strip's daily controls exist on this route (NeuralAlias adds DLAA to this game).
bool Applies();
void FillSnapshot(Snapshot& snapshot, const char* game, bool loupe_open); // the loupe covers the Frame Generation sign
// `open_full_menu` and `close` belong to the overlay; the rest act on the program.
Actions HostActions(void (*open_full_menu)(), void (*close)());

} // namespace na::glass
