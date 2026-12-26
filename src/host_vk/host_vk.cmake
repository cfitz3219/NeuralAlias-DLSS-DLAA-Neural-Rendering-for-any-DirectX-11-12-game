# Vulkan host layer. Built on Windows and
# Linux. The layer needs only the Vulkan headers (the loader loads it; it never
# links the loader). The synthetic-game test needs the loader and a Vulkan
# driver (CI: Mesa lavapipe), so it is added only where the loader is found.
set(NA_VULKAN_INCLUDE "" CACHE PATH "Vulkan-Headers include dir (vulkan/vulkan.h); found or fetched when empty")
find_package(Vulkan QUIET)
if(NA_VULKAN_INCLUDE)
  add_library(na_vulkan_headers INTERFACE)
  target_include_directories(na_vulkan_headers SYSTEM INTERFACE "${NA_VULKAN_INCLUDE}")
elseif(TARGET Vulkan::Headers)
  add_library(na_vulkan_headers INTERFACE)
  target_link_libraries(na_vulkan_headers INTERFACE Vulkan::Headers)
else()
  # Khronos headers (Apache-2.0 / MIT), fetched at configure time, never committed.
  include(FetchContent)
  FetchContent_Declare(na_vk_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG v1.3.275
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(na_vk_headers)
  add_library(na_vulkan_headers INTERFACE)
  target_link_libraries(na_vulkan_headers INTERFACE Vulkan::Headers)
endif()

set(NA_VK_DLSS_SRC src/host_vk/vk_dlss_stub.cpp)
if(WIN32 AND NA_HAVE_NGX_LIB)
  set(NA_VK_DLSS_SRC src/host_vk/vk_dlss_ngx.cpp)
endif()
# The glass Home menu on Vulkan (src/host_vk/menu): the DX11/DX12 menu's own document and view
# (src/host_dx12/overlay/glass: menu.rml, glass_view) with a Vulkan drawing part. RmlUi + FreeType
# as pinned in cmake/rmlui.cmake (already included on Windows for the DX menu).
if(NOT TARGET rmlui_core)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON) # they end up inside the layer's shared library
  include(cmake/rmlui.cmake)
endif()
set(NA_VK_MENU_PLATFORM_SRC src/host_vk/menu/vk_menu_input_none.cpp)
if(WIN32)
  set(NA_VK_MENU_PLATFORM_SRC src/host_vk/menu/vk_menu_input_win.cpp src/core/gamepad/pad_reader_win.cpp)
endif()
add_library(host_vk_menu STATIC
  src/host_dx12/overlay/glass/glass_view.cpp
  src/host_vk/menu/glass_vk_renderer.cpp
  src/host_vk/menu/vk_menu.cpp
  ${NA_VK_MENU_PLATFORM_SRC})
get_target_property(NA_VK_RMLUI_INCLUDES rmlui_core INTERFACE_INCLUDE_DIRECTORIES)
target_include_directories(host_vk_menu SYSTEM PRIVATE ${NA_VK_RMLUI_INCLUDES}) # their headers are not held to our warnings
target_link_libraries(host_vk_menu PUBLIC abundance_options na_vulkan_headers PRIVATE RmlUi::Core)
set_target_properties(host_vk_menu PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(WIN32)
  target_link_libraries(host_vk_menu PRIVATE minhook)
endif()
if(MSVC)
  target_compile_definitions(host_vk_menu PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# On Windows the fonts and the menu document travel inside the DLL (the same resource file as the
# DX DLL: src/host_dx12/overlay/poise.rc.in); elsewhere (tests) they are read from the source tree.
set(NA_VK_RESOURCES "")
if(WIN32)
  set(NA_VK_RESOURCES "${NA_UI_RESOURCES}")
endif()
add_library(NeuralAliasVulkan MODULE src/host_vk/vk_layer.cpp src/host_dx12/capture/picture_file.cpp ${NA_VK_DLSS_SRC} ${NA_VK_RESOURCES})
target_link_libraries(NeuralAliasVulkan PRIVATE abundance_options na_vulkan_headers host_vk_menu ${CMAKE_DL_LIBS})
target_compile_definitions(host_vk_menu PRIVATE NA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
set_target_properties(NeuralAliasVulkan PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(WIN32)
  target_link_libraries(NeuralAliasVulkan PRIVATE ole32 oleaut32 windowscodecs)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(NeuralAliasVulkan PRIVATE Threads::Threads)
endif()
if(WIN32 AND NA_HAVE_NGX_LIB)
  target_include_directories(NeuralAliasVulkan SYSTEM PRIVATE "${NA_NGX_SDK_INCLUDE}")
  if(EXISTS "${NA_NGX_LIB_DEBUG}")
    target_link_libraries(NeuralAliasVulkan PRIVATE "$<IF:$<CONFIG:Debug>,${NA_NGX_LIB_DEBUG},${NA_NGX_LIB}>")
  else()
    target_link_libraries(NeuralAliasVulkan PRIVATE "${NA_NGX_LIB}")
  endif()
endif()
if(WIN32 AND NA_HAVE_NGX_SDK)
  # Compile-checks the NGX Vulkan code whenever the SDK headers exist (CI's SDK job).
  add_library(host_vk_ngx_check STATIC src/host_vk/vk_dlss_ngx.cpp)
  target_link_libraries(host_vk_ngx_check PRIVATE abundance_options na_vulkan_headers)
  target_include_directories(host_vk_ngx_check SYSTEM PRIVATE "${NA_NGX_SDK_INCLUDE}")
endif()

# The layer's manifest beside it. Registered as an implicit layer by
# the deploy script; tests enable it by name through VK_LAYER_PATH.
if(WIN32)
  # Backslash on Windows: the loader hands this text to LoadLibrary as it is, and "./x.dll" is
  # refused (error 87). A layer that fails to load makes vkCreateInstance fail for EVERY Vulkan
  # program of this user, so this line matters far beyond our own game.
  set(NA_VK_LIB ".\\\\NeuralAliasVulkan.dll")
else()
  set(NA_VK_LIB "./libNeuralAliasVulkan.so")
endif()
# library_arch: a loader of the other bitness skips the layer instead of trying to load it.
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(NA_VK_ARCH "64")
else()
  set(NA_VK_ARCH "32")
endif()
file(GENERATE OUTPUT "$<TARGET_FILE_DIR:NeuralAliasVulkan>/NeuralAliasVulkan.json" CONTENT
"{
  \"file_format_version\": \"1.2.1\",
  \"layer\": {
    \"name\": \"VK_LAYER_NEURALALIAS_host\",
    \"type\": \"GLOBAL\",
    \"library_path\": \"${NA_VK_LIB}\",
    \"library_arch\": \"${NA_VK_ARCH}\",
    \"api_version\": \"1.3.275\",
    \"implementation_version\": \"1\",
    \"description\": \"NeuralAlias: DLSS for Vulkan games. Does nothing unless NeuralAliasHost.ini beside the game has [vulkan] enabled=1.\",
    \"functions\": { \"vkNegotiateLoaderLayerInterfaceVersion\": \"vkNegotiateLoaderLayerInterfaceVersion\" },
    \"disable_environment\": { \"DISABLE_NEURALALIAS_VK\": \"1\" }
  }
}
")
