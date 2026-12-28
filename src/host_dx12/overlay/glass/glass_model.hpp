// The glass Home menu's view of the program: plain values in, plain requests out.
// Nothing here knows about Direct3D, Windows or RmlUi, so the same menu document runs in the
// game (glass_menu.cpp) and in the off-screen design harness.
#pragma once

#include <string>
#include <vector>

namespace na::glass {

// Reserve room for five modes and both comparison tools on the widest strip.
// Limit the height too, so the side stack and the cards fit short ultrawide screens.
inline float FitScale(float scale, float screen_width, float screen_height)
{
    const float max_width_scale = 0.88f * screen_width / (82.0f * 25.0f);
    const float max_height_scale = screen_height / (40.0f * 25.0f);
    if (scale > max_width_scale) scale = max_width_scale;
    return scale > max_height_scale ? max_height_scale : scale;
}

// The controller as the menu sees it, from any pad (src/core/gamepad): the D-pad or left stick, the
// confirm and back buttons (A and B on an Xbox pad, Cross and Circle on a PlayStation pad, A and B by
// their printed letters on a Nintendo pad), and the shoulder buttons (previous / next control).
enum PadBit : unsigned { kPadUp = 1, kPadDown = 2, kPadLeft = 4, kPadRight = 8, kPadAccept = 16, kPadBack = 32, kPadPrevious = 64, kPadNext = 128 };

enum class PictureStatus { Quiet, Preparing, Upscaled, UpscaledShaders, FailedToStart };

inline const char* StatusLabel(PictureStatus status)
{
    switch (status) {
    case PictureStatus::Preparing: return "Preparing";
    case PictureStatus::Upscaled: return "Upscaled";
    case PictureStatus::UpscaledShaders: return "Upscaled"; // one word for both methods: the menu never names the method
    case PictureStatus::FailedToStart: return "Failed to start";
    case PictureStatus::Quiet: return "";
    }
    return "";
}

struct Level {
    std::string name;     // "DLAA", "Quality", ...
    bool offered = true;  // false: shown greyed out, cannot be picked
};

// One row of the Debug menu: a name and a button. `id` comes back through Actions::debug.
struct DebugItem {
    int id = 0;
    std::string label;
    std::string button;   // what the button says now ("Capture 8", "Depth", "On")
    bool on = false;      // drawn lit: a switch that is on, a test that is running
    bool available = true;
};

// What the menu shows. Filled by the host once per menu frame.
struct Snapshot {
    std::string word;         // said in place of the status word when the player has something to do
    bool loupe_available = false, loupe_open = false, loupe_ready = false, loupe_saving = false;
    bool loupe_split = false; // the open comparison is shown as the whole screen in two halves, not as the Loupe
    std::string loupe_note;
    std::string careful_note;   // why NeuralAlias started switched off; empty once it is on again
    std::string stretch_note;   // Windows enlarges the game's picture after us, or what the switch for it did
    bool stretch_offered = false, stretch_on = false;
    std::string game;           // window title, for the support card
    int menu_edge = 0;          // persisted order: bottom, top, left, right
    bool enabled = true;        // NeuralAlias picture work on
    PictureStatus status = PictureStatus::Quiet;
    std::vector<Level> levels;
    int level = 0;              // index into levels
    bool native_dlss = false;
    bool sharpness_offered = true;
    bool dlss_model_offered = true;
    bool fg_model_offered = true;
    std::string nr_note;
    int sharpness = 49;         // 0..100
    bool fg_offered = false;    // the Frame Generation control exists on this route
    bool fg_can = false;        // it can be switched on now
    std::string fg_note;        // the short sign after a failed start, with its error code; empty once it has been seen
    int fg_count = 0;           // generated pictures per rendered frame: 0 Off, 1 x2, 2 x3
    bool fg_x3 = true;          // false: this graphics card makes one extra picture at most (x3 greyed)
    int fg_model = 0;           // "Frame Gen Models": 0 not chosen, 2 Quality, 3 Fast (na::fglive::kModel...)
    std::string fg_model_note;  // one line only while a model change is being applied or was refused
    bool fg_vsync = true;       // V-Sync: On = tear-free and held to the screen, Off = runs free and may tear
    bool game_msaa_met = false, game_msaa_on = false; // On requests the override, Off leaves the game alone
    bool msaa_passive = false; // render only the hint, with no menu input or cursor
    std::string msaa_title, msaa_help, msaa_action;
    bool msaa_failed = false;
    bool sharpness_held = false;   // DLAA takes the place of the game's TAA: its picture is the game's history, so no sharpening
    int dlss_model = 255;       // the letter in use: 12 L, 13 M, 11 K, 10 J (255 only for a game with its own DLSS: NVIDIA chooses)
    bool jitter_r2 = true;      // false: Halton (the choice lives in the Debug menu)
    // Neural Rendering: its switch on the strip and "Neural Rendering Models" under More.
    bool nr_offered = false;    // the control exists here (NVIDIA's Neural Rendering can be made on this route)
    bool nr_can = false;        // it can be switched on now
    bool nr_on = false;
    int nr_model = 0;           // 0 Fast (NVIDIA's newer model), 1 Quality (its original model)
    // The upscaler family under More: "DLSS | FSR 3.1". Changing it ducks every menu
    // under the screen's edge; the strip slides back with the other family's controls.
    bool upscaler_offered = false; // the control exists on this route (where NeuralAlias adds the upscaler itself)
    int upscaler = 0;              // the family in use: 0 DLSS, 1 FSR 3.1 (na::upscaler::Family)
    bool dlss_offered = true;      // false: greyed out, this graphics card cannot have DLSS
    bool fsr_offered = false;      // false: greyed out, FSR 3.1 was not installed
    int nr_style = 0;           // 0-based; shown as 1, 2, 3 ...
    int nr_style_count = 1;     // how many styles NVIDIA's file offers (the row shows from 2 up)
    int nr_strength = 100;      // 0..100: the ONE strength control; everything Neural Rendering does follows it
    bool nr_hdr = false;        // the shown picture is HDR: only then does the HDR brightness reference apply
    int nr_paper_white = 200;   // nits, 80..1000 (HDR pictures only; greyed out on SDR)
    // LOD Bias as the TOTAL on the game's textures (what the game brings plus what NeuralAlias adds).
    int lod_x100 = 100;         // its size in hundredths: 158 is shown as -1.58
    bool lod_can = true;        // false: the number sets itself here and cannot be picked
    std::string lod_word;       // "Applied", "Preparing" or empty
    // NVIDIA Reflex (More, RESPONSIVENESS): one live switch for every game.
    bool frame_pacer = false;
    bool reflex_offered = false; // Low Latency Frame Pacing: offered on every card
    int reflex = 1;              // 0 Off, 1 On
    std::string reflex_note;     // what times it in this game, or the measured delay
    std::vector<DebugItem> debug_capture;  // the Debug menu's two cards
    std::vector<DebugItem> debug_diagnose;
    std::string debug_note;     // one line: what the last capture or test is doing
};

// What the person asked for. Every member may be null (the harness leaves most of them out).
struct Actions {
    void (*loupe)(int action) = nullptr; // 0 Loupe on/off, 1 snapshot, 2 take a new pair, 3 Split screen on/off
    void (*set_enabled)(bool on) = nullptr;
    void (*set_level)(int index) = nullptr;
    void (*set_menu_edge)(int edge) = nullptr;
    void (*set_sharpness)(int percent) = nullptr; // called while dragging
    void (*commit)() = nullptr;                   // the drag ended: save
    void (*set_frame_generation)(int generated) = nullptr; // 0 Off, 1 x2, 2 x3
    void (*set_frame_gen_model)(int model) = nullptr;      // 2 Quality, 3 Fast
    void (*set_frame_gen_vsync)(bool on) = nullptr;
    void (*set_game_msaa)(bool on) = nullptr;
    void (*dismiss_msaa)() = nullptr;
    void (*set_dlss_model)(int model) = nullptr;           // 255 Automatic, 12 L, 13 M, 11 K, 10 J
    void (*set_jitter_r2)(bool r2) = nullptr;
    void (*set_neural_rendering)(bool on) = nullptr;
    void (*set_nr_model)(int model) = nullptr;            // 0 Fast, 1 Quality
    void (*set_upscaler)(int family) = nullptr;           // 0 DLSS, 1 FSR 3.1; called while the menu is out of sight
    void (*set_nr_style)(int index) = nullptr;            // 0-based
    void (*set_nr_strength)(int percent) = nullptr;       // called while dragging; commit() when the drag ends
    void (*set_nr_paper_white)(int nits) = nullptr;       // called while dragging; commit() when the drag ends
    void (*set_lod)(int x100) = nullptr;          // 158 = a total of -1.58
    void (*set_reflex)(int mode) = nullptr;       // Low Latency Frame Pacing: 0 Off, 1 On
    void (*debug)(int id) = nullptr;              // a Debug menu button was pressed
    void (*open_full_menu)() = nullptr;           // hand over to the earlier menu
    void (*close)() = nullptr;
};

} // namespace na::glass
