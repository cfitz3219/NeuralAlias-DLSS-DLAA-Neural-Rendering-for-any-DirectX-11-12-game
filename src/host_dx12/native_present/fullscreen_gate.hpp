// Fullscreen gate test (2026-12-18). One question, asked before any "real smaller window" route is
// built: will a game in exclusive fullscreen (and borderless) render at a smaller size when every
// size answer it can get agrees on a smaller screen, from the first moment it runs? And can it
// change that size while it runs (no restart)?
//
// What it does, for every game type alike (window, monitor and DXGI answers only; no game names):
//  - the virtual screen from start-up (size_spoof SetBootScreen) and the game's window attached at
//    creation (InstallWindowCreationHook), so the start-up measurement already sees the smaller screen;
//  - exclusive fullscreen is never handed to the game: its SetFullscreenState(TRUE) is answered
//    "done" while the window simply covers its monitor (the display mode never changes), and
//    GetFullscreenState tells the game it is fullscreen. Windows stretches the smaller picture to the
//    window, so this test looks slightly soft; DLSS is not part of the question;
//  - counts the size of every screen-sized picture the game creates to draw into (DX11 and DX12),
//    and every swap chain size it asks for;
//  - after the game has drawn for a while, tries three live changes in turn (resize message, display
//    change message, focus lost and regained like an alt-tab), each to the other size and back, and
//    records which one, if any, made the game rebuild at the new size.
// Results: "fullscreen_gate" events in the status log and NeuralAlias-fullscreen-gate-<pid>.txt.
// [present] fullscreen_gate=1 (test packages only), gate_scale (0.667), gate_scale_live (0.5).
#pragma once
#include <cstdint>

namespace na::native_present::gate {
// Keep exclusive requests on the desktop mode independently of the test.
// This path never starts the sizing probe, runner or simulated focus events.
bool EnableBorderless();
bool Borderless();
// Boot worker, before the core attaches. result_path: the results file (may be null).
bool Start(double scale, double live_scale, const wchar_t* result_path);
bool Active();
double Scale(); // the size the game is told now, as a fraction of the real one
// Exclusive fullscreen kept away from the game (see above).
bool FakeFullscreen();
void SetFakeFullscreen(bool on);
// A picture the game creates with render-target use (any API).
void NoteTarget(uint32_t w, uint32_t h);
// A swap chain size the game created or resized to (after any rewrite: what it really holds).
void NoteBuffers(uint32_t w, uint32_t h, const char* how);
// A Present from the game (frames counter; the runner waits for drawing before judging).
void NotePresent();
// One status line ("fullscreen_gate ...").
void FormatStatus(char* out, uint32_t capacity);
// Level window test ([present] level_window_test=1, test packages only). The same start as the gate test (the
// game is told 0.667 of the screen from its first moment, so its window is attached), then, once it draws,
// the level picked in the menu sets the size it is told: DLAA the full screen, Quality 0.667, Performance 0.5,
// each changed live by the display-change message (the route the gate test saw followed both ways). The
// caller keeps the Fold off while this runs. Each change: one "fullscreen_gate level_window ..." line.
bool StartLevels(const wchar_t* result_path);
// The level the menu asks for now (0 DLAA, 1 Quality, 2 Performance, 3 Balanced read as Quality); cheap.
void NoteLevel(uint32_t level);
} // namespace na::native_present::gate
