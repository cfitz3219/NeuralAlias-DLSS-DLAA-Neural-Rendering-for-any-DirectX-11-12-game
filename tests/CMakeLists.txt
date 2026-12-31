# Automatic tests that need no game and no graphics card (tests/README.md). They run on every push and
# finish in seconds: ctest -L unit. Each unit/<name>_test.cpp is one program, named here or it does not run.
find_package(Threads REQUIRED)
set(NA_UNIT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/unit")

function(na_unit_test name) # further arguments: source files the test needs beside its own
  add_executable(na_unit_${name} "${NA_UNIT_DIR}/${name}_test.cpp" ${ARGN})
  target_link_libraries(na_unit_${name} PRIVATE abundance_options Threads::Threads)
  set_target_properties(na_unit_${name} PROPERTIES FOLDER tests RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
  add_test(NAME unit.${name} COMMAND na_unit_${name})
  set_tests_properties(unit.${name} PROPERTIES LABELS unit TIMEOUT 240)
endfunction()

foreach(name
    anisotropic_auto asked_for bind_time block_watch camera_admission camera_fit_basis camera_interloper capture_codec
    capture_decoder capture_retention capture_validity consumer_anchor consumer_profile controller_menu cpu_split cursor_clip
    depth_direction depth_unjitter dlss_order door dxbc_inputs effect_history flow_candidates flow_fixture_pictures fold_shading frame_history
    frame_model frame_pacer game_motion home_key host_observe_abi
    input_pacer insertion_trace j2_route jitter_domain jitter_writes last_frame_copy lens_watch live_frame_gen live_judge load_wait material_cache_index
    material_manifest_reader matrix_candidates msaa_choice native11_camera_pick native11_sampler_policy native11_split_camera
    native11_texture_policy native11_viewport_jitter neighbour_motion ordinary_return pass_map picture_handover pipeline_store post_entry present_timed
    projection_window queue_occurrences reader_slots_lock referee referee_camera_search referee_coordinator referee_coverage
    referee_dropout referee_flow_ladder referee_inquiry referee_kind referee_ledger referee_look_budget
    referee_painter referee_promises referee_rest referee_restarts referee_scene_switch
    history_line laid_over_census late_overlay picture_log picture_stamp referee_world_check relative_camera replay_budget
    replay_governor replay_match replay_movers resize_loop retry_ladder same_picture sample_acquisition scene_pick scene_selection
    scene_exposure scene_viewport screen_depth_reader screen_motion see_through signal_candidates size_ladder small_draw_cover small_table
    source_follow stall_watch submission_evidence submission_order surface_motion switch_gap taa_one_picture taa_own_sample
    taa_shift temporal_jitter texture_bias texture_subresources_v1 universal_heuristics upscaler_choice upscaler_report world_depth)
  na_unit_test(${name})
endforeach()
# These use the program's own compiled parts.
foreach(name camera_tracker motion_arbiter referee_camera_trust total_motion)
  na_unit_test(${name})
  target_link_libraries(na_unit_${name} PRIVATE abundance_core)
endforeach()
na_unit_test(installer_switches)
target_compile_definitions(na_unit_installer_switches PRIVATE
  NA_INSTALLER_PAGE="${PROJECT_SOURCE_DIR}/installer/ui/index.html")
na_unit_test(installer_scope)
target_compile_definitions(na_unit_installer_scope PRIVATE
  NA_INSTALLER_ENGINE="${PROJECT_SOURCE_DIR}/installer/engine/na-engine.ps1")
na_unit_test(recordings)
target_compile_definitions(na_unit_recordings PRIVATE NA_RECORDINGS="${CMAKE_CURRENT_SOURCE_DIR}/recordings")
na_unit_test(size_controller "${PROJECT_SOURCE_DIR}/src/host_dx12/native_present/size_controller.cpp")
na_unit_test(told_size "${PROJECT_SOURCE_DIR}/src/host_dx12/native_present/size_controller.cpp")
na_unit_test(game_hue)
na_unit_test(small_window "${PROJECT_SOURCE_DIR}/src/host_dx12/native_present/small_window.cpp")
na_unit_test(lens_gate "${PROJECT_SOURCE_DIR}/src/host_dx12/native_present/small_window.cpp"
  "${PROJECT_SOURCE_DIR}/src/host_dx12/native_present/size_controller.cpp")
foreach(name hostile_inputs installer_core installer_promises)
  na_unit_test(${name})
  target_link_libraries(na_unit_${name} PRIVATE na_installer_core)
endforeach()
# Times locks against each other: other tests beside it would change what it measures.
set_tests_properties(unit.reader_slots_lock PROPERTIES RUN_SERIAL TRUE)

if(WIN32) # the install script itself, on made-up game folders
  add_test(NAME unit.install_step COMMAND powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass
    -File "${CMAKE_CURRENT_SOURCE_DIR}/installer/install_step_test.ps1" -Engine "${PROJECT_SOURCE_DIR}/installer/engine/na-engine.ps1")
  set_tests_properties(unit.install_step PROPERTIES LABELS unit TIMEOUT 240)
endif()

find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND) # the check of a finished download
  add_test(NAME unit.check_package COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/release/check_package_test.py")
  set_tests_properties(unit.check_package PROPERTIES LABELS unit TIMEOUT 60)
endif()

if(TARGET host_dlss) # the gate in front of DLSS and FSR, Windows only
  na_unit_test(dlss_inputs)
  target_link_libraries(na_unit_dlss_inputs PRIVATE host_dlss)
endif()
if(WIN32) # names the picture formats of DirectX; reads x64 code with MinHook's reader
  na_unit_test(color_space)
  na_unit_test(refusal_guard)
  target_link_libraries(na_unit_refusal_guard PRIVATE minhook)
endif()
if(TARGET host_settings) # settings files of earlier versions, and the start after a crash, Windows only
  foreach(name settings_files careful_start)
    na_unit_test(${name})
    target_link_libraries(na_unit_${name} PRIVATE host_settings)
  endforeach()
endif()

if(TARGET NeuralAliasDXGI) # a program that starts with our dxgi.dll beside it, Windows only
  na_unit_test(dxgi_start)
  target_link_libraries(na_unit_dxgi_start PRIVATE dxgi)
  # A folder of its own: any other program beside our dxgi.dll would load it too.
  set(_start_dir "${CMAKE_CURRENT_BINARY_DIR}/dxgi_start/$<CONFIG>")
  set_target_properties(na_unit_dxgi_start PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_start_dir}")
  add_custom_command(TARGET na_unit_dxgi_start POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
    "$<TARGET_FILE:NeuralAliasDXGI>" "${_start_dir}/dxgi.dll" VERBATIM)
  add_dependencies(na_unit_dxgi_start NeuralAliasDXGI)
endif()

# A test file nobody registered would sit here and never run.
file(GLOB _unit_files CONFIGURE_DEPENDS "${NA_UNIT_DIR}/*_test.cpp")
foreach(file ${_unit_files})
  get_filename_component(name "${file}" NAME_WE)
  string(REGEX REPLACE "_test$" "" name "${name}")
  if(NOT TARGET na_unit_${name} AND NOT name MATCHES "^(color_space|refusal_guard|dlss_inputs|settings_files|careful_start|dxgi_start)$")
    message(FATAL_ERROR "tests/unit/${name}_test.cpp is not registered in tests/CMakeLists.txt, so it would never run.")
  endif()
endforeach()
