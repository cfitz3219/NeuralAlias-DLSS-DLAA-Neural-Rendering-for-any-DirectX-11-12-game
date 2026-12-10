// Vulkan host: the "ears" for Vulkan games, as a Vulkan layer
// (VK_LAYER_NEURALALIAS_host). The Vulkan twin of src/host_dx12/native11: the same
// game-agnostic frame model (host_dx12/native11/frame_model.hpp) and camera pick
// (host_dx12/native11/camera_pick.hpp), fed from what the game records into its command
// buffers, and DLSS recorded into the game's own command buffer, right before
// the game first reads the finished scene colour (the tonemap or post pass).
//
// Why DLSS runs inside the game here (and not in the DX12 helper as for DX11):
// a Vulkan game records the scene and the tonemap into the same command
// buffer, so there is no point between them where another process could take
// the picture and give it back. NGX Vulkan is called with the next layer's
// function pointers, inside the same command buffer, like the DX11 in-process
// backend (src/bridge/dx11_dlss_inproc.cpp).
//
// Nothing here knows any game. Off unless [vulkan] enabled=1 in
// NeuralAliasHost.ini beside the game's exe (or the file named by the
// NEURALALIAS_VK_INI environment variable). Every run writes a log
// (%LOCALAPPDATA%\NeuralAlias\vulkan\NeuralAliasVulkan-<pid>.log by default).
//
// First stage: DLAA (render size = screen size), jitter behind jitter=1.
#pragma once

#include <cstdint>

#if defined(_WIN32)
#define NA_VK_EXPORT extern "C" __declspec(dllexport)
#else
#define NA_VK_EXPORT extern "C" __attribute__((visibility("default")))
#endif

// What the layer has seen and done (tests read it through NeuralAliasVk_GetStats).
struct NaVkStats {
    uint32_t size;                 // sizeof(NaVkStats), set by the caller
    uint32_t active;               // the ini turned the layer on for this process
    uint32_t selected, camera;     // scene depth/colour chosen; camera found
    uint64_t frames, recorded_inserts, delivered, refused, no_camera, failed;
    uint64_t motion_dispatches, jitter_writes, samplers_biased, submits;
    uint64_t missed, contradictions, tag_not_unique;
    uint64_t jitter_mismatch;      // insertions whose told jitter the scene did not get (should stay 0)
    uint32_t last_draws, last_scene_draws;
    uint32_t color_w, color_h, color_format, depth_format;
    uint64_t camera_offset;        // byte offset of the ViewProjection in its block
    uint32_t depth_reversed, y_down;
    uint32_t dlss_built;           // built with the NGX library
    float jitter_x, jitter_y;      // the last delivered frame's jitter, render pixels (+X right, +Y down)
    char reason[192];
    char log_path[260];
    uint64_t user_off;             // frames where the DLSS spot was found while the person had DLAA switched off (nothing recorded)
    uint64_t sharpened;            // frames NeuralAlias Sharpening was recorded on
    uint32_t sharpness;            // the slider, 0..100, as the last frame used it
    uint64_t upscaled;             // frames DLSS was given the world drawn small
    uint32_t render_w, render_h;   // the size of the picture DLSS was last given
    uint32_t level, level_shown;   // the level asked for and the one on screen: 0 DLAA, 1 Quality, 2 Performance (3, Balanced, is not offered)
    uint32_t method_shown;         // 0 full size, 1 the world drawn small, 2 the shaders
    uint32_t world_hold;           // why the world is not drawn small right now (0: nothing holds it)
    uint64_t fold_draws; // scene draws shaded in blocks (the shaders method)
    uint64_t world_small_passes, world_restores, world_seeds; // of the game's passes sent to the small pictures; stretches back; fills
    uint64_t vpj_draws, vpj_still; // scene draws that carried the jitter through their viewports, and that could not
    int32_t lod_total_x100;        // LOD Bias in force, as a total (158 = -1.58)
    uint64_t lod_twins, lod_swaps, lod_shadows, lod_left; // samplers remade for a new total; texture bindings given them; sets copied; left as made
};

// Copies the current stats; returns 1 when `out->size` matched.
NA_VK_EXPORT int NeuralAliasVk_GetStats(NaVkStats* out);

// Tests drive the in-game menu through this (src/host_vk/menu/vk_menu.hpp, Test).
NA_VK_EXPORT int NeuralAliasVk_MenuTest(int what, int a, int b, char* text, uint32_t text_size);
