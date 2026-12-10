# C3 (MASTER-PLAN Phase 1): reconstructed host / GPU / proxy tests (team-owned).
# Device tests try hardware first, then WARP (software D3D12), so most of them
# also run on the hosted CI runner. A test that truly needs NVIDIA hardware or
# the NGX runtime is labelled "nvidia" and only runs in Cort's test sessions.
# Exit code 77 = SKIP (no device), never a fake pass.

function(na_host_test name)
  cmake_parse_arguments(T "" "" "SOURCES;LIBS;ARGS;LABELS" ${ARGN})
  add_executable(${name} ${T_SOURCES})
  target_link_libraries(${name} PRIVATE abundance_options ${T_LIBS})
  target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  add_test(NAME host_${name} COMMAND ${name} ${T_ARGS})
  set_tests_properties(host_${name} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;${T_LABELS}")
endfunction()

na_host_test(fg_profile_test SOURCES fg_profile_test.cpp LIBS host_settings nvapi_headers)
na_host_test(ffx_flow_test SOURCES ffx_flow_test.cpp LIBS host_ffx_flow dxgi LABELS gpu)
na_host_test(dlaa_channel_test SOURCES dlaa_channel_test.cpp LIBS dlaa_remote_client)
# The handoff to the 64-bit DLAA companion with real programs and no game. The copy variants need
# no DLSS; the DLSS variant runs where an RTX card and the DLSS runtime are present. The test
# program itself builds for both kinds: a 32-bit one beside a 64-bit NeuralAliasDlaa64.exe is the
# real 32-bit-game arrangement.
add_executable(dlaa_companion_test dlaa_companion_test.cpp)
target_link_libraries(dlaa_companion_test PRIVATE abundance_options dlaa_remote_client dxgi)
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  add_dependencies(dlaa_companion_test NeuralAliasDlaa64)
  add_custom_command(TARGET dlaa_companion_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:NeuralAliasDlaa64>" "$<TARGET_FILE_DIR:dlaa_companion_test>")
  add_test(NAME host_dlaa_companion_test COMMAND dlaa_companion_test)
  set_tests_properties(host_dlaa_companion_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_dlaa_companion_warp_test COMMAND dlaa_companion_test --warp)
  set_tests_properties(host_dlaa_companion_warp_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  # Gap audit 2026-11-21 item 12, negative case: a reply that names another frame is refused by
  # the in-game half and called stale by the Referee's binding rule. Runs on the software device.
  add_test(NAME host_dlaa_companion_warp_test_stale COMMAND dlaa_companion_test --warp --stale)
  set_tests_properties(host_dlaa_companion_warp_test_stale PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_dlaa_companion_dlss_test COMMAND dlaa_companion_test --dlss)
  set_tests_properties(host_dlaa_companion_dlss_test PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
  if(NA_DLSS_DLL AND EXISTS "${NA_DLSS_DLL}")
    add_custom_command(TARGET dlaa_companion_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:dlaa_companion_test>")
  endif()
endif()
na_host_test(jitter_probe_test SOURCES jitter_probe_test.cpp LIBS core_gpu dxgi LABELS gpu)
na_host_test(background_work_test SOURCES background_work_test.cpp LIBS host_background dxgi LABELS gpu)
na_host_test(gpu_services_test SOURCES gpu_services_test.cpp LIBS host_gpu_services dxgi d3dcompiler LABELS gpu)
na_host_test(dred_test SOURCES dred_test.cpp LIBS host_diag dxgi LABELS gpu)
na_host_test(gpu_breadcrumbs_test SOURCES gpu_breadcrumbs_test.cpp LIBS host_diag dxgi LABELS gpu)
na_host_test(mem_alloc_test SOURCES mem_alloc_test.cpp LIBS host_dx12 dxgi LABELS gpu)
na_host_test(viewport_jitter_test SOURCES viewport_jitter_test.cpp LIBS host_observe_producers dxgi d3dcompiler LABELS gpu)
na_host_test(shader_depth_jitter_test SOURCES shader_depth_jitter_test.cpp LIBS host_observe_producers dxgi d3dcompiler LABELS gpu)
na_host_test(scene_viewport_jitter_test SOURCES scene_viewport_jitter_test.cpp LIBS host_dx12 dxgi d3dcompiler LABELS gpu)
if(NA_HAVE_NGX_SDK)
  # Optional real-DX12 CPU command-tracking benchmark; no model evaluation.
  # These benchmarks are not CTests or part of the default/CI build.
  add_executable(observe_hotpath_bench EXCLUDE_FROM_ALL observe_hotpath_bench.cpp)
  target_compile_features(observe_hotpath_bench PRIVATE cxx_std_20)
  target_link_libraries(observe_hotpath_bench PRIVATE abundance_options host_dx12 d3dcompiler)
  target_include_directories(observe_hotpath_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  # the automatic-scene benchmark uses a fake model and real DX12.
  add_executable(auto_scene_bench EXCLUDE_FROM_ALL auto_scene_bench.cpp)
  target_link_libraries(auto_scene_bench PRIVATE abundance_options host_dx12)
  target_include_directories(auto_scene_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  na_host_test(auto_scene_test SOURCES auto_scene_test.cpp LIBS host_dx12 LABELS gpu)
  add_test(NAME host_auto_scene_stencil_test COMMAND auto_scene_test --stencil)
  set_tests_properties(host_auto_scene_stencil_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_vector4_test COMMAND auto_scene_test --vector4)
  set_tests_properties(host_auto_scene_vector4_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_native_boundary_test COMMAND auto_scene_test --boundary)
  set_tests_properties(host_auto_scene_native_boundary_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_split_test COMMAND auto_scene_test --split)
  set_tests_properties(host_auto_scene_split_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_failed_plan_cache_test COMMAND auto_scene_test --unsupported)
  set_tests_properties(host_auto_scene_failed_plan_cache_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_material_passthrough_test COMMAND auto_scene_test --materials)
  set_tests_properties(host_auto_scene_material_passthrough_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_replay_test COMMAND auto_scene_test --repeat)
  set_tests_properties(host_auto_scene_replay_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_indirect_test COMMAND auto_scene_test --indirect)
  set_tests_properties(host_auto_scene_indirect_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_post_native_test COMMAND auto_scene_test --post-native)
  set_tests_properties(host_auto_scene_post_native_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_render_ahead_test COMMAND auto_scene_test --render-ahead)
  set_tests_properties(host_auto_scene_render_ahead_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_proxy_present_test COMMAND auto_scene_test --proxy-present)
  add_test(NAME host_auto_scene_mrt_test COMMAND auto_scene_test --mrt)
  set_tests_properties(host_auto_scene_mrt_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_auto_scene_world_levels_test COMMAND auto_scene_test --world-route)
  add_test(NAME host_auto_scene_world_reject_test COMMAND auto_scene_test --world-reject)
  add_test(NAME host_auto_scene_world_proxy_reject_test COMMAND auto_scene_test --world-proxy-reject)
  add_test(NAME host_auto_scene_world_overwritten_test COMMAND auto_scene_test --world-overwritten)
  set_tests_properties(host_auto_scene_world_levels_test host_auto_scene_world_reject_test host_auto_scene_world_proxy_reject_test
    host_auto_scene_world_overwritten_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  if(NA_HAVE_NGX_LIB AND NA_DLSS_DLL)
    add_custom_command(TARGET auto_scene_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:auto_scene_test>")
    add_test(NAME host_auto_scene_world_real_test COMMAND auto_scene_test --world-real)
    add_test(NAME host_auto_scene_world_real_measured_test COMMAND auto_scene_test --world-real-measured)
    set_tests_properties(host_auto_scene_world_real_test host_auto_scene_world_real_measured_test PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
  endif()
  set_tests_properties(host_auto_scene_proxy_present_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  na_host_test(j2_compute_flow_test SOURCES j2_compute_flow_test.cpp LIBS host_dx12 LABELS gpu)
  add_test(NAME host_j2_fold_planes_test COMMAND j2_compute_flow_test --fold-planes)
  set_tests_properties(host_j2_fold_planes_test PROPERTIES SKIP_RETURN_CODE 77 LABELS "host;gpu")
  # Our flow run offline on a capture-format folder; its motion is saved as planes the replay tool
  # takes with --motion-dir (fold trial 4, 2026-11-25). A measuring tool, not a test.
  add_executable(flow_motion_dump flow_motion_dump.cpp)
  target_link_libraries(flow_motion_dump PRIVATE abundance_options host_dx12)
  target_include_directories(flow_motion_dump PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  # The same fixture at 1920x1080, the size a game runs at (R3 of the 2026-11-16 audit). Real GPU
  # only, like the line above: the AMD search needs 32/64-lane wave operations.
  add_test(NAME host_j2_compute_flow_1080p_test COMMAND j2_compute_flow_test 1920)
  set_tests_properties(host_j2_compute_flow_1080p_test PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  # Actual search -> shared candidate correction -> total motion, including reversed repeated
  # patterns and an independently moving region. CPU candidate experiments cannot satisfy it.
  add_test(NAME host_j2_compute_flow_ambiguity_test COMMAND j2_compute_flow_test --ambiguity)
  set_tests_properties(host_j2_compute_flow_ambiguity_test PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  # Pixel-level replay holes, partial/nonfinite masks, flat-screen motion, known eleven-term
  # samples, independently moving foreground and far-only depth. Hardware results, not CPU predictions.
  add_test(NAME host_j2_screen_motion_test COMMAND j2_compute_flow_test --screen-fit --debug)
  set_tests_properties(host_j2_screen_motion_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  na_host_test(j2_flow_retention_test SOURCES j2_flow_retention_test.cpp LIBS host_dx12 LABELS gpu)
  na_host_test(draw_replay_test SOURCES draw_replay_test.cpp LIBS host_dx12 dxgi d3dcompiler LABELS gpu)
  # The same rasteriser fed by another producer's positions (the native DX11 route); WARP on the runner.
  na_host_test(replay_motion_frame_test SOURCES replay_motion_frame_test.cpp LIBS host_dx12 dxgi d3dcompiler)
endif()
na_host_test(camera_fit_gpu_test SOURCES camera_fit_gpu_test.cpp LIBS core_gpu dxgi LABELS gpu)
# The J2 flow programs, the camera-free ones included, through the real HLSL compiler (no device).
na_host_test(j2_flow_shaders_compile_test SOURCES j2_flow_shaders_compile_test.cpp LIBS d3dcompiler)
# The referee on the card end to end (not labelled gpu: it runs on WARP in CI).
na_host_test(referee_gpu_test SOURCES referee_gpu_test.cpp LIBS host_capture host_settings d3dcompiler dxgi)
add_test(NAME host_referee_transient_history_test COMMAND referee_gpu_test --transient-history)
set_tests_properties(host_referee_transient_history_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS host)
# One experiment at a time (core/referee_coordinator.hpp): the jitter trial waits while another experiment runs.
add_test(NAME host_referee_one_at_a_time_test COMMAND referee_gpu_test --one-at-a-time)
add_test(NAME host_referee_one_at_a_time_native11_test COMMAND referee_gpu_test --one-at-a-time-native11)
set_tests_properties(host_referee_one_at_a_time_test host_referee_one_at_a_time_native11_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
add_test(NAME host_referee_dropout_permit_test COMMAND referee_gpu_test --dropout-permit)
add_test(NAME host_referee_overlay_permit_test COMMAND referee_gpu_test --overlay-permit)
add_test(NAME host_referee_coverage_permit_test COMMAND referee_gpu_test --coverage-permit)
set_tests_properties(host_referee_dropout_permit_test host_referee_overlay_permit_test host_referee_coverage_permit_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
add_test(NAME host_referee_jitter_gpu_test COMMAND referee_gpu_test --jitter)
add_test(NAME host_referee_local_jitter_gpu_test COMMAND referee_gpu_test --local-jitter)
add_test(NAME host_referee_quarter_jitter_gpu_test COMMAND referee_gpu_test --quarter)
set_tests_properties(host_referee_jitter_gpu_test host_referee_local_jitter_gpu_test host_referee_quarter_jitter_gpu_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
na_host_test(pbz_settings_test SOURCES pbz_settings_test.cpp LIBS host_settings)
na_host_test(scene_group_test SOURCES scene_group_test.cpp LIBS host_scene_scale d3d12 dxgi d3dcompiler)
na_host_test(depth_restore_test SOURCES depth_restore_test.cpp LIBS host_scene_scale d3d12 dxgi d3dcompiler)
# Scene depth with the raster jitter taken back out: the card's program against its processor reference (runs on WARP in CI).
na_host_test(depth_unjitter_test SOURCES depth_unjitter_test.cpp LIBS host_scene_scale d3d12 dxgi d3dcompiler)
# Depth reads end to end through the real hooks, no game (not labelled gpu: it runs on WARP in CI).
# Needs the recording tracker (which recordings were submitted and finished), built only with the NGX headers.
if(NA_HAVE_NGX_SDK)
  na_host_test(depth_reads_test SOURCES depth_reads_test.cpp LIBS host_dx12 dxgi d3dcompiler)
endif()
na_host_test(color_restore_test SOURCES color_restore_test.cpp LIBS host_scene_scale d3d12 dxgi d3dcompiler)
add_test(NAME host_color_restore_warp_test COMMAND color_restore_test --warp)
set_tests_properties(host_color_restore_warp_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
na_host_test(raster_restore_test SOURCES raster_restore_test.cpp LIBS host_scene_scale host_observe_producers d3d12 dxgi d3dcompiler)
na_host_test(gpu_constants_test SOURCES gpu_constants_test.cpp LIBS host_scene_scale d3d12 dxgi d3dcompiler)
na_host_test(shader_operation_test SOURCES shader_operation_test.cpp LIBS host_observe_producers d3d12 dxgi d3dcompiler)
na_host_test(render_scale_patch_test SOURCES render_scale_patch_test.cpp)
na_host_test(settings_read_hook_test SOURCES settings_read_hook_test.cpp LIBS host_scale)
na_host_test(session_exit_test SOURCES session_exit_test.cpp LIBS host_dx12)
na_host_test(nr_settings_trace_test SOURCES nr_settings_trace_test.cpp LIBS host_settings)
na_host_test(route_a_menu_test SOURCES route_a_menu_test.cpp ${NA_UI_RESOURCES} LIBS host_dx12)

# Fake NGX runtime (the one non-driver name ngx_observe accepts).
add_library(nvngx_stub SHARED ngx_stub.cpp)
set_target_properties(nvngx_stub PROPERTIES PREFIX "")
target_link_libraries(nvngx_stub PRIVATE abundance_options)

na_host_test(hooking_test SOURCES hooking_test.cpp LIBS host_hooking d3d12 dxgi)
if(MSVC)
  na_host_test(hooking_detours_test SOURCES hooking_detours_test.cpp LIBS host_hooking d3d12 dxgi)
endif()
# Game-facing Streamline boundary: this exe plays sl.interposer (exports + RTTI proxy class).
na_host_test(sl_boundary_test SOURCES sl_boundary_test.cpp LIBS host_dx12)
na_host_test(sl_dlss_mode_test SOURCES sl_dlss_mode_test.cpp LIBS host_dx12)

na_host_test(proxy_test SOURCES proxy_test.cpp LIBS d3d12 dxgi user32
             ARGS "$<TARGET_FILE:NeuralAliasDXGI>")
add_dependencies(proxy_test NeuralAliasDXGI)

na_host_test(dx12_fixture SOURCES dx12_fixture.cpp LIBS abundance_core d3d12 dxgi d3dcompiler
             ARGS --output "${CMAKE_CURRENT_BINARY_DIR}/fixture-evidence")
target_compile_definitions(dx12_fixture PRIVATE
  ABUNDANCE_SHADER_PATH=L"${PROJECT_SOURCE_DIR}/shaders/reference_scene.hlsl")

# C4 / R-001: GPU timer completion evidence (links the host library for gpu_timing).
na_host_test(gpu_timing_test SOURCES gpu_timing_test.cpp LIBS host_dx12)

na_host_test(ngx_observe_test SOURCES ngx_observe_test.cpp LIBS host_dx12
             ARGS "$<TARGET_FILE:nvngx_stub>")
add_dependencies(ngx_observe_test nvngx_stub)
add_test(NAME host_overlay_cursor_state_test COMMAND overlay_test --warp --cursor-state)
set_tests_properties(host_overlay_cursor_state_test PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77 LABELS "host;gpu")
na_host_test(session_init_test SOURCES session_init_test.cpp LIBS host_dx12
             ARGS "$<TARGET_FILE:nvngx_stub>" ext)
add_dependencies(session_init_test nvngx_stub)
foreach(kind project recovery)
  add_test(NAME host_session_init_${kind} COMMAND session_init_test "$<TARGET_FILE:nvngx_stub>" ${kind})
  set_tests_properties(host_session_init_${kind} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
endforeach()

# Stand-in for the game's renamed original interposer.
add_library(sl_interposer_real SHARED sl_stub.cpp)
set_target_properties(sl_interposer_real PROPERTIES PREFIX "")
target_link_libraries(sl_interposer_real PRIVATE abundance_options)

na_host_test(sl_proxy_test SOURCES sl_proxy_test.cpp LIBS user32
             ARGS "$<TARGET_FILE:NeuralAliasSLProxy>" "$<TARGET_FILE:sl_interposer_real>")
add_dependencies(sl_proxy_test NeuralAliasSLProxy sl_interposer_real)

# Gate 2 R-306: missing real exports must not look like success to 1.x or 2.x
# callers. The minimal stand-in and the test exe share their own folder, so
# the proxy's sl_interposer_real.dll lookup (exe folder first) finds this one.
add_library(sl_interposer_real_min SHARED sl_stub_min.cpp)
set_target_properties(sl_interposer_real_min PROPERTIES PREFIX "" OUTPUT_NAME sl_interposer_real
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/slmin" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/slmin"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/slmin")
target_link_libraries(sl_interposer_real_min PRIVATE abundance_options)
na_host_test(sl_proxy_missing_test SOURCES sl_proxy_missing_test.cpp LIBS user32
             ARGS "$<TARGET_FILE:NeuralAliasSLProxy>")
set_target_properties(sl_proxy_missing_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/slmin")
add_dependencies(sl_proxy_missing_test NeuralAliasSLProxy sl_interposer_real_min)


na_host_test(lighting_capture_test SOURCES lighting_capture_test.cpp LIBS host_capture imgui
             ARGS "${CMAKE_CURRENT_BINARY_DIR}/lighting-trial-out")
na_host_test(capture_test SOURCES capture_test.cpp LIBS host_capture
             ARGS "${CMAKE_CURRENT_BINARY_DIR}/capture-test-out")

na_host_test(overlay_test SOURCES overlay_test.cpp ${NA_UI_RESOURCES} LIBS host_dx12 user32)
# The glass Home menu drawn by its own renderer on the software device, with clicks; keeps its picture.
na_host_test(looking_glass_test SOURCES looking_glass_test.cpp LIBS host_dx12 LABELS gpu)
na_host_test(glass_menu_test SOURCES glass_menu_test.cpp ${NA_UI_RESOURCES} LIBS host_glass d3d12 dxgi
             ARGS "${CMAKE_CURRENT_BINARY_DIR}/glass-menu.ppm")
target_link_libraries(glass_menu_test PRIVATE RmlUi::Core)
target_include_directories(glass_menu_test SYSTEM PRIVATE ${NA_RMLUI_INCLUDES})
na_host_test(overlay_bootstrap_test SOURCES overlay_bootstrap_test.cpp LIBS host_dx12 user32 d3d11)
# One presenter for both APIs, stage 2: native DX11 chains presented through our D3D12 queue (Off path, bit-exact).
na_host_test(dx11_proxy_chain_test SOURCES dx11_proxy_chain_test.cpp LIBS host_dx12 user32 d3d11 d3d12 dxgi LABELS gpu)
# HUD-free picture on the native DX11 route: both shapes learned from one frame, through the real hooks (exact).
na_host_test(hud_free11_test SOURCES hud_free11_test.cpp LIBS host_dx12 user32 d3d11 d3d12 dxgi d3dcompiler LABELS gpu)
# NVIDIA's D3D11 coarse shading (NVAPI), the basis of DLSS Quality / Performance on the native DX11 route.
na_host_test(vrs11_test SOURCES vrs11_test.cpp LIBS d3d11 d3d12 dxgi d3dcompiler nvapi_headers LABELS gpu)
add_test(NAME host_overlay_bootstrap_automatic_test COMMAND overlay_bootstrap_test --automatic)
set_tests_properties(host_overlay_bootstrap_automatic_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS host)
add_test(NAME host_added_upscaling_off_test COMMAND overlay_bootstrap_test --added-upscaling-off)
set_tests_properties(host_added_upscaling_off_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS host)
add_test(NAME host_on12_bootstrap_ownership_test COMMAND overlay_bootstrap_test --on12-ownership)
add_test(NAME host_on12_present_order_test COMMAND overlay_bootstrap_test --on12-present-order)
set_tests_properties(host_on12_present_order_test PROPERTIES TIMEOUT 30 LABELS "host;gpu")
set_tests_properties(host_on12_bootstrap_ownership_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "host;gpu")
na_host_test(overlay_input_handover_test SOURCES overlay_input_handover_test.cpp LIBS host_dx12)
na_host_test(overlay_boundary_fallback_test SOURCES overlay_boundary_fallback_test.cpp)
# Home menu flicker (2026-11-20): new menu text never costs a menu frame; old font images are released by fence.
na_host_test(menu_texture_test SOURCES menu_texture_test.cpp LIBS imgui d3d12 dxgi LABELS gpu)
add_test(NAME host_overlay_hardware_test COMMAND overlay_test --hardware)
set_tests_properties(host_overlay_hardware_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")

# Parameter-object tests need the NVIDIA NGX SDK headers (local SDK folder, or
# the CI job that fetches the public DLSS repo's headers at build time).
if(NA_HAVE_NGX_SDK)
  na_host_test(scoped_bindings_test SOURCES scoped_bindings_test.cpp LIBS host_dx12 d3dcompiler)
  na_host_test(scoped_transfers_test SOURCES scoped_transfers_test.cpp LIBS host_dx12 d3dcompiler LABELS gpu)
  target_compile_definitions(nvngx_stub PRIVATE NA_HAVE_NGX_SDK)
  target_include_directories(nvngx_stub SYSTEM PRIVATE "${NA_NGX_SDK_INCLUDE}")
  na_host_test(ngx_params_test SOURCES ngx_params_test.cpp LIBS host_dx12)
  na_host_test(ngx_optimal_test SOURCES ngx_optimal_test.cpp LIBS host_dx12)
  na_host_test(nr_queue_test SOURCES nr_queue_test.cpp LIBS host_dx12)
  add_test(NAME host_nr_owned_frame_test COMMAND nr_queue_test --owned-frame)
  set_tests_properties(host_nr_owned_frame_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
  # Neural Rendering on the HUD-free picture: interface put back exactly, whole picture without one, with FG on.
  na_host_test(nr_hudfree_split_test SOURCES nr_hudfree_split_test.cpp LIBS host_dx12)
  na_host_test(nr_native_fg_test SOURCES nr_native_fg_test.cpp LIBS host_dx12 d3dcompiler)
  na_host_test(nr_runtime_probe SOURCES nr_runtime_probe.cpp LIBS host_dx12 LABELS nvidia)
  add_test(NAME host_nr_retry_init_test COMMAND nr_queue_test --retry-init)
  add_test(NAME host_nr_runtime_owner_test COMMAND nr_queue_test --runtime-owner)
  add_test(NAME host_nr_runtime_shutdown_test COMMAND nr_queue_test --runtime-shutdown)
  add_test(NAME host_nr_device_migrate_test COMMAND nr_queue_test --device-migrate)
  set_tests_properties(host_nr_runtime_shutdown_test host_nr_device_migrate_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
  set_tests_properties(host_nr_runtime_owner_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
  set_tests_properties(host_nr_retry_init_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
  na_host_test(nr_fg_contract_test SOURCES nr_fg_contract_test.cpp LIBS host_dx12)
  add_test(NAME host_nr_present_dependency_test COMMAND nr_queue_test --present-dependency)
  add_test(NAME host_nr_discard_recording_test COMMAND nr_queue_test --discard-recording)
  add_test(NAME host_nr_repeated_recording_test COMMAND nr_queue_test --repeated-recording)
  set_tests_properties(host_nr_repeated_recording_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
  set_tests_properties(host_nr_discard_recording_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
  set_tests_properties(host_nr_present_dependency_test PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77 LABELS host)
endif()

# The team audit #2: depth formats safe to copy as R32F (no device).
na_host_test(depth_format_test SOURCES depth_format_test.cpp)
# Neural Rendering input preparation: shaders build; 24/16-bit depth -> R32F for a subrect.
na_host_test(nr_depth_test SOURCES nr_depth_test.cpp LIBS host_dx12)
na_host_test(nr_fg_composition_test SOURCES nr_fg_composition_test.cpp LIBS host_dx12)
na_host_test(nr_fg_frame_cache_test SOURCES nr_fg_frame_cache_test.cpp LIBS host_dx12)
# P4-0b: moving-object motion for J2 from optical flow. Fake engine in CI (pairing,
# false-flow rejection, engine failure, busy rings + watchdog, resize retirement).
na_host_test(j2_flow_test SOURCES j2_flow_test.cpp LIBS host_dx12 dxgi d3dcompiler)
# P4-0c: AMD optical-flow passes (DXC at build time): blobs, embedded root signatures, PSOs.
na_host_test(ffx_flow_shaders_test SOURCES ffx_flow_shaders_test.cpp LIBS host_ffx_flow d3d12 dxgi)
if(NA_HAVE_NVOF)
  # Same pipeline on the real NVIDIA optical-flow engine (RTX 20+); SKIPs without it.
  add_test(NAME host_j2_flow_real_test COMMAND j2_flow_test --real)
  set_tests_properties(host_j2_flow_real_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
endif()

# C6: generic DLSS backend. The fake-runtime test needs only the NGX headers
# (runs in CI); the real test needs our own NGX instance (static library from
# the local SDK folder) plus an RTX GPU, so it only runs in Cort's sessions.
if(NA_HAVE_NGX_SDK)
  na_host_test(dlss_backend_test SOURCES dlss_backend_test.cpp LIBS host_dlss dxgi)
  # J2 live DLAA end to end (discovery picks -> inserted DLAA list) on the fake runtime.
  na_host_test(j2_live_test SOURCES j2_live_test.cpp LIBS host_dx12 dxgi)
  na_host_test(scene_blend12_test SOURCES scene_blend12_test.cpp LIBS host_dx12 d3dcompiler)
  # The HUD-free picture on DX12 end to end through the real hooks: every shape learned and exact.
  na_host_test(fg_hud_free12_test SOURCES fg_hud_free12_test.cpp LIBS host_dx12 dxgi d3dcompiler LABELS gpu)
  add_test(NAME host_fg_hud_free12_sheet_test COMMAND fg_hud_free12_test --sheet)
  set_tests_properties(host_fg_hud_free12_sheet_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_fg_hud_free12_over_scene_test COMMAND fg_hud_free12_test --over-scene)
  add_test(NAME host_fg_hud_free12_over_scene_layers_test COMMAND fg_hud_free12_test --over-scene-layers)
  add_test(NAME host_fg_hud_free12_blended_scene_test COMMAND fg_hud_free12_test --blended-scene)
  set_tests_properties(host_fg_hud_free12_over_scene_layers_test host_fg_hud_free12_blended_scene_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_fg_hud_free12_over_scene_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  # The same host with no scene camera: never looked for, lost mid-play, required (fake runtime, WARP-capable).
  na_host_test(j2_no_camera_test SOURCES j2_no_camera_test.cpp LIBS host_dx12 dxgi d3dcompiler)
  # Only recordings the queue was really given prove the depth direction (never submitted, Reset,
  # recorded ahead, submitted in reverse order). Needs no measured motion: WARP-capable, runs in CI.
  add_test(NAME host_j2_no_camera_recording_proof_test COMMAND j2_no_camera_test --recording-proof)
  set_tests_properties(host_j2_no_camera_recording_proof_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host")
  add_test(NAME host_j2_native_scale_test COMMAND j2_live_test --native-scale)
  add_test(NAME host_j2_native_scale_merged_test COMMAND j2_live_test --native-scale-merged)
  add_test(NAME host_j2_native_scale_graphics_test COMMAND j2_live_test --native-scale-graphics)
  add_test(NAME host_j2_native_scale_graphics_merged_test COMMAND j2_live_test --native-scale-graphics-merged)
  add_test(NAME host_j2_native_scale_late_test COMMAND j2_live_test --native-scale-late)
  add_test(NAME host_j2_native_scale_late_composite_test COMMAND j2_live_test --native-scale-late-composite)
  add_test(NAME host_j2_native_scale_late_composite_se5_test COMMAND j2_live_test --native-scale-late-composite-se5)
  add_test(NAME host_j2_native_scale_late_composite_se5_overwrite_test COMMAND j2_live_test --native-scale-late-composite-se5-overwrite)
  add_test(NAME host_j2_native_scale_late_composite_se5_order_reverse_test COMMAND j2_live_test --native-scale-late-composite-se5-reverse)
  add_test(NAME host_j2_native_scale_late_composite_se5_order_tail_test COMMAND j2_live_test --native-scale-late-composite-se5-tail)
  add_test(NAME host_j2_native_scale_late_composite_se5_replace_test COMMAND j2_live_test --native-scale-late-composite-se5-replace)
  add_test(NAME host_j2_native_scale_late_composite_se5_stale_test COMMAND j2_live_test --native-scale-late-composite-se5-stale)
  add_test(NAME host_j2_native_dlaa_screen_test COMMAND j2_live_test --native-scale-late-composite-se5-bindless-native-dlaa)
  add_test(NAME host_j2_centered_native_dlaa_test COMMAND j2_live_test --native-scale-late-composite-se5-bindless-native-dlaa-centered)
  set_tests_properties(host_j2_native_dlaa_screen_test host_j2_centered_native_dlaa_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_native_dlaa_rotating_lighting_test COMMAND j2_live_test --native-scale-late-composite-se5-bindless-native-dlaa-rotating-lighting)
  set_tests_properties(host_j2_native_dlaa_rotating_lighting_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_native_scale_late_composite_se5_bindless_test COMMAND j2_live_test --native-scale-late-composite-se5-bindless)
  add_test(NAME host_j2_native_scale_late_composite_se5_dxgi_test COMMAND j2_live_test --native-scale-late-composite-se5-dxgi)
  add_test(NAME host_j2_native_scale_late_composite_se5_unseen_test COMMAND j2_live_test --native-scale-late-composite-se5-unseen)
  add_test(NAME host_j2_native_scale_late_composite_se5_latebind_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind)
  add_test(NAME host_j2_native_scale_late_composite_se5_latebind_merged_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-merged)
  add_test(NAME host_j2_native_scale_rotating_input_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-rotate)
  add_test(NAME host_j2_native_scale_layout_change_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-merged-layout-change)
  add_test(NAME host_j2_native_scale_earlier_input_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-merged-layout-change-earlier-input)
  set_tests_properties(host_j2_native_scale_earlier_input_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_native_scale_earlier_input_fp16_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-merged-layout-change-earlier-input-fp16)
  set_tests_properties(host_j2_native_scale_earlier_input_fp16_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_j2_native_scale_layout_change_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_native_scale_inherited_depth_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-inherited)
  add_test(NAME host_j2_native_scale_producer_close_race_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-close-race)
  set_tests_properties(host_j2_native_scale_producer_close_race_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_native_scale_producer_close_before_test COMMAND j2_live_test --native-scale-late-composite-se5-latebind-close-race-close-before)
  set_tests_properties(host_j2_native_scale_producer_close_before_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_j2_native_scale_rotating_input_test host_j2_native_scale_inherited_depth_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_j2_native_scale_late_test host_j2_native_scale_late_composite_test host_j2_native_scale_late_composite_se5_test host_j2_native_scale_late_composite_se5_overwrite_test host_j2_native_scale_late_composite_se5_order_reverse_test host_j2_native_scale_late_composite_se5_order_tail_test host_j2_native_scale_late_composite_se5_replace_test host_j2_native_scale_late_composite_se5_stale_test host_j2_native_scale_late_composite_se5_bindless_test host_j2_native_scale_late_composite_se5_dxgi_test host_j2_native_scale_late_composite_se5_unseen_test host_j2_native_scale_late_composite_se5_latebind_test host_j2_native_scale_late_composite_se5_latebind_merged_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_j2_native_scale_test host_j2_native_scale_merged_test host_j2_native_scale_graphics_test host_j2_native_scale_graphics_merged_test PROPERTIES TIMEOUT 120 LABELS "host;gpu")
  na_host_test(j2_sharpen_test SOURCES j2_sharpen_test.cpp LIBS host_dx12 dxgi)
  add_test(NAME host_route_a_sharpening_test COMMAND j2_sharpen_test --native-dlss)
  set_tests_properties(host_route_a_sharpening_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  na_host_test(game_motion_test SOURCES game_motion_test.cpp LIBS host_dx12 dxgi)
  na_host_test(j2_hud_nis_test SOURCES j2_hud_nis_test.cpp LIBS host_dx12 dxgi)
  na_host_test(j2_native_hud_test SOURCES j2_native_hud_test.cpp LIBS host_dx12 dxgi d3dcompiler)
  na_host_test(j2_hud_unblend_test SOURCES j2_hud_unblend_test.cpp LIBS host_dx12 dxgi d3dcompiler)
  if(NA_DXC)
    set(_hud_dxil_headers "")
    foreach(_entry vs indexed ps copy altered uav heap)
      set(_hud_extra "")
      if(_entry STREQUAL "vs" OR _entry STREQUAL "indexed")
        set(_profile vs_6_0)
      elseif(_entry STREQUAL "heap")
        set(_profile ps_6_6)
        set(_hud_extra -DHUD_DIRECT_HEAP=1)
      else()
        set(_profile ps_6_0)
      endif()
      set(_header "${CMAKE_CURRENT_BINARY_DIR}/hud_dxil_${_entry}.h")
      add_custom_command(OUTPUT "${_header}"
        COMMAND "${NA_DXC}" -T ${_profile} -E ${_entry} ${_hud_extra} -Qstrip_reflect -Qstrip_debug
          -Fh "${_header}" -Vn na_hud_dxil_${_entry} "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/hud_dxil.hlsl"
        DEPENDS fixtures/hud_dxil.hlsl VERBATIM)
      list(APPEND _hud_dxil_headers "${_header}")
    endforeach()
    target_sources(j2_native_hud_test PRIVATE ${_hud_dxil_headers})
    target_include_directories(j2_native_hud_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(j2_native_hud_test PRIVATE NA_HUD_DXIL_FIXTURE=1)
  endif()
  na_host_test(j2_anno_shape_test SOURCES j2_anno_shape_test.cpp LIBS host_dx12 dxgi d3dcompiler)
  add_test(NAME host_j2_mip_prewarm_test COMMAND j2_anno_shape_test --mip-prewarm)
  set_tests_properties(host_j2_mip_prewarm_test PROPERTIES LABELS gpu TIMEOUT 45)
  add_test(NAME host_j2_mip_pixels_test COMMAND j2_anno_shape_test --mip-pixels)
  set_tests_properties(host_j2_mip_pixels_test PROPERTIES LABELS gpu TIMEOUT 45)
  add_test(NAME host_j2_mip_pixels_native_negative_test COMMAND j2_anno_shape_test --mip-pixels-native-negative)
  add_test(NAME host_j2_mip_pixels_native_already_test COMMAND j2_anno_shape_test --mip-pixels-native-already)
  add_test(NAME host_j2_mip_dynamic_pixels_test COMMAND j2_anno_shape_test --mip-dynamic-pixels)
  add_test(NAME host_j2_mip_dynamic_native_already_test COMMAND j2_anno_shape_test --mip-dynamic-native-already)
  set_tests_properties(host_j2_mip_dynamic_pixels_test host_j2_mip_dynamic_native_already_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_j2_mip_pixels_native_negative_test host_j2_mip_pixels_native_already_test PROPERTIES LABELS gpu TIMEOUT 45)
  add_test(NAME host_j2_split_entry_test COMMAND j2_anno_shape_test 1 1 --entry-split)
  add_test(NAME host_j2_split_entry_native_observer_test COMMAND j2_anno_shape_test 1 1 --entry-split --native-scale-observer)
  add_test(NAME host_j2_split_entry_camera_gap_test COMMAND j2_anno_shape_test 1 1 --entry-split-camera-gap)
  set_tests_properties(host_j2_split_entry_camera_gap_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_split_entry_indirect_test COMMAND j2_anno_shape_test 1 1 --entry-split-indirect)
  set_tests_properties(host_j2_split_entry_test host_j2_split_entry_native_observer_test
    host_j2_split_entry_indirect_test PROPERTIES LABELS gpu TIMEOUT 45)
  add_test(NAME host_j2_standalone_jitter_test COMMAND j2_anno_shape_test 1 1 --jitter-component)
  add_test(NAME host_j2_camera_view_alias_test COMMAND j2_anno_shape_test 1 1 --camera-alias)
  add_test(NAME host_j2_early_projection_jitter_test COMMAND j2_anno_shape_test 1 1 --jitter-early-component)
  add_test(NAME host_j2_column_projection_jitter_test COMMAND j2_anno_shape_test 1 1 --jitter-column-component)
  set_tests_properties(host_j2_standalone_jitter_test host_j2_camera_view_alias_test
    host_j2_early_projection_jitter_test host_j2_column_projection_jitter_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  na_host_test(j2_inline_compute_test SOURCES j2_anno_shape_test.cpp LIBS host_dx12 dxgi d3dcompiler ARGS 1 1 --inline-flow LABELS gpu)
  target_compile_definitions(j2_inline_compute_test PRIVATE NA_J2_TEST_COMPUTE)
  add_test(NAME host_j2_msaa_shape_test COMMAND j2_anno_shape_test 2)
  set_tests_properties(host_j2_msaa_shape_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  # Depth and stencil planes transitioned separately (Sniper Elite Resistance).
  add_test(NAME host_j2_plane_barriers_test COMMAND j2_anno_shape_test 1 1 --planes)
  set_tests_properties(host_j2_plane_barriers_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  # The scene drawn across two submissions per frame (Sniper Elite Resistance).
  add_test(NAME host_j2_split_scene_test COMMAND j2_anno_shape_test 1 1 --split)
  set_tests_properties(host_j2_split_scene_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  # Scene + post-processing in one command list: DLAA recorded inside it (inline).
  add_test(NAME host_j2_inline_test COMMAND j2_anno_shape_test 1 1 --inline)
  add_test(NAME host_j2_inline_copy_test COMMAND j2_anno_shape_test 1 1 --inline-copy)
  add_test(NAME host_j2_post_entry_test COMMAND j2_anno_shape_test 1 1 --entry)
  add_test(NAME host_j2_post_entry_indirect_test COMMAND j2_anno_shape_test 1 1 --entry-indirect)
  add_test(NAME host_j2_post_entry_decoy_test COMMAND j2_anno_shape_test 1 1 --entry-decoy)
  add_test(NAME host_j2_post_entry_boundary_test COMMAND j2_anno_shape_test 1 1 --entry-boundary)
  add_test(NAME host_j2_post_entry_boundary_retire_test COMMAND j2_anno_shape_test 1 1 --entry-boundary-retire)
  set_tests_properties(host_j2_post_entry_test host_j2_post_entry_indirect_test host_j2_post_entry_decoy_test host_j2_post_entry_boundary_test host_j2_post_entry_boundary_retire_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  set_tests_properties(host_j2_inline_copy_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  add_test(NAME host_j2_inline_record_first_test COMMAND j2_anno_shape_test 1 1 --inline-record-first)
  set_tests_properties(host_j2_inline_record_first_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  set_tests_properties(host_j2_inline_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  # Automatic route selection: no override; the selector must pick inline / between.
  add_test(NAME host_j2_auto_inline_test COMMAND j2_anno_shape_test 1 1 --auto-inline)
  set_tests_properties(host_j2_auto_inline_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  add_test(NAME host_j2_auto_between_test COMMAND j2_anno_shape_test 1 1 --auto-between)
  add_test(NAME host_j2_auto_between_missed_map_test COMMAND j2_anno_shape_test 1 1 --auto-between-missed-map)
  set_tests_properties(host_j2_auto_between_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  na_host_test(j2_route_test SOURCES j2_route_test.cpp)
  na_host_test(j2_msaa_resolve_test SOURCES j2_msaa_resolve_test.cpp LIBS host_dx12 dxgi)
  add_test(NAME host_j2_msaa_depth32_test COMMAND j2_msaa_resolve_test 2 --depth32)
  set_tests_properties(host_j2_msaa_depth32_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  foreach(samples 4 8 16)
    add_test(NAME host_j2_msaa${samples}_shape COMMAND j2_anno_shape_test ${samples})
    add_test(NAME host_j2_msaa${samples}_resolve COMMAND j2_msaa_resolve_test ${samples})
    add_test(NAME host_j2_msaa${samples}_depth32 COMMAND j2_msaa_resolve_test ${samples} --depth32)
    set_tests_properties(host_j2_msaa${samples}_shape host_j2_msaa${samples}_resolve host_j2_msaa${samples}_depth32
      PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
  endforeach()
  add_test(NAME host_j2_resolved_color_msaa_depth COMMAND j2_anno_shape_test 1 4)
  add_test(NAME host_j2_msaa_color_plain_depth COMMAND j2_anno_shape_test 4 1)
  add_test(NAME host_j2_depth24_scene COMMAND j2_anno_shape_test 1 1 --planes --depth24)
  add_test(NAME host_j2_depth24_inline_scene COMMAND j2_anno_shape_test 1 1 --inline --depth24)
  add_test(NAME host_j2_depth24_msaa_scene COMMAND j2_anno_shape_test 4 4 --planes --depth24)
  add_test(NAME host_j2_depth24_pixels COMMAND j2_msaa_resolve_test 1 --depth24)
  add_test(NAME host_j2_depth24_msaa_pixels COMMAND j2_msaa_resolve_test 4 --depth24)
  set_tests_properties(host_j2_depth24_scene host_j2_depth24_inline_scene host_j2_depth24_msaa_scene
    host_j2_depth24_pixels host_j2_depth24_msaa_pixels
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_j2_before_postprocess COMMAND j2_anno_shape_test 1 1 --post-reader)
  set_tests_properties(host_j2_resolved_color_msaa_depth host_j2_msaa_color_plain_depth host_j2_before_postprocess
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
endif()
if(NA_HAVE_NGX_LIB)
  if(NA_DLSS_DLL)
    add_custom_command(TARGET j2_anno_shape_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:j2_anno_shape_test>")
    foreach(samples 2 4 8)
      add_test(NAME host_j2_msaa${samples}_real COMMAND j2_anno_shape_test ${samples} ${samples} --real)
      set_tests_properties(host_j2_msaa${samples}_real PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    endforeach()
    add_test(NAME host_j2_post_entry_real_test COMMAND j2_anno_shape_test 1 1 --entry-real)
    add_test(NAME host_j2_depth24_real COMMAND j2_anno_shape_test 1 1 --real --depth24)
    set_tests_properties(host_j2_post_entry_real_test host_j2_depth24_real
      PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
  endif()
  na_host_test(dlss_real_test SOURCES dlss_real_test.cpp LIBS host_dlss dxgi
               ARGS "${CMAKE_CURRENT_BINARY_DIR}/dlss-real-test" LABELS "gpu;nvidia")
  add_test(NAME host_dlss_stationary_stability_test
           COMMAND dlss_real_test "${CMAKE_CURRENT_BINARY_DIR}/dlss-stationary-test" --stationary)
  set_tests_properties(host_dlss_stationary_stability_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
  # VARIANT jitter/ramp-after-restart: the wobble after a history restart, full jitter against the ramp.
  add_test(NAME host_dlss_restart_wobble_test
           COMMAND dlss_real_test "${CMAKE_CURRENT_BINARY_DIR}/dlss-restart-test" --restart-wobble)
  set_tests_properties(host_dlss_restart_wobble_test
    PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
  if(NA_DLSS_DLL)
    add_custom_command(TARGET dlss_real_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:dlss_real_test>")
  endif()
  # One DLSS feature at a time, made off the frame: switch times at a slow and a fast frame rate, the
  # features held, and the new feature's output against one made alone (dlss_backend PrepareFeature).
  na_host_test(dlss_switch_test SOURCES dlss_switch_test.cpp LIBS host_dlss dxgi
               ARGS "${CMAKE_CURRENT_BINARY_DIR}/dlss-switch-test" LABELS "gpu;nvidia")
  if(TEST host_dlss_switch_test)
    set_tests_properties(host_dlss_switch_test PROPERTIES TIMEOUT 300)
  endif()
  if(NA_DLSS_DLL)
    add_custom_command(TARGET dlss_switch_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:dlss_switch_test>")
  endif()
  # DLSS | FSR 3.1 switched while frames keep coming (More's choice; no restart): real NVIDIA runtime and
  # AMD's real FSR 3.1.6 files. Skips without the files (NA_FSR316_RUNTIME_DIR).
  na_host_test(upscaler_family_switch_test SOURCES upscaler_family_switch_test.cpp LIBS host_dlss dxgi
               ARGS "${CMAKE_CURRENT_BINARY_DIR}/upscaler-family-switch-test" LABELS "gpu;nvidia")
  if(TEST host_upscaler_family_switch_test)
    set_tests_properties(host_upscaler_family_switch_test PROPERTIES TIMEOUT 300)
  endif()
  if(NA_DLSS_DLL)
    add_custom_command(TARGET upscaler_family_switch_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:upscaler_family_switch_test>")
  endif()
  if(NA_FSR316_RUNTIME_DIR)
    add_custom_command(TARGET upscaler_family_switch_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:upscaler_family_switch_test>/fsr316"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              "${NA_FSR316_RUNTIME_DIR}/amd_fidelityfx_upscaler_dx12.dll"
              "${NA_FSR316_RUNTIME_DIR}/amd_fidelityfx_framegeneration_dx12.dll"
              "$<TARGET_FILE_DIR:upscaler_family_switch_test>/fsr316")
  endif()
endif()

if(NA_HAVE_NGX_LIB)
  # Gate 2 hardware session: REVIEW-G2-004 device loss with the real NGX runtime.
  na_host_test(dlss_device_loss_test SOURCES dlss_device_loss_test.cpp LIBS host_dlss d3d12 dxgi
               ARGS "${CMAKE_CURRENT_BINARY_DIR}/dlss-device-loss-test" LABELS "gpu;nvidia")
  if(NA_DLSS_DLL)
    add_custom_command(TARGET dlss_device_loss_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:dlss_device_loss_test>")
  endif()
endif()

# Gate 2 hardware session: FSR / XeSS jitter convention with their official
# runtimes. NA_UPSCALER_RUNTIME_DIR = folder with amd_fidelityfx_dx12.dll
# (or the loader) and libxess.dll; without it the test SKIPs.
set(NA_UPSCALER_RUNTIME_DIR "" CACHE PATH "Folder with the official FSR / XeSS runtime DLLs (hardware session)")
na_host_test(upscaler_jitter_test SOURCES upscaler_jitter_test.cpp LIBS d3d12 dxgi
             ARGS "${NA_UPSCALER_RUNTIME_DIR}" LABELS "gpu")
target_include_directories(upscaler_jitter_test SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/ffx-api")
target_include_directories(upscaler_jitter_test PRIVATE "${PROJECT_SOURCE_DIR}/src")

# C8a: H1 producers on a real device (WARP on CI).
na_host_test(observe_producers_test SOURCES observe_producers_test.cpp LIBS host_observe_producers dxgi)
na_host_test(observe_bookkeeping_test SOURCES observe_bookkeeping_test.cpp LIBS host_observe_producers d3d12 dxgi)
add_test(NAME host_observe_snapshot_budget_test COMMAND observe_snapshot_test --budget)
add_test(NAME host_observe_snapshot_suppression_test COMMAND observe_snapshot_test --suppression)
set_tests_properties(host_observe_snapshot_suppression_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
set_tests_properties(host_observe_snapshot_budget_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS host)
# Native DX11 route (WWII plan B1): the portable frame model of the DX11 input provider.
na_host_test(native11_frame_model_test SOURCES native11/frame_model_test.cpp)
if(TARGET host_native11)
  # The B1 provider on a synthetic DX11 game (hardware, else WARP): runs on the hosted runner.
  na_host_test(native11_provider_test SOURCES native11/provider_test.cpp LIBS host_native11 d3dcompiler)
  # Draw replay on the native DX11 route (native11/draw_replay.hpp): hardware, else WARP on the runner.
  na_host_test(native11_draw_replay_test SOURCES native11/draw_replay_test.cpp LIBS host_native11 d3d11 d3dcompiler)
  add_test(NAME host_native11_screen_check_warp_test COMMAND native11_provider_test --screen-check-warp)
  set_tests_properties(host_native11_screen_check_warp_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host")
  add_test(NAME host_native11_centered_scene_test COMMAND native11_provider_test --centered-scene)
  foreach(level quality performance post native)
    add_test(NAME host_native11_scaled_scene_${level}_test COMMAND native11_provider_test --scaled-scene-${level})
    set_tests_properties(host_native11_scaled_scene_${level}_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  endforeach()
  set_tests_properties(host_native11_centered_scene_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_native11_screen_check_test COMMAND native11_provider_test --screen-check)
  set_tests_properties(host_native11_screen_check_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  add_test(NAME host_native11_adaptive_screen_test COMMAND native11_provider_test --adaptive-screen)
  add_test(NAME host_native11_adaptive_screen_warp_test COMMAND native11_provider_test --adaptive-screen-warp)
  add_test(NAME host_native11_adaptive_screen_miss_test COMMAND native11_provider_test --adaptive-screen-miss)
  set_tests_properties(host_native11_adaptive_screen_test host_native11_adaptive_screen_warp_test host_native11_adaptive_screen_miss_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host")
  add_test(NAME host_native11_depth_reads_test COMMAND native11_provider_test --depth-reads)
  add_test(NAME host_native11_depth_reads_warp_test COMMAND native11_provider_test --depth-reads-warp)
  add_test(NAME host_native11_depth_reads_debug_test COMMAND native11_provider_test --depth-reads-debug)
  set_tests_properties(host_native11_depth_reads_test host_native11_depth_reads_warp_test host_native11_depth_reads_debug_test
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
  if(NA_HAVE_NGX_LIB AND NA_DLSS_DLL)
    na_host_test(native11_scaled_output_test SOURCES native11_scaled_output_test.cpp
      LIBS host_native_d3d11_shared host_dlss d3dcompiler ARGS "${CMAKE_CURRENT_BINARY_DIR}/native11-scaled-output" LABELS "gpu;nvidia")
    add_custom_command(TARGET native11_scaled_output_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:native11_scaled_output_test>")
    na_host_test(native11_dlaa_test SOURCES native11/provider_test.cpp LIBS host_dx12 LABELS "gpu;nvidia")
    target_compile_definitions(native11_dlaa_test PRIVATE NA_TEST_NATIVE_DLAA)
    foreach(route IN ITEMS direct proxy)
      add_test(NAME host_referee_switches_${route} COMMAND native11_dlaa_test --referee-switches)
      set_tests_properties(host_referee_switches_${route} PROPERTIES LABELS "host;gpu;nvidia" TIMEOUT 300 SKIP_RETURN_CODE 77)
    endforeach()
    set_tests_properties(host_referee_switches_direct PROPERTIES ENVIRONMENT "NA_TEST_PROXY_OFF=1")
    set_tests_properties(host_referee_switches_proxy PROPERTIES ENVIRONMENT "NA_TEST_PROXY_ON=1")
    # A DX11 game re-makes its swap-chain buffers while the presenter serves the chain (Frame Generation Off).
    add_test(NAME host_native11_dlaa_proxy_resize_test COMMAND native11_dlaa_test)
    set_tests_properties(host_native11_dlaa_proxy_resize_test PROPERTIES LABELS "host;gpu;nvidia" TIMEOUT 300 SKIP_RETURN_CODE 77 ENVIRONMENT "NA_TEST_PROXY_ON=1")
    add_test(NAME host_native11_dlaa_automatic_test COMMAND native11_dlaa_test --automatic)
    set_tests_properties(host_native11_dlaa_automatic_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    add_test(NAME host_native11_dlaa_camera_off_start_test COMMAND native11_dlaa_test --camera-off-start)
    add_test(NAME host_native11_replay_handoff_test COMMAND native11_dlaa_test --replay-handoff)
    # Measured motion by region on a DX11 game with no camera: layers scrolling by themselves, then an ordinary pan.
    add_test(NAME host_native11_layered_scroll_test COMMAND native11_dlaa_test --layered-scroll)
    set_tests_properties(host_native11_layered_scroll_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    set_tests_properties(host_native11_replay_handoff_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    # DLSS Quality / Performance on the native DX11 route: coarse shading on the scene draws (NVAPI), the shared
    # fold pass, DLAA on screen until the level is ready, then back to DLAA.
    add_test(NAME host_native11_fold_quality_test COMMAND native11_dlaa_test --fold-quality)
    add_test(NAME host_native11_fold_performance_test COMMAND native11_dlaa_test --fold-performance)
    # The same with no camera: motion measured, sampled at the kept pixels, the search on the folded picture.
    add_test(NAME host_native11_fold_quality_measured_test COMMAND native11_dlaa_test --fold-quality-measured)
    add_test(NAME host_native11_fold_performance_measured_test COMMAND native11_dlaa_test --fold-performance-measured)
    # The same with NVIDIA's optical flow switched on: its engine measures the level on the whole picture.
    add_test(NAME host_native11_fold_quality_measured_nvidia_test COMMAND native11_dlaa_test --fold-quality-measured-nvidia)
    add_test(NAME host_native11_fold_performance_measured_nvidia_test COMMAND native11_dlaa_test --fold-performance-measured-nvidia)
    set_tests_properties(host_native11_fold_quality_test host_native11_fold_performance_test host_native11_fold_quality_measured_test
      host_native11_fold_performance_measured_test host_native11_fold_quality_measured_nvidia_test host_native11_fold_performance_measured_nvidia_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    # Map overlays (lines, labels) drawn into the scene picture with the depth test off take the jitter
    # (jitter/scene-overlays; Hearts of Iron IV 2026-11-27), at DLAA, Quality and Performance; the interface stays put.
    add_test(NAME host_native11_overlay_jitter_test COMMAND native11_dlaa_test --overlay-jitter)
    add_test(NAME host_native11_overlay_jitter_quality_test COMMAND native11_dlaa_test --overlay-jitter-quality)
    add_test(NAME host_native11_overlay_jitter_performance_test COMMAND native11_dlaa_test --overlay-jitter-performance)
    set_tests_properties(host_native11_overlay_jitter_test host_native11_overlay_jitter_quality_test host_native11_overlay_jitter_performance_test
      PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    # Stage 3: live x2 on a DX11 game with the real nvngx_dlssg (NA_FG_SEARCH names its folder; skipped without it).
    add_test(NAME host_native11_fg_x2_test COMMAND native11_dlaa_test --fg-x2)
    add_test(NAME host_native11_fg_x2_fp16_test COMMAND native11_dlaa_test --fg-x2-fp16)
    # x2 together with a DLSS level: Frame Generation gets the level's folded depth and motion.
    add_test(NAME host_native11_fg_x2_quality_test COMMAND native11_dlaa_test --fg-x2-quality)
    add_test(NAME host_native11_fg_x2_performance_test COMMAND native11_dlaa_test --fg-x2-performance)
    set_tests_properties(host_native11_fg_x2_quality_test host_native11_fg_x2_performance_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    # x2 with map names drawn after the hand-over that move with a panning map (hudpaste/moves-with-scene),
    # at three pan speeds, and the same pasted the T2 way (hudpaste/screen-fixed) for the before figures.
    foreach(speed IN ITEMS slow mid fast)
      if(speed STREQUAL "mid")
        set(names_arg "--fg-x2-names")
      else()
        set(names_arg "--fg-x2-names-${speed}")
      endif()
      add_test(NAME host_native11_fg_x2_names_${speed}_test COMMAND native11_dlaa_test ${names_arg})
      add_test(NAME host_native11_fg_x2_names_${speed}_t2_test COMMAND native11_dlaa_test ${names_arg}-t2)
      set_tests_properties(host_native11_fg_x2_names_${speed}_test host_native11_fg_x2_names_${speed}_t2_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    endforeach()
    # The same in the automatic-API mode (graphics API found at the first present, proxy from chain creation),
    # an interface drawn through deferred contexts (x2 waits with the plain reason), and a chain made before the takeover.
    add_test(NAME host_native11_fg_hud_recovery_test COMMAND native11_dlaa_test --fg-hud-recovery)
    set_tests_properties(host_native11_fg_hud_recovery_test PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    add_test(NAME host_native11_fg_x3_model_test COMMAND native11_dlaa_test --fg-x3-model)
    add_test(NAME host_native11_fg_x3_model_menu_test COMMAND native11_dlaa_test --fg-x3-model-menu)
    set_tests_properties(host_native11_fg_x3_model_test host_native11_fg_x3_model_menu_test PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    add_test(NAME host_native11_fg_x2_auto_test COMMAND native11_dlaa_test --fg-x2-auto)
    add_test(NAME host_native11_fg_x2_auto_deferred_hud_test COMMAND native11_dlaa_test --fg-x2-auto-deferred-hud)
    add_test(NAME host_native11_fg_x2_auto_deferred_hud_mixed_test COMMAND native11_dlaa_test --fg-x2-auto-deferred-hud-mixed)
    add_test(NAME host_native11_fg_x2_auto_late_chain_test COMMAND native11_dlaa_test --fg-x2-auto-late-chain)
    set_tests_properties(host_native11_fg_x2_test host_native11_fg_x2_fp16_test host_native11_fg_x2_auto_test
      host_native11_fg_x2_auto_deferred_hud_test host_native11_fg_x2_auto_deferred_hud_mixed_test host_native11_fg_x2_auto_late_chain_test
      PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    set_tests_properties(host_native11_dlaa_camera_off_start_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    # First-time set-up beside the game (core/first_setup.hpp): from a cold start the game keeps drawing, no
    # DLAA call holds its thread, and DLAA then arrives (Crusader Kings III froze on this, 2026-11-27).
    add_test(NAME host_native11_dlaa_first_setup_test COMMAND native11_dlaa_test --first-setup)
    set_tests_properties(host_native11_dlaa_first_setup_test PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    # The same two phases with NVIDIA's optical flow offered first (its vectors feed the measurement; its
    # set-up must not hold the game's thread either).
    add_test(NAME host_native11_dlaa_first_setup_nvidia_flow_test COMMAND native11_dlaa_test --first-setup-nvidia)
    add_test(NAME host_native11_dlaa_camera_off_start_nvidia_flow_test COMMAND native11_dlaa_test --camera-off-start-nvidia)
    set_tests_properties(host_native11_dlaa_first_setup_nvidia_flow_test host_native11_dlaa_camera_off_start_nvidia_flow_test
      PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    foreach(layout direct post measured uav mrt)
      add_test(NAME host_native11_world_${layout}_test COMMAND native11_dlaa_test --world-${layout})
      set_tests_properties(host_native11_world_${layout}_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
      # The same with the game's chain presented through our queue, as packages with Frame Generation install it
      # (Crusader Kings III, 2026-12-01: the screen proof never completed there and every level fell to the Fold).
      add_test(NAME host_native11_world_${layout}_proxy_test COMMAND native11_dlaa_test --world-${layout})
      set_tests_properties(host_native11_world_${layout}_proxy_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia" ENVIRONMENT "NA_TEST_PROXY_ON=1")
    endforeach()
    add_test(NAME host_native11_world_mrt_late_write_test COMMAND native11_dlaa_test --world-mrt-late-write)
    set_tests_properties(host_native11_world_mrt_late_write_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    add_test(NAME host_native11_world_memory_test
      COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/native11/world_memory_test.ps1"
        -Fixture "$<TARGET_FILE:native11_dlaa_test>")
    set_tests_properties(host_native11_world_memory_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    add_test(NAME host_native11_dlaa_adaptive_screen_test COMMAND native11_dlaa_test --adaptive-screen)
    add_test(NAME host_native11_dlaa_rotating_lighting_test COMMAND native11_dlaa_test --lit-role)
    add_test(NAME host_native11_dlaa_rotating_padded_lighting_test COMMAND native11_dlaa_test --lit-role-padded)
    add_test(NAME host_native11_dlaa_rotating_reused_depth_test COMMAND native11_dlaa_test --lit-role-reused-depth)
    add_test(NAME host_native11_dlaa_route_trial_test COMMAND native11_dlaa_test --lit-role-trial)
    add_test(NAME host_native11_dlaa_route_trial_reused_depth_test COMMAND native11_dlaa_test --lit-role-trial-reused-depth)
    add_test(NAME host_native11_dlaa_route_trial_disagreeing_scene_test COMMAND native11_dlaa_test --lit-role-trial-disagreeing-scene)
    add_test(NAME host_native11_dlaa_parity_lighting_test COMMAND native11_dlaa_test --lit-role-parity)
    add_test(NAME host_native11_dlaa_composition_recovery_test COMMAND native11_dlaa_test --composition-recovery)
    set_tests_properties(host_native11_dlaa_composition_recovery_test host_native11_dlaa_rotating_lighting_test host_native11_dlaa_rotating_padded_lighting_test
      host_native11_dlaa_rotating_reused_depth_test host_native11_dlaa_route_trial_test
      host_native11_dlaa_route_trial_reused_depth_test host_native11_dlaa_route_trial_disagreeing_scene_test host_native11_dlaa_parity_lighting_test
      PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    set_tests_properties(host_native11_dlaa_adaptive_screen_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
    add_custom_command(TARGET native11_dlaa_test POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:native11_dlaa_test>")
    # The same test with DLSS in the 64-bit companion program: the route every 32-bit game takes.
    # It is the only place the consumer's two-list companion path, sharpening after the companion,
    # and a picture copied into the shared colour run outside a game.
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
      add_dependencies(native11_dlaa_test NeuralAliasDlaa64)
      add_custom_command(TARGET native11_dlaa_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:NeuralAliasDlaa64>" "$<TARGET_FILE_DIR:native11_dlaa_test>")
      add_test(NAME host_native11_dlaa_companion_test COMMAND native11_dlaa_test)
      set_tests_properties(host_native11_dlaa_companion_test PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77
        LABELS "host;gpu;nvidia" ENVIRONMENT "NA_DLAA_COMPANION=1")
      # Gap audit 2026-11-21 item 12: the Referee's own verdicts with DLSS in the companion.
      # Each binds the prepared inputs, the companion's result and the accepted screen to one
      # frame, and its refusal cases (disagreeing scene, unrelated pair) are the same as in-process.
      add_test(NAME host_native11_dlaa_route_trial_companion_test COMMAND native11_dlaa_test --lit-role-trial)
      add_test(NAME host_native11_dlaa_route_trial_disagreeing_scene_companion_test COMMAND native11_dlaa_test --lit-role-trial-disagreeing-scene)
      add_test(NAME host_native11_dlaa_parity_lighting_companion_test COMMAND native11_dlaa_test --lit-role-parity)
      set_tests_properties(host_native11_dlaa_route_trial_companion_test
        host_native11_dlaa_route_trial_disagreeing_scene_companion_test host_native11_dlaa_parity_lighting_companion_test
        PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia" ENVIRONMENT "NA_DLAA_COMPANION=1")
      add_test(NAME host_native11_dlaa_camera_off_start_companion_test COMMAND native11_dlaa_test --camera-off-start)
      set_tests_properties(host_native11_dlaa_camera_off_start_companion_test PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77
        LABELS "host;gpu;nvidia" ENVIRONMENT "NA_DLAA_COMPANION=1")
    endif()
  elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
    # Gap audit 2026-11-21 item 12: the real 32-bit arrangement. A Win32 host never links the
    # DLSS library; DLSS runs in the 64-bit companion. Before running, put NeuralAliasDlaa64.exe
    # (from an x64 build of the same commit) and nvngx_dlss.dll beside native11_dlaa_test.exe.
    # These are the same on-screen Referee cases the x64 build runs with NA_DLAA_COMPANION=1.
    na_host_test(native11_dlaa_test SOURCES native11/provider_test.cpp LIBS host_dx12 LABELS "gpu;nvidia")
    target_compile_definitions(native11_dlaa_test PRIVATE NA_TEST_NATIVE_DLAA)
    add_test(NAME host_native11_dlaa_win32_route_trial_test COMMAND native11_dlaa_test --lit-role-trial)
    add_test(NAME host_native11_dlaa_win32_route_trial_disagreeing_scene_test COMMAND native11_dlaa_test --lit-role-trial-disagreeing-scene)
    add_test(NAME host_native11_dlaa_win32_parity_lighting_test COMMAND native11_dlaa_test --lit-role-parity)
    set_tests_properties(host_native11_dlaa_win32_route_trial_test host_native11_dlaa_win32_route_trial_disagreeing_scene_test
      host_native11_dlaa_win32_parity_lighting_test
      PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77 LABELS "host;gpu;nvidia")
  endif()
endif()
# C8b: a frame with known passes must come back as exactly those ops (ABI 0.2).
na_host_test(observe_passes_test SOURCES observe_passes_test.cpp LIBS host_observe_producers d3d12 d3dcompiler dxgi)
# C9: constant-buffer snapshots at submission (app-sync-unknown).
na_host_test(observe_snapshot_test SOURCES observe_snapshot_test.cpp LIBS host_observe_producers d3d12 dxgi)
# C9b: asynchronous resource content samples (A2-R03).
na_host_test(observe_sample_test SOURCES observe_sample_test.cpp LIBS host_observe_producers d3d12 dxgi)
na_host_test(depth_carried_state_test SOURCES depth_carried_state_test.cpp LIBS host_observe_producers d3d12 dxgi)
na_host_test(depth_prelock_mark_test SOURCES depth_prelock_mark_test.cpp LIBS host_observe_producers d3d12 dxgi)
na_host_test(depth_private_sync_test SOURCES depth_private_sync_test.cpp LIBS host_dx12 d3d12 dxgi)

# C7a: FSR 3.1+ interception against a stand-in FidelityFX runtime DLL.
add_library(ffx_stub SHARED ffx_stub.cpp)
set_target_properties(ffx_stub PROPERTIES PREFIX "")
target_include_directories(ffx_stub SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/ffx-api")
target_link_libraries(ffx_stub PRIVATE abundance_options)
na_host_test(ffx_intercept_test SOURCES ffx_intercept_test.cpp LIBS host_upscalers dxgi
             ARGS "$<TARGET_FILE:ffx_stub>")
add_dependencies(ffx_intercept_test ffx_stub)

# C7b: XeSS interception against a stand-in libxess.dll (built from our ABI).
add_library(xess_stub SHARED xess_stub.cpp)
set_target_properties(xess_stub PROPERTIES PREFIX "")
target_link_libraries(xess_stub PRIVATE abundance_options d3d12)
na_host_test(xess_intercept_test SOURCES xess_intercept_test.cpp LIBS host_upscalers dxgi
             ARGS "$<TARGET_FILE:xess_stub>")
add_dependencies(xess_intercept_test xess_stub)
# Our XeSS declarations vs Intel's official headers (compile-time checks).
if(NA_XESS_INCLUDE AND EXISTS "${NA_XESS_INCLUDE}/xess/xess_d3d12.h")
  na_host_test(xess_abi_test SOURCES xess_abi_test.cpp LIBS d3d12)
  target_include_directories(xess_abi_test SYSTEM PRIVATE "${NA_XESS_INCLUDE}")
endif()

# Gate 2 R-302: watcher registration vs. loader notifications (no deadlock).
na_host_test(module_watch_test SOURCES module_watch_test.cpp LIBS host_upscalers
             ARGS "$<TARGET_FILE:sl_interposer_real>" "$<TARGET_FILE:ffx_stub>")
add_dependencies(module_watch_test sl_interposer_real ffx_stub)
set_tests_properties(host_module_watch_test PROPERTIES TIMEOUT 60)

na_host_test(tsushima_apply_test SOURCES tsushima_apply_test.cpp
  ${PROJECT_SOURCE_DIR}/src/host_dx12/adapters/tsushima/apply.cpp LIBS host_dx12)
target_compile_definitions(tsushima_apply_test PRIVATE NA_TSUSHIMA_APPLY_TEST=1)
na_host_test(tsushima_locator_test SOURCES tsushima_locator_test.cpp LIBS minhook)
na_host_test(native_scale_test SOURCES native_scale_test.cpp
  ${PROJECT_SOURCE_DIR}/src/host_dx12/scale/native_control.cpp LIBS host_scale)
target_compile_definitions(native_scale_test PRIVATE NA_NATIVE_SCALE_TEST=1)
na_host_test(unreal_apply_test SOURCES unreal_apply_test.cpp
  ${PROJECT_SOURCE_DIR}/src/host_dx12/adapters/unreal/screen_percentage.cpp LIBS host_dx12)
target_compile_definitions(unreal_apply_test PRIVATE NA_UNREAL_APPLY_TEST=1)

na_host_test(unreal_locator_test SOURCES unreal_locator_test.cpp LIBS host_dx12)

add_test(NAME host_overlay_late_queue_test COMMAND overlay_test --warp --late-queue)
add_test(NAME host_overlay_late_queue_hardware_test COMMAND overlay_test --hardware --late-queue)
set_tests_properties(host_overlay_late_queue_test host_overlay_late_queue_hardware_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")

add_test(NAME host_overlay_start_contention_test COMMAND overlay_test --warp --busy-install)
set_tests_properties(host_overlay_start_contention_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")

add_test(NAME host_overlay_boundary_test COMMAND overlay_test --warp --boundary)
add_test(NAME host_overlay_boundary_hardware_test COMMAND overlay_test --hardware --boundary)
set_tests_properties(host_overlay_boundary_test host_overlay_boundary_hardware_test PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77 LABELS "host;gpu")

add_test(NAME host_overlay_bootstrap_recovery_test COMMAND overlay_bootstrap_test --recovery)
set_tests_properties(host_overlay_bootstrap_recovery_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")

# Reviewed ownership stage 1: failed menu cannot stop host queue/discovery work.
add_test(NAME host_overlay_menu_failure_test COMMAND overlay_bootstrap_test --menu-failure)
set_tests_properties(host_overlay_menu_failure_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")
na_host_test(presenter_ownership_test SOURCES presenter_ownership_test.cpp LIBS host_dx12 user32)
# Live Frame Generation T2 HUD paste on the GPU equals the CPU reference (WARP when no GPU).
na_host_test(fg_hud_paste_test SOURCES fg_hud_paste_test.cpp LIBS host_dx12 d3d12 dxgi LABELS gpu)
# VARIANT hudpaste/moves-with-scene: interface anchored to a panning map placed at the generated picture's time.
na_host_test(fg_hud_move_test SOURCES fg_hud_move_test.cpp LIBS host_dx12 d3d12 dxgi d3dcompiler LABELS gpu)
# Live x2 still-area steadying equals the reference shader; motion fill and dead zone (WARP when no GPU).
na_host_test(fg_steady_pass_test SOURCES fg_steady_pass_test.cpp LIBS host_dx12 d3d12 dxgi d3dcompiler LABELS gpu)
# Live Frame Generation: the HUD sheet state at the final draw from same-recording barriers only (WARP).
na_host_test(fg_sheet_state_test SOURCES fg_sheet_state_test.cpp LIBS host_dx12 d3d12 dxgi)
# Frame Generation's depth and motion copies are released only once the graphics card finished the lists
# using them (another count or model chosen while it is on; CK3 0cd3a02b device removal).
na_host_test(fg_input_release_test SOURCES fg_input_release_test.cpp LIBS host_dx12 d3d12 dxgi LABELS "gpu")
na_host_test(display_independent_present_test SOURCES display_independent_present_test.cpp LIBS host_dx12 user32)
na_host_test(fullscreen_resize_test SOURCES fullscreen_resize_test.cpp LIBS host_dx12 user32 na_native_present_foreign)
add_custom_command(TARGET fullscreen_resize_test POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:na_native_present_foreign>
    $<TARGET_FILE_DIR:fullscreen_resize_test> VERBATIM)
add_test(NAME host_sl_boundary_terminal_attach_test COMMAND sl_boundary_test --terminal-attach)
set_tests_properties(host_sl_boundary_terminal_attach_test PROPERTIES TIMEOUT 20 LABELS host)
add_test(NAME host_overlay_menu_create_failure_test COMMAND overlay_bootstrap_test --menu-create-failure)
set_tests_properties(host_overlay_menu_create_failure_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")

add_test(NAME host_overlay_optional_input_test COMMAND overlay_bootstrap_test --optional-input)
set_tests_properties(host_overlay_optional_input_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")
add_test(NAME host_sl_boundary_optional_conflict_test COMMAND sl_boundary_test --optional-conflict)
set_tests_properties(host_sl_boundary_optional_conflict_test PROPERTIES TIMEOUT 20 LABELS host)

na_host_test(session_ownership_test SOURCES session_ownership_test.cpp LIBS host_dx12 user32)

add_test(NAME host_overlay_cursor_cleanup_test COMMAND overlay_bootstrap_test --cursor-cleanup)
set_tests_properties(host_overlay_cursor_cleanup_test PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "host;gpu")

if(NA_HAVE_NVRHI AND NA_HAVE_NGX_SDK)
  add_test(NAME host_nr_nvrhi_test COMMAND nr_queue_test --nvrhi)
  set_tests_properties(host_nr_nvrhi_test PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "host;gpu")
endif()

if(NA_HAVE_NVRHI AND NA_HAVE_NGX_SDK)
  add_test(NAME host_j2_nvrhi_test COMMAND j2_live_test --nvrhi)
  set_tests_properties(host_j2_nvrhi_test PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS "host;gpu")
endif()

# A measuring tool, not a test: replays a saved DLAA capture through DLSS on this machine's card with
# one input changed at a time (see the head of the source). Built everywhere so the hosted build
# compiles it; it only runs where an RTX card, the NGX library and the DLSS runtime are present.
# Carried from PR 145 (gap audit 2026-11-21 item 3) so the active line holds the only copy no longer.
add_executable(dlss_capture_replay dlss_capture_replay.cpp)
target_link_libraries(dlss_capture_replay PRIVATE abundance_options host_dlss dxgi d3d12)
target_include_directories(dlss_capture_replay PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
if(NA_DLSS_DLL AND EXISTS "${NA_DLSS_DLL}")
  add_custom_command(TARGET dlss_capture_replay POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:dlss_capture_replay>")
endif()

# Offline proof for Frame Generation (NGX feature 11) through our own module on a saved capture (see the head
# of the source). Not a CTest: it only runs where an RTX card, the NGX library and the runtime are present.
add_executable(fg_capture_replay fg_capture_replay.cpp)
target_link_libraries(fg_capture_replay PRIVATE abundance_options host_dx12 version dxgi d3d12)
target_include_directories(fg_capture_replay PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
