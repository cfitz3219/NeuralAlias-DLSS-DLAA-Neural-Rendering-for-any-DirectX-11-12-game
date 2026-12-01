// The glass Home menu's view of the program: plain values in, plain requests out.
// Nothing here knows about Direct3D, Windows or RmlUi, so the same menu document runs in the
// game (glass_menu.cpp) and in the off-screen design harness (tools/glass-preview).
#pragma once

#include <string>
#include <vector>

namespace na::glass {

enum class StateKind { Running = 0, Preparing = 1, Stopped = 2 };

struct Level {
    std::string name;     // "DLAA", "Quality", ...
    bool offered = true;  // false: shown greyed out, cannot be picked
};

// What the menu shows. Filled by the host once per menu frame.
struct Snapshot {
    std::string game;           // window title, for the support card
    bool enabled = true;        // NeuralAlias picture work on
    StateKind state = StateKind::Running;
    std::string word;           // one word: "DLAA", "Upscaled", "Preparing", "Stopped", "Off"
    std::string reason;         // one short line under the word
    std::vector<Level> levels;
    int level = 0;              // index into levels
    std::string level_word;     // one word beside the level control: "Applied", "Preparing"
    int sharpness = 67;         // 0..100
    bool fg_offered = false;    // the Frame Generation control exists on this route
    bool fg_can = false;        // it can be switched on now
    bool fg_on = false;
    bool jitter_r2 = false;     // false: Halton
    std::vector<std::string> lod_numbers; // the LOD Bias choices, e.g. "-1.00"
    int lod = 0;                // index of the number in use
    bool lod_can = true;        // false: the number sets itself here and cannot be picked
    std::string lod_word;       // "Applied", "Preparing" or empty
};

// What the person asked for. Every member may be null (the harness leaves most of them out).
struct Actions {
    void (*set_enabled)(bool on) = nullptr;
    void (*set_level)(int index) = nullptr;
    void (*set_sharpness)(int percent) = nullptr; // called while dragging
    void (*commit)() = nullptr;                   // the drag ended: save
    void (*set_frame_generation)(bool on) = nullptr;
    void (*set_jitter_r2)(bool r2) = nullptr;
    void (*set_lod)(int index) = nullptr;
    void (*open_full_menu)() = nullptr;           // hand over to the earlier menu
    void (*close)() = nullptr;
};

} // namespace na::glass
