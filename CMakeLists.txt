cmake_minimum_required(VERSION 3.25)
project(NeuralAliasAbundance VERSION 0.2.0 LANGUAGES CXX)
#  - Every NVIDIA SDK is OPTIONAL: missing SDK = that feature compiled out, build
#    stays green. SDK locations: -DNA_SDK_ROOT=<folder> (default:
#    %USERPROFILE%\Documents\NeuralAliasAbundance-SDKs, or $ENV{NA_SDK_ROOT}).
#  - Non-Windows builds get the portable core, the installer core and the Vulkan layer.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()
option(NA_BUILD_TESTS "Build the automatic tests (tests/README.md); they add no file to the program" ON)

add_library(abundance_options INTERFACE)
target_include_directories(abundance_options INTERFACE src)
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  # The program is optimised as a whole (/GL, /LTCG). The watching code is split over many files, and small functions asked
  # at every draw sit in another file than the hook that asks: compiled file by file they can't be inlined. Measured at
  # 11,200 draws a picture (2026-12-27): 0.17 ms a picture on DX11, 0.15 on DX12.
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  target_compile_options(abundance_options INTERFACE /W4 /WX /permissive- /utf-8)
  # A failed call is never answered with a bare no: its place and code reach the log (diag/failure_trace.hpp).
  target_compile_options(abundance_options INTERFACE $<$<COMPILE_LANGUAGE:CXX>:/FI${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/diag/failure_trace.hpp>)
  target_compile_definitions(abundance_options INTERFACE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
else()
  target_compile_options(abundance_options INTERFACE -Wall -Wextra -Werror -pedantic)
endif()

# ---------------------------------------------------------------- portable core
add_library(abundance_core STATIC
  src/core/frame_contract.cpp
  src/core/motion_arbiter.cpp)
target_link_libraries(abundance_core PUBLIC abundance_options)

# Compressed recordings (core/capture_codec.hpp) back to the raw files older tools read, and old raw ones into compressed.
add_executable(na_recordings tools/recordings.cpp src/host_dx12/capture/picture_file.cpp)
target_link_libraries(na_recordings PRIVATE abundance_options)
if(WIN32)
  target_link_libraries(na_recordings PRIVATE ole32 oleaut32 windowscodecs)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(na_recordings PRIVATE Threads::Threads)
endif()

# Non-Windows builds stop here; the DX11/DX12 host needs Windows.
if(NOT WIN32)
  add_subdirectory(installer) # the desktop installer's portable half
  if(NA_BUILD_TESTS)
    add_subdirectory(tests)   # automatic tests for the portable parts (tests/README.md)
  endif()
  include(src/host_vk/host_vk.cmake)                         # Vulkan layer (portable; off unless a game's ini turns it on)
  message(STATUS "Non-Windows: portable core + the Vulkan layer (DX12 host needs Windows/MSVC x64)")
  return()
endif()

# 32-bit games (a 32-bit copy of the in-game half beside a 64-bit DLAA companion) are being
# brought up: NA_ALLOW_X86 lets a Win32 configure through so CI can list what does not build yet.
option(NA_ALLOW_X86 "Allow a 32-bit (Win32) configure of the host while 32-bit support is brought up" OFF)
if(NOT MSVC OR (NOT CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT NA_ALLOW_X86))
  message(FATAL_ERROR "The DX12 host requires MSVC and x64.")
endif()
enable_language(C RC)

# ------------------------------------------------------------ SDK discovery
# All optional. Never vendored (license): NGX/DLSS SDK, Optical Flow SDK, pclstats.
if(NOT NA_SDK_ROOT)
  if(DEFINED ENV{NA_SDK_ROOT} AND EXISTS "$ENV{NA_SDK_ROOT}")
    set(NA_SDK_ROOT "$ENV{NA_SDK_ROOT}")
  else()
    foreach(cand
        "$ENV{USERPROFILE}/Documents/NeuralAliasAbundance-SDKs")
      if(EXISTS "${cand}")
        set(NA_SDK_ROOT "${cand}")
        break()
      endif()
    endforeach()
  endif()
endif()
set(NA_SDK_ROOT "${NA_SDK_ROOT}" CACHE PATH "Folder holding the local NVIDIA SDKs (see third_party/README.md)")
# The NVIDIA SDKs ship 64-bit libraries only. A 32-bit build is the in-game half for a 32-bit
# game: it never links them (DLAA for it runs in the 64-bit companion), whatever is on disk.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  set(NA_SDK_ROOT "" CACHE PATH "" FORCE)
  set(NA_SDK_ROOT "") # the folder search above sets the plain variable, which would win over the cache
  foreach(v NA_NGX_SDK_INCLUDE NA_NVOF_INCLUDE NA_PCL_INCLUDE NA_NGX_LIB NA_DLSS_DLL NA_XESS_INCLUDE)
    unset(${v} CACHE)
    unset(${v})
  endforeach()
endif()

set(NA_NGX_SDK_INCLUDE "" CACHE PATH "NVIDIA NGX/DLSS SDK include dir (nvsdk_ngx.h)")
if(NOT NA_NGX_SDK_INCLUDE AND EXISTS "${NA_SDK_ROOT}/nvidia-dlss-sdk/include/nvsdk_ngx.h")
  set(NA_NGX_SDK_INCLUDE "${NA_SDK_ROOT}/nvidia-dlss-sdk/include")
endif()
set(NA_NVOF_INCLUDE "" CACHE PATH "NVIDIA Optical Flow SDK interface dir (nvOpticalFlowD3D12.h)")
if(NOT NA_NVOF_INCLUDE AND EXISTS "${NA_SDK_ROOT}/optical-flow/nvOpticalFlowD3D12.h")
  set(NA_NVOF_INCLUDE "${NA_SDK_ROOT}/optical-flow")
endif()
set(NA_PCL_INCLUDE "" CACHE PATH "Reflex PCL stats dir (pclstats.h)")
if(NOT NA_PCL_INCLUDE AND EXISTS "${NA_SDK_ROOT}/pclstats/pclstats.h")
  set(NA_PCL_INCLUDE "${NA_SDK_ROOT}/pclstats")
endif()
set(NA_HAVE_NGX_SDK OFF)
set(NA_HAVE_NVOF OFF)
set(NA_HAVE_PCL_STATS OFF)
if(EXISTS "${NA_NGX_SDK_INCLUDE}/nvsdk_ngx.h")
  set(NA_HAVE_NGX_SDK ON)
endif()
if(EXISTS "${NA_NVOF_INCLUDE}/nvOpticalFlowD3D12.h")
  set(NA_HAVE_NVOF ON)
endif()
if(EXISTS "${NA_PCL_INCLUDE}/pclstats.h")
  set(NA_HAVE_PCL_STATS ON)
endif()
message(STATUS "NeuralAlias SDKs: root='${NA_SDK_ROOT}'  NGX/DLSS=${NA_HAVE_NGX_SDK}  OpticalFlow=${NA_HAVE_NVOF}  PCL/Reflex=${NA_HAVE_PCL_STATS}  NVAPI=vendored(MIT)")

# ------------------------------------------------------------- third party
# Pins and licenses: third_party/README.md. Own flags: not our /W4 /WX.
add_library(minhook STATIC
  third_party/minhook/src/buffer.c
  third_party/minhook/src/hook.c
  third_party/minhook/src/trampoline.c
  third_party/minhook/src/hde/hde64.c
  third_party/minhook/src/hde/hde32.c) # each file is empty on the other architecture
# The x64 code readers (scale/native_locator.hpp, adapters/tsushima/locator.hpp) parse x64
# instruction bytes with hde64 whatever the host is built for.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  target_sources(minhook PRIVATE src/host_dx12/hooking/hde64_any_host.c)
endif()
target_include_directories(minhook PUBLIC third_party/minhook/include)
target_compile_definitions(minhook PRIVATE WIN32_LEAN_AND_MEAN)

add_library(imgui STATIC
  third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
  third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
  third_party/imgui/backends/imgui_impl_win32.cpp
  third_party/imgui/backends/imgui_impl_dx12.cpp)
target_include_directories(imgui PUBLIC third_party/imgui third_party/imgui/backends)
target_compile_definitions(imgui PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX IMGUI_DISABLE_OBSOLETE_FUNCTIONS
  IMGUI_IMPL_WIN32_DISABLE_GAMEPAD) # the overlay feeds gamepad via its XInput hook
target_compile_options(imgui PRIVATE /W3)
target_link_libraries(imgui PUBLIC d3d12 dxgi d3dcompiler)

# The glass Home menu (hidden switch, [overlay] menu=glass): RmlUi + FreeType, pinned in cmake/rmlui.cmake.
include(cmake/rmlui.cmake)
add_library(host_glass STATIC
  src/host_dx12/overlay/glass/glass_view.cpp
  src/host_dx12/overlay/glass/glass_renderer.cpp
  src/host_dx12/overlay/glass/glass_menu.cpp
  src/core/gamepad/pad_reader_win.cpp) # every controller, for the menu (DX11 and DX12; Vulkan builds its own copy)
get_target_property(NA_RMLUI_INCLUDES rmlui_core INTERFACE_INCLUDE_DIRECTORIES)
target_include_directories(host_glass SYSTEM PRIVATE ${NA_RMLUI_INCLUDES}) # their headers are not held to our /W4 /WX
target_link_libraries(host_glass PUBLIC abundance_options PRIVATE RmlUi::Core d3d12 dxgi d3dcompiler)

add_library(nvapi_headers INTERFACE) # MIT (github.com/NVIDIA/nvapi); runtime is the driver's nvapi64.dll
target_include_directories(nvapi_headers SYSTEM INTERFACE third_party/nvapi)

# ------------------------------------------------------ host building blocks
# Small libraries kept separate because tests link them in isolation.
add_library(host_hooking STATIC
  src/host_dx12/hooking/vtable_hook.cpp
  src/host_dx12/hooking/variant_registry.cpp)
target_link_libraries(host_hooking PUBLIC abundance_options d3d12 PRIVATE minhook)
# Microsoft Detours (MIT, v4.0.1, unmodified; third_party/detours): opt-in hooking engine
# ([hooking] engine=detours). Vendor code, built without our /W4 /WX. MSVC only.
if(MSVC)
  add_library(detours STATIC
    third_party/detours/src/detours.cpp third_party/detours/src/modules.cpp third_party/detours/src/disasm.cpp
    third_party/detours/src/image.cpp third_party/detours/src/creatwth.cpp third_party/detours/src/disolx86.cpp
    third_party/detours/src/disolx64.cpp third_party/detours/src/disolia64.cpp third_party/detours/src/disolarm.cpp
    third_party/detours/src/disolarm64.cpp)
  target_include_directories(detours SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/detours/src")
  target_compile_definitions(detours PRIVATE WIN32_LEAN_AND_MEAN)
  target_link_libraries(host_hooking PRIVATE detours)
  target_compile_definitions(host_hooking PRIVATE NA_HAVE_DETOURS)
endif()
# P4-4 render-small S1/S2: game-facing window size and input mapping.
add_subdirectory(src/host_dx12/native_present)
# P4-4 slider route: read-time render-scale substitution (installed by host_boot on request).
add_library(host_scale STATIC src/host_dx12/scale/settings_read_hook.cpp src/host_dx12/scale/live_driver.cpp
  src/host_dx12/scale/native_control.cpp)
target_link_libraries(host_scale PUBLIC abundance_options host_hooking)

add_library(host_observe STATIC src/host_dx12/host_observe.cpp)
target_link_libraries(host_observe PUBLIC abundance_options)

# Repeating one of the game's draws at another picture size (interface pictures), and the scene depth without our jitter.
add_library(host_scene_scale STATIC src/host_dx12/scale/extent_scale.cpp
  src/host_dx12/scale/depth_unjitter.cpp src/host_dx12/scale/gpu_constants.cpp)
target_link_libraries(host_scene_scale PUBLIC abundance_options d3d12 d3dcompiler)

# C8a: H1 observation producers (device/queue hooks emitting ABI events).
add_library(host_observe_producers STATIC
  src/host_dx12/observe/producers.cpp
  src/host_dx12/observe/producers_samplers.cpp
  src/host_dx12/observe/producers_jitter.cpp
  src/host_dx12/observe/producers_replay.cpp
  src/host_dx12/observe/producers_centred.cpp
  src/host_dx12/observe/producers_lists.cpp
  src/host_dx12/observe/producers_samples.cpp
  src/host_dx12/observe/producers_answers.cpp
  src/host_dx12/observe/d3d12_slots_check.cpp)
target_sources(host_observe_producers PRIVATE src/host_dx12/observe/shader_dimensions.cpp
  src/host_dx12/observe/pipelines_ahead.cpp)
target_link_libraries(host_observe_producers PUBLIC abundance_options host_observe host_hooking host_native_present d3d12 d3dcompiler)

# Plan B1 (native DX11 route): D3D11 input provider. Isolated and inactive:
# nothing installs it until the B2 handoff lands; built so CI compiles it.
add_library(host_native11 STATIC src/host_dx12/native11/provider.cpp
            src/host_dx12/native11/provider_camera.cpp src/host_dx12/native11/provider_taa.cpp
            src/host_dx12/native11/provider_fire.cpp src/host_dx12/native11/provider_jitter.cpp
            src/host_dx12/native11/provider_painter.cpp src/host_dx12/native11/provider_screen.cpp
            src/host_dx12/native11/provider_world.cpp src/host_dx12/native11/samplers.cpp
            src/host_dx12/native11/textures.cpp src/host_dx12/native11/proxy_views.cpp src/host_dx12/native11/hud_free.cpp src/host_dx12/native11/coarse11.cpp src/host_dx12/native11/centred_samples.cpp src/host_dx12/native11/texture_loader.cpp src/host_dx12/native11/depth_reads.cpp
            src/host_dx12/native11/draw_replay.cpp src/host_dx12/native11/world_raster.cpp)
target_link_libraries(host_native11 PUBLIC abundance_options host_hooking host_native_present host_native_d3d11_shared d3d11 dxgi PRIVATE d3dcompiler nvapi_headers host_background)

add_library(host_settings STATIC src/host_dx12/settings.cpp)
target_link_libraries(host_settings PUBLIC abundance_options PRIVATE shell32 ole32)

add_library(host_capture STATIC src/host_dx12/capture/frame_capture.cpp src/host_dx12/capture/j2_capture.cpp src/host_dx12/capture/capture_session.cpp src/host_dx12/capture/picture_file.cpp
  src/host_dx12/capture/referee_gpu.cpp src/host_dx12/capture/referee_route_a.cpp)
target_link_libraries(host_capture PUBLIC abundance_options d3d12 dxgi PRIVATE host_settings d3dcompiler shell32 ole32 oleaut32 windowscodecs)
target_link_libraries(host_native11 PRIVATE host_capture)
include(cmake/referee_shaders.cmake)

add_library(core_gpu STATIC src/core/motion_arbiter_gpu.cpp src/core/camera_fit_gpu.cpp src/core/jitter_probe_gpu.cpp)
target_link_libraries(core_gpu PUBLIC abundance_core d3d12 d3dcompiler)

# Optical flow: real wrapper when the SDK headers exist, otherwise a stub that
# reports "not available" so live_flow latches off with a reason.
if(NA_HAVE_NVOF)
  add_library(host_nvof STATIC src/host_dx12/nvof/flow_expand.cpp src/host_dx12/nvof/nvof_flow.cpp)
  target_include_directories(host_nvof SYSTEM PRIVATE "${NA_NVOF_INCLUDE}")
  target_compile_definitions(host_nvof PUBLIC NA_HAVE_NVOF)
else()
  add_library(host_nvof STATIC src/host_dx12/nvof/flow_expand.cpp src/host_dx12/nvof/nvof_flow_stub.cpp)
endif()
target_link_libraries(host_nvof PUBLIC abundance_options d3d12 d3dcompiler)

# P4-0c: AMD FidelityFX optical flow (compute; inline route and NVOFA fallback). Shaders are
# compiled by DXC at build time (cmake/ffx_flow_shaders.cmake); without DXC it is a stub.
include(cmake/ffx_flow_shaders.cmake)
include(cmake/nvrhi.cmake)
add_library(host_ffx_flow STATIC src/host_dx12/ffx_flow/ffx_flow_shaders.cpp src/host_dx12/ffx_flow/ffx_flow.cpp)
target_link_libraries(host_ffx_flow PUBLIC abundance_options d3d12)
if(NA_HAVE_FFX_FLOW)
  target_compile_definitions(host_ffx_flow PUBLIC NA_HAVE_FFX_FLOW)
  target_include_directories(host_ffx_flow PRIVATE "${CMAKE_BINARY_DIR}/generated/ffx_flow")
  add_dependencies(host_ffx_flow ffx_flow_shaders)
endif()

# The motion programs (src/host_dx12/j2/flow_shaders.hpp) are compiled here, when the program is
# built, by a small tool, and used as bytes (flow_shader_entries.hpp says why: 2 to 6 s of every
# first-time set-up went into compiling them while a game ran). The result stays in the build folder.
add_executable(na_flow_shader_gen tools/flow_shader_gen.cpp)
target_link_libraries(na_flow_shader_gen PRIVATE abundance_options d3dcompiler)
set(NA_FLOW_BUILT "${CMAKE_BINARY_DIR}/generated/j2_flow/flow_programs_built.inc")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/j2_flow")
add_custom_command(OUTPUT "${NA_FLOW_BUILT}"
  COMMAND na_flow_shader_gen "${NA_FLOW_BUILT}"
  DEPENDS na_flow_shader_gen "${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/j2/flow_shaders.hpp"
          "${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/j2/flow_shader_entries.hpp"
  COMMENT "Compiling the motion programs (flow_shaders.hpp)"
  VERBATIM)
add_custom_target(flow_programs_built DEPENDS "${NA_FLOW_BUILT}")

# Compile sharpening variants outside the game.
add_executable(na_sharpen_shader_gen tools/sharpen_shader_gen.cpp)
target_link_libraries(na_sharpen_shader_gen PRIVATE abundance_options d3dcompiler)
set(NA_SHARPEN_DIR "${CMAKE_BINARY_DIR}/generated/j2_sharpen")
set(NA_SHARPEN_BUILT "${NA_SHARPEN_DIR}/sharpen_programs_built.inc")
add_custom_command(OUTPUT "${NA_SHARPEN_BUILT}"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${NA_SHARPEN_DIR}"
  COMMAND na_sharpen_shader_gen "${NA_SHARPEN_BUILT}"
  DEPENDS na_sharpen_shader_gen
          "${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/j2/sharpen_edge_shader.inc"
  COMMENT "Compiling sharpening shaders"
  VERBATIM)
add_custom_target(sharpen_programs_built DEPENDS "${NA_SHARPEN_BUILT}")

# ---------------------------------------------------------------- host_dx12
# The in-game host. These modules reference each other freely (overlay <->
# ngx_observe <-> nr/fg/motion <-> latency <-> tlou1), so they form one library.
set(NA_GAME_ADAPTER_LIB "" CACHE STRING "CMake target implementing game_adapter.h; empty = host stub (no adapter)")
add_library(host_dx12 STATIC
  src/providers/discovery/upscaler_menu.cpp
  src/host_dx12/ngx_observe/ngx_observe.cpp
  src/host_dx12/ngx_observe/gpu_timing.cpp
  src/host_dx12/overlay/overlay.cpp
  src/host_dx12/overlay/looking_glass.cpp
  src/host_dx12/overlay/looking_glass_png.cpp
  src/host_dx12/overlay/usage_sampler.cpp
  src/host_dx12/overlay/window_stretch.cpp
  src/host_dx12/overlay/dlss_debug.cpp
  src/host_dx12/overlay/menu.cpp
  src/host_dx12/overlay/route_a_panel.cpp
  src/host_dx12/overlay/glass/glass_bridge.cpp
  src/host_dx12/overlay/presenter.cpp
  src/host_dx12/overlay/freeze_watchdog.cpp
  src/host_dx12/fg/camera.cpp
  src/host_dx12/fg/frame_gen.cpp
  src/host_dx12/fg/hud_paste.cpp
  src/host_dx12/fg/hud_move.cpp
  src/host_dx12/fg/hdr10.cpp
  src/host_dx12/fg/steady_pass.cpp
  src/host_dx12/fg/motion_prep.cpp
  src/host_dx12/fg/preset_profile.cpp
  src/host_dx12/nr/nr_pass.cpp
  src/host_dx12/nr/fg_composition.cpp
  src/host_dx12/nr/fg_color.cpp
  src/host_dx12/nr/sl_consumer.cpp
  src/host_dx12/nr/native_fg.cpp
  src/host_dx12/capture/scene_blend12.cpp
  src/host_dx12/nr/fg_states.cpp
  src/host_dx12/j2/live_dlaa.cpp
  src/host_dx12/j2/live_dlaa_trace.cpp
  src/host_dx12/j2/live_dlaa_camera.cpp
  src/host_dx12/j2/live_dlaa_taa.cpp
  src/host_dx12/j2/live_dlaa_present.cpp
  src/host_dx12/j2/live_dlaa_record.cpp
  src/host_dx12/j2/live_dlaa_hooks.cpp
  src/host_dx12/j2/live_dlaa_hud.cpp
  src/host_dx12/fold/fold_pass.cpp
  src/host_dx12/j2/projection_window.cpp
  src/host_dx12/j2/j2_flow.cpp
  src/host_dx12/j2/compute_flow.cpp
  src/host_dx12/j2/game_motion.cpp
  src/host_dx12/j2/replay_motion.cpp
  src/host_dx12/j2/depth_reads.cpp
  src/host_dx12/j2/sharpen_pipeline.cpp
  src/host_dx12/j2/nis_scaler.cpp
  src/host_dx12/j2/native_hud.cpp
  src/host_dx12/j2/hud_unblend.cpp
  src/host_dx12/j2/hud_picture.cpp
  src/host_dx12/scale/scoped_bindings.cpp
  src/host_dx12/motion/live_flow.cpp
  src/host_dx12/latency/nvidia_latency.cpp
  src/host_dx12/latency/pcl_stats.cpp
  src/host_dx12/adapters/tlou1/apply.cpp
  src/host_dx12/adapters/tsushima/apply.cpp
  src/host_dx12/adapters/unreal/cvar_probe.cpp
  src/host_dx12/sl_boundary/sl_boundary.cpp
  src/host_dx12/sl_boundary/sl_dlss_mode.cpp
  src/host_dx12/adapters/unreal/screen_percentage.cpp
  src/host_dx12/adapters/mode_control.cpp
  src/host_dx12/adapters/tlou1/timing.cpp
  src/host_dx12/host_boot/host_boot.cpp
  src/host_dx12/gpu/card_listing.cpp
  src/host_dx12/on12/d3d11_on12.cpp
  src/host_dx12/host_boot/session.cpp
  src/host_dx12/diag/crash_note.cpp)
target_include_directories(host_dx12 PRIVATE "${CMAKE_BINARY_DIR}/generated/j2_flow")
target_include_directories(host_dx12 PRIVATE "${NA_SHARPEN_DIR}")
add_dependencies(host_dx12 flow_programs_built sharpen_programs_built)
if(NA_GAME_ADAPTER_LIB STREQUAL "na_discovery_diagnostics" AND NOT TARGET na_discovery_diagnostics)
  add_library(na_discovery_diagnostics STATIC src/providers/discovery/diagnostic_adapter.cpp)
  target_link_libraries(na_discovery_diagnostics PUBLIC abundance_options host_observe_producers host_settings)
endif()
if(NA_GAME_ADAPTER_LIB)
  target_link_libraries(host_dx12 PUBLIC "${NA_GAME_ADAPTER_LIB}")
  message(STATUS "Game adapter: ${NA_GAME_ADAPTER_LIB}")
else()
  target_sources(host_dx12 PRIVATE src/host_dx12/host_boot/adapter_stub.cpp)
  message(STATUS "Game adapter: none (host stub)")
endif()
# NVIDIA Image Scaling (MIT, vendored): spatial scaler for native picture/HUD paths.

include(cmake/taskflow.cmake)
add_library(host_background STATIC src/host_dx12/background/work.cpp)
set_target_properties(host_background PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_link_libraries(host_background PUBLIC abundance_options host_observe_producers PRIVATE na_taskflow_headers)
target_link_libraries(host_capture PRIVATE host_background)

add_library(host_gpu_memory STATIC src/host_dx12/gpu/mem_alloc.cpp)
target_link_libraries(host_gpu_memory PUBLIC abundance_options host_observe_producers d3d12ma d3d12 dxgi)
add_library(host_gpu_services STATIC src/host_dx12/gpu/services.cpp)
target_link_libraries(host_gpu_services PUBLIC abundance_options host_settings host_observe_producers host_gpu_memory d3d12)
if(NA_HAVE_NVRHI)
  target_compile_definitions(host_gpu_services PUBLIC NA_HAVE_NVRHI)
  target_link_libraries(host_gpu_services PRIVATE nvrhi nvrhi_d3d12)
endif()
target_link_libraries(host_dx12 PUBLIC host_gpu_services host_background)
add_subdirectory(src/host_dx12/native_d3d11)
target_sources(host_dx12 PRIVATE src/host_dx12/native_d3d11/live_dlaa.cpp)
target_link_libraries(host_dx12 PUBLIC host_native_d3d11_shared host_native11)
target_include_directories(host_dx12 SYSTEM PRIVATE third_party/nis)
target_link_libraries(host_dx12
  PUBLIC abundance_options d3d12ma host_glass host_hooking host_native_present host_scale host_settings host_capture host_nvof host_ffx_flow core_gpu imgui nvapi_headers host_dlss host_upscalers host_observe_producers host_scene_scale
         d3d12 dxgi d3dcompiler user32 gdi32 shell32 ole32 windowscodecs bcrypt dbghelp winmm)
if(NA_HAVE_NGX_SDK)
  target_compile_definitions(host_dx12 PUBLIC NA_HAVE_NGX_SDK)
  target_include_directories(host_dx12 SYSTEM PUBLIC "${NA_NGX_SDK_INCLUDE}")
endif()
if(NA_HAVE_PCL_STATS)
  target_compile_definitions(host_dx12 PRIVATE NA_HAVE_PCL_STATS)
  target_include_directories(host_dx12 SYSTEM PRIVATE "${NA_PCL_INCLUDE}")
endif()

# ---------------------------------------------------------------- host_dlss
# C6: generic DLSS Super Resolution / DLAA backend. Game-independent; needs
# the NGX SDK headers to do anything (stub otherwise). Our OWN NGX instance
# additionally needs the NGX static library from the local SDK folder (never
# committed; the public-headers CI job has none, so it builds Attach-only).
set(NA_NGX_LIB "" CACHE FILEPATH "NVIDIA NGX static library (nvsdk_ngx_s.lib, /MT)")
if(NOT NA_NGX_LIB AND EXISTS "${NA_SDK_ROOT}/nvidia-dlss-sdk/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
  set(NA_NGX_LIB "${NA_SDK_ROOT}/nvidia-dlss-sdk/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
endif()
set(NA_NGX_LIB_DEBUG "${NA_SDK_ROOT}/nvidia-dlss-sdk/lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib")
set(NA_DLSS_DLL "" CACHE FILEPATH "nvngx_dlss.dll copied beside DLSS executables (tests)")
if(NOT NA_DLSS_DLL AND EXISTS "${NA_SDK_ROOT}/nvidia-dlss-sdk/lib/Windows_x86_64/rel/nvngx_dlss.dll")
  set(NA_DLSS_DLL "${NA_SDK_ROOT}/nvidia-dlss-sdk/lib/Windows_x86_64/rel/nvngx_dlss.dll")
endif()
set(NA_HAVE_NGX_LIB OFF)
if(NA_HAVE_NGX_SDK AND NA_NGX_LIB AND EXISTS "${NA_NGX_LIB}")
  set(NA_HAVE_NGX_LIB ON)
endif()
# DRED report (Windows' device-removed diagnostics; diag/dred.hpp). Its own library: the
# DLSS backend and the host both report a removal.
# AMD D3D12 Memory Allocator (MIT, v3.0.1, unmodified; third_party/d3d12ma): vendor code,
# built without our /W4 /WX. Used through gpu/mem_alloc.hpp.
add_library(d3d12ma STATIC third_party/d3d12ma/src/D3D12MemAlloc.cpp)
target_include_directories(d3d12ma SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/d3d12ma/include")
target_link_libraries(d3d12ma PUBLIC d3d12 dxgi)
# AMD FidelityFX Breadcrumbs (MIT, FidelityFX SDK v1.1.4, unmodified; third_party/ffx-breadcrumbs):
# vendor code, built without our /W4 /WX. Our own DX12 backend is in diag/gpu_breadcrumbs.cpp.
add_library(ffx_breadcrumbs STATIC
  third_party/ffx-breadcrumbs/src/components/breadcrumbs/ffx_breadcrumbs.cpp
  third_party/ffx-breadcrumbs/src/shared/ffx_breadcrumbs_list.cpp
  third_party/ffx-breadcrumbs/src/shared/ffx_object_management.cpp
  third_party/ffx-breadcrumbs/src/shared/ffx_assert.cpp
  third_party/ffx-breadcrumbs/src/shared/ffx_message.cpp)
target_include_directories(ffx_breadcrumbs SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-breadcrumbs/include"
                           PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-breadcrumbs/src/shared")
target_compile_definitions(ffx_breadcrumbs PRIVATE UNICODE _UNICODE)
add_library(host_diag STATIC src/host_dx12/diag/dred.cpp src/host_dx12/diag/gpu_breadcrumbs.cpp
    src/host_dx12/diag/level_change.cpp src/host_dx12/diag/failure_trace.cpp)
target_link_libraries(host_diag PUBLIC abundance_options d3d12 PRIVATE ffx_breadcrumbs)
add_library(host_dlss STATIC src/host_dx12/dlss/dlss_backend.cpp src/host_dx12/dlss/scene_alpha.cpp src/host_dx12/fsr316/backend.cpp)
target_include_directories(host_dlss SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr316")
target_link_libraries(host_dlss PUBLIC abundance_options abundance_core d3d12 dxgi d3dcompiler host_diag)
if(NA_HAVE_NGX_SDK)
  target_compile_definitions(host_dlss PUBLIC NA_HAVE_NGX_SDK)
  target_include_directories(host_dlss SYSTEM PUBLIC "${NA_NGX_SDK_INCLUDE}")
endif()
if(NA_HAVE_NGX_LIB)
  target_sources(host_dlss PRIVATE src/host_dx12/dlss/dlss_own_ngx.cpp)
  target_compile_definitions(host_dlss PUBLIC NA_HAVE_NGX_LIB)
  if(EXISTS "${NA_NGX_LIB_DEBUG}")
    target_link_libraries(host_dlss PUBLIC "$<IF:$<CONFIG:Debug>,${NA_NGX_LIB_DEBUG},${NA_NGX_LIB}>")
  else()
    target_link_libraries(host_dlss PUBLIC "${NA_NGX_LIB}")
  endif()
endif()
set(NA_XESS_INCLUDE "" CACHE PATH "Intel XeSS SDK inc dir (xess/xess_d3d12.h), ABI cross-check only")
if(NOT NA_XESS_INCLUDE AND EXISTS "${NA_SDK_ROOT}/xess/inc/xess/xess_d3d12.h")
  set(NA_XESS_INCLUDE "${NA_SDK_ROOT}/xess/inc" CACHE PATH "Intel XeSS SDK inc dir (xess/xess_d3d12.h), ABI cross-check only" FORCE)
endif()
message(STATUS "DLSS backend (C6): headers=${NA_HAVE_NGX_SDK}  own NGX instance=${NA_HAVE_NGX_LIB}  nvngx_dlss.dll='${NA_DLSS_DLL}'")

# ------------------------------------------------------------- host_upscalers
# C7: FSR 3.1+ (FidelityFX API, MIT headers vendored in third_party/ffx-api)
# and XeSS (our own ABI declarations; Intel's headers are only used, when
# present, to cross-check them) interception. Both feed the C6 backend.
add_library(host_upscalers STATIC
  src/host_dx12/upscalers/module_watch.cpp
  src/host_dx12/upscalers/ffx_intercept.cpp
  src/host_dx12/upscalers/xess_intercept.cpp)
target_include_directories(host_upscalers SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-api")
target_link_libraries(host_upscalers PUBLIC abundance_options host_hooking host_dlss host_settings d3d12)

# -------------------------------------------------------------- deliverables
# Standalone manager / diagnostic exe.
add_executable(NeuralAliasAbundance src/app/main.cpp src/app/window.cpp)
target_link_libraries(NeuralAliasAbundance PRIVATE abundance_core d3d12 dxgi user32 gdi32)

# dxgi.dll proxy (deployed under that name by the deploy script; built as
# NeuralAliasDXGI.dll so it is never auto-loaded by accident). Boots the host.
# DLAA for 32-bit games (src/dlaa_remote/protocol.hpp): the in-game half talks to a 64-bit
# companion program that runs the same DLSS backend. The client builds for both kinds, so a
# 64-bit build can measure the handoff; the companion exists only as a 64-bit program.
add_library(dlaa_remote_client STATIC src/dlaa_remote/channel.cpp src/dlaa_remote/client.cpp)
target_include_directories(dlaa_remote_client PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(dlaa_remote_client PUBLIC abundance_options d3d12)
target_link_libraries(host_dx12 PUBLIC dlaa_remote_client)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  add_executable(NeuralAliasDlaa64 WIN32 src/dlaa_remote/companion_main.cpp src/dlaa_remote/companion.cpp src/dlaa_remote/channel.cpp)
  target_include_directories(NeuralAliasDlaa64 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_link_libraries(NeuralAliasDlaa64 PRIVATE abundance_options host_dlss d3d12 dxgi shell32)
endif()
# Bundle approved typography with each UI module, independent of installer or working directory.
configure_file(src/host_dx12/overlay/poise.rc.in generated/poise.rc @ONLY)
set(NA_UI_RESOURCES "${CMAKE_CURRENT_BINARY_DIR}/generated/poise.rc")
set_source_files_properties("${NA_UI_RESOURCES}" PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/host_dx12/overlay/glass/menu.rml")
add_library(NeuralAliasDXGI SHARED ${NA_UI_RESOURCES} src/runtime/dxgi_proxy.cpp src/runtime/dxgi_proxy.def)
target_link_libraries(NeuralAliasDXGI PRIVATE host_dx12)

# Offline packaging input from AMD SDK 2.4.0. The host loads these two effect
# libraries directly. This target only stages beside the local x64 output.
set(NA_FSR316_RUNTIME_DIR "" CACHE PATH "Folder containing AMD's signed FSR 3.1.6 DX12 effect libraries")
if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND NA_FSR316_RUNTIME_DIR)
  set(fsr316_binaries
    "${NA_FSR316_RUNTIME_DIR}/amd_fidelityfx_upscaler_dx12.dll"
    "${NA_FSR316_RUNTIME_DIR}/amd_fidelityfx_framegeneration_dx12.dll")
  foreach(file IN LISTS fsr316_binaries)
    if(NOT EXISTS "${file}")
      message(FATAL_ERROR "FSR 3.1.6 packaging input is missing: ${file}")
    endif()
  endforeach()
  set(fsr316_destination "$<TARGET_FILE_DIR:NeuralAliasDXGI>/fsr316")
  add_custom_target(na_fsr316_runtime
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${fsr316_destination}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${fsr316_binaries}
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fsr316/LICENSE.md" "${fsr316_destination}"
    VERBATIM)
  add_dependencies(NeuralAliasDXGI na_fsr316_runtime)
  add_dependencies(NeuralAliasDlaa64 na_fsr316_runtime)
endif()

# sl.interposer forwarding proxy (Route A, Streamline titles such as TLOU).
add_library(NeuralAliasSLProxy SHARED ${NA_UI_RESOURCES} src/host_dx12/sl_proxy/sl_proxy.cpp)
set_target_properties(NeuralAliasSLProxy PROPERTIES OUTPUT_NAME "sl.interposer" PREFIX "")
target_link_libraries(NeuralAliasSLProxy PRIVATE host_dx12)

# -------------------------------------------------------------------- tests
add_test(NAME capability_report COMMAND NeuralAliasAbundance --status)
add_test(NAME standalone_settings COMMAND NeuralAliasAbundance --ui-smoke)
set_tests_properties(capability_report standalone_settings PROPERTIES LABELS "gpu")

# -------------------------------------------------------------------- Vulkan layer
# NeuralAliasVulkan.dll + manifest. A separate file that no
# DX11/DX12 package loads; it does nothing unless a game's ini has [vulkan] enabled=1. 64-bit only.
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  include(src/host_vk/host_vk.cmake)
endif()

# -------------------------------------------------------------------- desktop installer
add_subdirectory(installer)     # NeuralAliasInstaller.exe (WebView2 window) + its portable core
if(NA_BUILD_TESTS)
  add_subdirectory(tests)       # automatic tests for the portable parts (tests/README.md)
endif()

# Reversible per-application FG preset helper; no profile changes at build/test time.
# DX11-on-DX12 bridge probe: a tiny DX11 "game" run beside dxgi.dll ([dx11on12] enabled=1).
add_executable(na_dx11on12_probe tools/dx11on12_probe.cpp)
target_link_libraries(na_dx11on12_probe PRIVATE d3d11 dxgi d3dcompiler)
add_executable(NAProfile src/host_dx12/fg/preset_profile.cpp)
target_compile_definitions(NAProfile PRIVATE NA_PROFILE_CLI)
target_link_libraries(NAProfile PRIVATE host_settings nvapi_headers)
