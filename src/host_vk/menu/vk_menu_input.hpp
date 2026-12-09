// The game window's mouse, keys and controller for the glass menu on Vulkan, and the lock that
// keeps the game from acting on them while the menu is open. Windows: vk_menu_input_win.cpp
// (the DX overlay's recipe). Elsewhere (tests): nothing; tests feed the menu through
// na::vkmenu::Test.
#pragma once

#include <cstdint>

namespace na::vkmenu::input {

struct Frame {
    bool have_window = false;
    bool toggle = false;      // the Home key went down since the last Poll
    bool reveal = false;      // Home went down with Ctrl and Delete held: show or put away Loupe and Split screen
    bool have_mouse = false;
    float mouse_x = 0, mouse_y = 0;   // the window's client pixels
    float client_w = 0, client_h = 0;
    bool draw_pointer = false;        // the system pointer is hidden: the menu draws its own
    bool buttons[3] = {};             // left, right, middle; held now
    float wheel = 0;                  // notches since the last Poll, up positive
    bool escape = false;              // Escape went down since the last Poll
    uint32_t pad = 0;                 // na::glass PadBit values held now
};

// The window the game presents to (a HWND on Windows); null lets go of it. `log` takes one line.
void SetWindow(void* window, void (*log)(const char*));
// Once per present, on the presenting thread.
void Poll(bool menu_open, Frame& out);
// The menu opened or closed: lock or free the game's input, show or give back the pointer.
void SetOpen(bool open);
// How many of the game's input paths are guarded (for the log).
uint32_t Guards();

} // namespace na::vkmenu::input
