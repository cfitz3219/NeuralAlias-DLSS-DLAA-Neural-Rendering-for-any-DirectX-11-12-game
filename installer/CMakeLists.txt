# The desktop installer (construction/docs/INSTALLER-BUILD-PLAN.md, sections 9 and 10): a small program whose window is the
# approved glass design, drawn by WebView2. It is never loaded by a game.
#   installer/core    library search, program-file reading, install detection (portable, tested everywhere)
#   installer/app     the Windows program around the window
#   installer/ui      the window itself (the approved page, wired to the program)
#   installer/engine  the install / uninstall step and Report a Bug, as PowerShell (same transaction as the test packages)
add_library(na_installer_core STATIC core/json.cpp core/pe.cpp core/library.cpp)
target_include_directories(na_installer_core PUBLIC core)
if(MSVC)
  target_compile_options(na_installer_core PRIVATE /W4 /permissive- /utf-8)
else()
  target_compile_options(na_installer_core PRIVATE -Wall -Wextra)
endif()

add_executable(installer_core_test ${CMAKE_CURRENT_SOURCE_DIR}/../construction/tests/installer/installer_core_test.cpp)
target_link_libraries(installer_core_test PRIVATE na_installer_core)
if(MSVC)
  target_compile_options(installer_core_test PRIVATE /W4 /permissive- /utf-8)
endif()
add_test(NAME installer_core COMMAND installer_core_test)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  return()
endif()

# Microsoft's WebView2 SDK (headers and the small static loader; BSD-style licence, see third_party/README.md).
# Fetched at configure time, pinned by version and fingerprint, never committed.
set(NA_WEBVIEW2_VERSION "1.0.2903.40")
set(NA_WEBVIEW2_SHA256 "ef128016dd1e51c59178c827ed5b8aa3322c57afa8675d930f8109505542ad74")
set(NA_WEBVIEW2_DIR "${CMAKE_BINARY_DIR}/_deps/webview2-${NA_WEBVIEW2_VERSION}" CACHE PATH "Unpacked Microsoft.Web.WebView2 package")
if(NOT EXISTS "${NA_WEBVIEW2_DIR}/build/native/include/WebView2.h")
  set(_zip "${CMAKE_BINARY_DIR}/_deps/webview2-${NA_WEBVIEW2_VERSION}.zip")
  file(DOWNLOAD "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/${NA_WEBVIEW2_VERSION}" "${_zip}"
       EXPECTED_HASH SHA256=${NA_WEBVIEW2_SHA256} STATUS _status TLS_VERIFY ON)
  list(GET _status 0 _code)
  if(_code EQUAL 0)
    file(ARCHIVE_EXTRACT INPUT "${_zip}" DESTINATION "${NA_WEBVIEW2_DIR}")
  else()
    file(REMOVE "${_zip}")
  endif()
endif()
if(NOT EXISTS "${NA_WEBVIEW2_DIR}/build/native/include/WebView2.h")
  message(WARNING "Desktop installer: the WebView2 SDK could not be fetched (${_status}); NeuralAliasInstaller is not built. Everything else builds as usual.")
  return()
endif()

add_executable(NeuralAliasInstaller WIN32 app/main.cpp app/installer.manifest app/installer.rc)
target_compile_options(NeuralAliasInstaller PRIVATE /W4 /permissive- /utf-8)
target_include_directories(NeuralAliasInstaller SYSTEM PRIVATE "${NA_WEBVIEW2_DIR}/build/native/include")
target_link_libraries(NeuralAliasInstaller PRIVATE na_installer_core
  "${NA_WEBVIEW2_DIR}/build/native/x64/WebView2LoaderStatic.lib" dwmapi dxgi dxguid uuid shell32 propsys ole32 advapi32 version user32 gdi32)
target_link_options(NeuralAliasInstaller PRIVATE /ENTRY:wWinMainCRTStartup)
# The window's files travel beside the program.
add_custom_target(na_installer_assets
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/ui" "$<TARGET_FILE_DIR:NeuralAliasInstaller>/ui"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/engine" "$<TARGET_FILE_DIR:NeuralAliasInstaller>/engine"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/catalog.json" "$<TARGET_FILE_DIR:NeuralAliasInstaller>/catalog.json"
  VERBATIM)
add_dependencies(NeuralAliasInstaller na_installer_assets)
