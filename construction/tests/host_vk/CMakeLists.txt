# Vulkan layer tests. A small Vulkan "game" (shadow pass, scene with a
# camera uniform buffer, mid-scene copy, tonemap read, HUD, present) runs under
# the real layer, with copy_test=2 standing in for DLSS. Needs the Vulkan loader
# and a driver (CI: Mesa lavapipe, a CPU Vulkan driver); exit 77 = skipped.
if(NOT TARGET Vulkan::Vulkan)
  message(STATUS "Vulkan layer test: no Vulkan loader found, test not built")
  return()
endif()
add_executable(vk_layer_test vk_layer_test.cpp)
target_include_directories(vk_layer_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
target_link_libraries(vk_layer_test PRIVATE abundance_options Vulkan::Vulkan ${CMAKE_DL_LIBS})
if(MSVC)
  target_compile_options(vk_layer_test PRIVATE /wd4100)
  target_compile_definitions(vk_layer_test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_dependencies(vk_layer_test NeuralAliasVulkan)
set(vk_test_modes plain jitter motion flip dynamic cuts menu levels fold reject hdr)
if(WIN32)
  target_link_libraries(vk_layer_test PRIVATE d3d11 d3dcompiler)
  list(APPEND vk_test_modes sharpen)
endif()
if(WIN32 AND NA_HAVE_NGX_LIB AND EXISTS "${NA_DLSS_DLL}")
  add_custom_command(TARGET vk_layer_test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${NA_DLSS_DLL}" "$<TARGET_FILE_DIR:NeuralAliasVulkan>")
endif()
foreach(mode IN LISTS vk_test_modes)
  add_test(NAME vk_layer_synthetic_game_${mode}
           COMMAND vk_layer_test "$<TARGET_FILE_DIR:NeuralAliasVulkan>" "${CMAKE_CURRENT_BINARY_DIR}" ${mode})
  set_tests_properties(vk_layer_synthetic_game_${mode} PROPERTIES TIMEOUT 480 SKIP_RETURN_CODE 77 LABELS "host")
endforeach()
