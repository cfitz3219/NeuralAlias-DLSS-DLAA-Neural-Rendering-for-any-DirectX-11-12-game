// The glass Home menu inside the game: RmlUi, the menu document and the Direct3D 12 drawing put
// together behind a small interface with no RmlUi types in it, so overlay.cpp stays as it is.
// Everything here runs on the thread that presents, under the overlay's lock.
#pragma once

#include "glass_model.hpp"

#include <d3d12.h>

#include <cstddef>
#include <cstdint>

namespace na::glass {

struct MenuHost {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* upload_queue = nullptr; // the overlay's private queue for texture uploads
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t slots = 0;
    bool (*alloc_srv)(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) = nullptr;
    void (*free_srv)(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE gpu) = nullptr;
    void (*log)(const char* text) = nullptr; // one line, no line ending
};

struct MenuInput {
    bool just_opened = false;
    bool have_mouse = false;
    float mouse_x = 0, mouse_y = 0; // client pixels
    bool draw_pointer = false;      // the system pointer is hidden: the menu draws its own
    bool buttons[3] = {};           // left, right, middle; held now
    float wheel = 0;                // notches since the last frame, up positive
    bool escape = false;            // Escape went down since the last frame
    uint32_t pad = 0;               // PadBit values held now
    bool frost = false;             // the game's picture will be given to Draw: use the frosted look
};

// The game's picture for the frosted glass and the colours that follow the game. `source` has the
// render target's size. `state` is the state it is in when Draw is called; COMMON means a shared
// picture that is read with no state change. `target_rtv` is the menu's render target.
struct MenuBackdrop {
    ID3D12Resource* source = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    D3D12_CPU_DESCRIPTOR_HANDLE target_rtv{};
};

struct MenuStats {
    uint64_t frames = 0;           // menu frames drawn
    uint32_t draws = 0, triangles = 0, upload_bytes = 0, textures = 0, waiting = 0; // last frame
    uint64_t texture_uploads = 0, failures = 0;
    float update_ms = 0, record_ms = 0;         // last frame, processor time on the presenting thread
    float update_ms_avg = 0, record_ms_avg = 0; // smoothed
    float update_ms_max = 0, record_ms_max = 0; // since the menu was opened
    bool frost = false;            // last frame: frosted glass drawn
    uint32_t frost_w = 0, frost_h = 0;
    const char* frost_why = "";
    uint32_t screen = 0;           // last frame: 0 SDR, 1 HDR10, 2 scRGB
    float screen_white = 0;        // nits: the menu's white on an HDR screen
    bool tint = false;             // colours follow the game's picture
    float game_hue = 0;
    float hue_strength = 0;        // how colourful the game's picture is
    float bar_mean = 0, bar_spread = 0; // the picture behind the bar; spread 0: one flat colour
};

// Starts RmlUi, loads Poise and the menu document. `error` receives plain words on failure.
bool Start(const MenuHost& host, char* error, size_t error_size);
bool Started();
// Both only when no menu draw is in flight.
void Stop();
bool Reconfigure(DXGI_FORMAT format, uint32_t slots);

// How the screen reads the render target: 0 SDR, 1 HDR10 (PQ), 2 scRGB (na::color::Encoding's values),
// and the brightness in nits the menu's white takes on an HDR screen. Without this an HDR screen
// shows the menu dark and grey. Call before Draw whenever it may have changed.
void SetScreen(uint32_t encoding, float white_nits);

// One menu frame is Update, then Draw. Update takes the input, runs the clicks (Actions are called
// from here) and lays the menu out for a client area of layout_w x layout_h. `scale` is the menu
// scale (1 = designed size on a 1080-line screen).
void Update(const MenuInput& input, const Snapshot& snapshot, const Actions& actions, float layout_w, float layout_h, float scale);
// A short message while the menu is closed, in place of the menu (Draw then draws only the message): no input, no
// pointer, faded by `alpha` (0..1). The next Update brings the menu back. False: nothing to draw.
bool UpdateNotice(const char* text, float alpha, float layout_w, float layout_h, float scale);
// Records the menu into `list`, whose render target, descriptor heap and RENDER_TARGET state the
// caller has set. `all_draws_complete`: every earlier menu draw has finished on the GPU.
bool Draw(ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t target_w, uint32_t target_h, bool all_draws_complete,
          const MenuBackdrop* backdrop = nullptr);
// Nothing in the menu is moving and no pointer is held (tests).
bool Settled();
bool PointerOverDock();
MenuStats Stats();
// Tests: from the first call on, the menu's animations follow this clock instead of real time.
void AdvanceClockForTests(double seconds);

} // namespace na::glass
