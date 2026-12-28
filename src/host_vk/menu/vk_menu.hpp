// The glass Home menu inside a Vulkan game: the DX11/DX12 menu's own document and behaviour
// (src/host_dx12/overlay/glass: menu.rml, glass_view, glass_model) drawn by glass_vk_renderer
// onto the picture the game presents. No RmlUi types here, so vk_layer.cpp stays plain Vulkan.
//
// Everything runs inside the layer's vkQueuePresentKHR, on the game's presenting thread, where
// the game itself guarantees nobody else uses that queue. The menu never waits for the GPU while
// the game plays: if no drawing slot is free a menu frame is skipped (and counted).
//
// Live: the power switch, the levels (DLAA, Quality, Performance), NeuralAlias Sharpening,
// DLSS Model, LOD Bias, NVIDIA Reflex and the Debug menu. Shown greyed out until built for Vulkan:
// Frame Generation, Neural Rendering, FSR 3.1, Loupe and Split screen.
#pragma once

#include "vk_api.hpp"

#include "host_dx12/overlay/glass/glass_model.hpp"

#include <cstddef>
#include <cstdint>

namespace na::vkmenu {

// What the layer gives the menu. All are called on the presenting thread.
struct Services {
    void (*log)(const char* line) = nullptr; // one line, no line ending
    bool (*dlaa_on)() = nullptr;             // the person's switch
    void (*set_dlaa_on)(bool on) = nullptr;
    int (*picture)() = nullptr;              // 0 nothing yet, 1 preparing, 2 DLAA is on the picture, 3 failed to start
    void (*set_menu_edge)(int edge) = nullptr;
    int (*sharpness)() = nullptr;            // NeuralAlias Sharpening, 0..100
    void (*set_sharpness)(int percent) = nullptr; // live, while the slider is dragged
    void (*save)() = nullptr;                // a choice was made (or a drag ended): keep it for the next run
    void (*fill)(na::glass::Snapshot& snapshot) = nullptr; // Reflex, LOD Bias and the Debug menu's rows
    void (*set_reflex)(int mode) = nullptr;  // 0 Off, 1 On, 2 On + Boost
    int (*debug)(int id) = nullptr;          // a Debug menu button; 1: take the menu out of view
    int (*dlss_model)() = nullptr;           // 255 Automatic, 11 K, 10 J
    void (*set_dlss_model)(int model) = nullptr;
    int (*paper_white)() = nullptr;
    void (*set_paper_white)(int nits) = nullptr;
    bool (*jitter_r2)() = nullptr;           // the jitter pattern: R2, or Halton
    void (*set_jitter_r2)(bool r2) = nullptr;
    void (*set_level)(int index) = nullptr;  // the menu's order: 0 DLAA, 1 Quality, 2 Performance
    void (*set_lod)(int x100) = nullptr;     // LOD Bias as a total: 158 = -1.58
};
void Configure(const Services& services);

void DeviceCreated(const Api& api);
void DeviceDestroyed(VkDevice device); // the device is idle

// `made` is what the swap chain was created with (after the layer's own changes). `readable`:
// its pictures can be copied from (frosted glass); otherwise the menu uses plain glass.
void SwapchainCreated(VkDevice device, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& made, bool readable, void* window);
void SwapchainDestroyed(VkDevice device, VkSwapchainKHR swapchain);

// Inside vkQueuePresentKHR, before the call goes down. True: the menu was drawn onto the first
// swap chain's picture, and the present must wait on `*wait` INSTEAD of the game's semaphores.
bool Present(VkDevice device, VkQueue queue, uint32_t queue_family, bool queue_draws, const VkPresentInfoKHR& present, VkSemaphore* wait);

// Report the downstream result before giving a capture credit as a shown picture.
void PresentComplete(VkDevice device, VkSwapchainKHR chain, uint32_t image, VkSemaphore ready, VkResult result);
// The Debug menu's "40 frames as shown": the next `frames` pictures the game shows, starting
// `delay_ms` from now (so the menu has gone), saved as <folder>/<prefix>-001 ... by a background thread.
void CaptureShown(uint32_t frames, uint32_t delay_ms, const char* folder_utf8, const char* prefix);
struct ShownState { uint32_t asked = 0, taken = 0, dropped = 0, left = 0, wait_ms = 0; };
ShownState CaptureShownState();

// Tests (NeuralAliasVk_MenuTest): 0 open/close (a), 1 pointer to (a, b) in picture pixels,
// 2 left button (a), 3 where is the element named in `text` ("#id", with a > 0 its a-th choice; or ".class",
// the a-th one counted from 0; answer written to `text`: "x y w h grey"), 4 state written to `text`, 5 save the next menu frame as the PPM
// file named in `text`, 6 what Ctrl+Delete+Home does. Returns 1 when done.
int Test(int what, int a, int b, char* text, size_t text_size);

} // namespace na::vkmenu
