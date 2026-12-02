# The glass Home menu (overlay/glass) is drawn with RmlUi; FreeType turns Poise into glyphs.
# Both are pinned, permissively licensed and built from source as static libraries with our
# runtime setting. Nothing is installed and no sample, test or plugin is built.
#   RmlUi 6.3      MIT                       github.com/mikke89/RmlUi
#   FreeType 2.13.3 FreeType License (BSD-like) github.com/freetype/freetype
include(FetchContent)
set(na_saved_shared "${BUILD_SHARED_LIBS}")
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW) # their older cmake_minimum_required must still honour CMAKE_MSVC_RUNTIME_LIBRARY
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW) # plain variables below override their option() defaults

# FreeType with no optional codecs: Poise is a plain TrueType font.
set(FT_DISABLE_ZLIB ON)
set(FT_DISABLE_BZIP2 ON)
set(FT_DISABLE_PNG ON)
set(FT_DISABLE_HARFBUZZ ON)
set(FT_DISABLE_BROTLI ON)
set(SKIP_INSTALL_ALL ON)
FetchContent_Declare(Freetype
  GIT_REPOSITORY https://github.com/freetype/freetype.git
  GIT_TAG 534ad3456055ee1f65ecde3bcf22a656a31514d1 # VER-2-13-3
  OVERRIDE_FIND_PACKAGE)
FetchContent_MakeAvailable(Freetype)
if(NOT TARGET Freetype::Freetype)
  add_library(Freetype::Freetype ALIAS freetype)
endif()

set(RMLUI_SAMPLES OFF)
set(RMLUI_FONT_ENGINE "freetype")
set(RMLUI_PRECOMPILED_HEADERS ON)
set(RMLUI_COMPILER_OPTIONS OFF) # keep our own flags off their sources and theirs off ours
FetchContent_Declare(na_rmlui
  GIT_REPOSITORY https://github.com/mikke89/RmlUi.git
  GIT_TAG ba95ffe8bfb6370efb2cdcca927eaad4710c5413) # 6.3
FetchContent_MakeAvailable(na_rmlui)
set(BUILD_SHARED_LIBS "${na_saved_shared}")
if(MSVC)
  target_compile_options(freetype PRIVATE /W0)
  target_compile_options(rmlui_core PRIVATE /W3 /MP)
endif()
