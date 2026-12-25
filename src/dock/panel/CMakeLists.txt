# The side panel: a small Qt DLL next to the plugin. A project of its own, because on Windows it is built with
# Microsoft's compiler against the Qt of OBS (build-panel.ps1), and the plugin with mingw-w64. On macOS it is built against
# the Qt of OBS too (packaging/macos/build.sh), on Linux against the Qt of the distribution, which OBS uses there.
cmake_minimum_required(VERSION 3.16)
project(ntj-panel LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

set(NTJ_PANEL_NAME "" CACHE STRING "File name of the panel without extension: <plugin>-panel")
option(NTJ_PANEL_TESTS "Build the tests of the panel" OFF)
option(NTJ_PANEL_TRY_DRIVER "Build the test-only OBS module that tries the panel in a real OBS" OFF)
if(NOT NTJ_PANEL_NAME)
  message(FATAL_ERROR "set -DNTJ_PANEL_NAME=<plugin>-panel")
endif()

find_package(Qt6 REQUIRED COMPONENTS Widgets)

if(MSVC)
  # Warnings of Qt's and Microsoft's own headers (<...>) are not ours.
  add_compile_options(/W4 /WX /EHsc /permissive- /Zc:__cplusplus /utf-8 /guard:cf /external:anglebrackets /external:W0)
  # the DLL names its .pdb without the folder of the machine that built it
  add_link_options(/guard:cf /Brepro /INCREMENTAL:NO /PDBALTPATH:%_PDB%)
else()
  add_compile_options(-Wall -Wextra)
endif()
add_compile_definitions(QT_NO_CAST_FROM_ASCII QT_NO_KEYWORDS)

set(panel_sources panel_widget.cpp panel_exports.cpp)

add_library(ntj_panel MODULE ${panel_sources})
set_target_properties(ntj_panel PROPERTIES PREFIX "" OUTPUT_NAME "${NTJ_PANEL_NAME}" CXX_VISIBILITY_PRESET hidden)
# Qt comes with the OBS that loads it: no folder of the machine that built it goes into the file
set_target_properties(ntj_panel PROPERTIES BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "")
if(APPLE)
  set_target_properties(ntj_panel PROPERTIES SUFFIX "")
endif()
target_link_libraries(ntj_panel PRIVATE Qt6::Widgets)

if(NTJ_PANEL_TESTS)
  add_executable(panel_text_test ../tests/panel_text_test.cpp ../panel_text.cpp)
  add_executable(panel_test ../tests/panel_test.cpp ${panel_sources})
  target_link_libraries(panel_test PRIVATE Qt6::Widgets)
endif()

if(NTJ_PANEL_TRY_DRIVER)
  add_library(obs_driver MODULE ../try/obs_driver.cpp)
  set_target_properties(obs_driver PROPERTIES PREFIX "" BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "")
  if(APPLE)
    set_target_properties(obs_driver PROPERTIES SUFFIX "")
  endif()
  target_link_libraries(obs_driver PRIVATE Qt6::Widgets)
endif()
