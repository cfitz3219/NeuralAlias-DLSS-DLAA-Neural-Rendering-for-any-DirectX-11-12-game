// What the glass Home menu shows and changes in the running program: fills a Snapshot from the
// live state and settings, and gives the Actions that do exactly what the earlier menu's rows do
// (same settings, same calls). No drawing and no RmlUi here.
#pragma once

#include "glass_model.hpp"
#include "host_dx12/overlay/msaa_notice.hpp"

namespace na::glass {

// The strip's daily controls exist on this route (NeuralAlias adds DLAA to this game).
bool Applies();
// Both menu renderers share the same per-Present decision, even while Home is closed.
const na::overlay::msaa::Guide& AdvanceMsaa();
const na::overlay::msaa::Guide& MsaaGuide();
void ChooseMsaa(bool on);
void DismissMsaa();
void MsaaDrawn(bool passive);
void FillMsaaNotice(Snapshot& s, bool passive, bool controller);
void FillSnapshot(Snapshot& snapshot, const char* game, bool loupe_open); // the loupe covers the Frame Generation sign
// `open_full_menu` and `close` belong to the overlay; the rest act on the program.
Actions HostActions(void (*open_full_menu)(), void (*close)());

} // namespace na::glass
