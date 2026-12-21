// Every controller on the PC, read for the NeuralAlias menu by one background thread, the same for
// DX11, DX12 and Vulkan games:
//  - Xbox-style (XInput) pads, all four player slots, through the host's own unhooked XInput
//    (so the game being shown a resting pad while the menu is open never blinds the menu), or
//    through a copy loaded here when the host has none;
//  - every other game controller Windows lists as an HID joystick or gamepad: PlayStation
//    (USB and Bluetooth, DualShock 4 and DualSense), Nintendo, and plain USB/Bluetooth pads,
//    mapped by meaning (pad_map.hpp).
// Several pads at once act as one. Nothing here depends on which way the game reads its own
// controller. Holding Select (View, Back, Share/Create, -) for two seconds calls `on_open`.
// Windows: pad_reader_win.cpp.
#pragma once

#include "pad_map.hpp"

#include <cstdint>

namespace na::pad {

struct Config {
    void* xinput_get_state = nullptr; // DWORD WINAPI (DWORD, XINPUT_STATE*), unhooked; null: load one here
    void (*on_open)() = nullptr;      // called on the reading thread when Select has been held for two seconds
    void (*log)(const char* line) = nullptr; // one line, no line ending
};

// Starts the reading thread (once; later calls only update the XInput entry point if given one).
bool Start(const Config& config);
// The host has hooked XInput since: read through its unhooked entry point from now on.
void SetXInput(void* xinput_get_state);
// Every pad together, now. `connected`: at least one controller answered.
State Read(bool* connected = nullptr);
// What a game reading XInput player `index` is shown: Select held back (SelectGate), and every
// button let go while `resting` (the menu is open). Call from the host's XInput hook on every read,
// also while the menu is open, with the buttons and packet number the pad really has; `packet`
// is moved on when only our change differs (PacketCounter).
uint16_t ForGame(unsigned index, uint16_t buttons, bool resting, uint32_t* packet);
// For the log: XInput pads and other controllers being read now.
void Count(uint32_t* xinput, uint32_t* others);

} // namespace na::pad
