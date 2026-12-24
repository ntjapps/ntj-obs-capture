cmake_minimum_required(VERSION 3.16)
project(ntj-obs-capture VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(NTJ_BUILD_PLUGIN "Build the OBS plugin (needs libobs)" ON)
option(NTJ_BUILD_TESTS "Build the unit tests" ON)
option(NTJ_BUILD_HEADLESS_TEST "Build the headless libobs test (Linux)" OFF)
# For a cross build: the libobs headers and an import library for obs.dll.
set(NTJ_OBS_INCLUDE_DIR "" CACHE PATH "Directory with obs-module.h")
set(NTJ_OBS_IMPORT_LIB "" CACHE FILEPATH "Import library for obs.dll")

find_package(Threads REQUIRED)

add_library(ntj_capture_core STATIC src/decision.cpp src/http.cpp src/poller.cpp)
target_include_directories(ntj_capture_core PUBLIC src)
target_compile_options(ntj_capture_core PRIVATE -Wall -Wextra)
target_link_libraries(ntj_capture_core PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(ntj_capture_core PUBLIC ws2_32)
endif()

if(NTJ_BUILD_TESTS)
  enable_testing()
  add_executable(unit_tests tests/unit_tests.cpp)
  target_compile_options(unit_tests PRIVATE -Wall -Wextra)
  target_link_libraries(unit_tests PRIVATE ntj_capture_core)
  add_test(NAME unit_tests COMMAND unit_tests)
endif()

if(NTJ_BUILD_PLUGIN OR NTJ_BUILD_HEADLESS_TEST)
  if(NTJ_OBS_INCLUDE_DIR AND NTJ_OBS_IMPORT_LIB)
    add_library(obs_for_plugin SHARED IMPORTED)
    set_target_properties(obs_for_plugin PROPERTIES
      IMPORTED_LOCATION "${NTJ_OBS_IMPORT_LIB}"
      IMPORTED_IMPLIB "${NTJ_OBS_IMPORT_LIB}"
      INTERFACE_INCLUDE_DIRECTORIES "${NTJ_OBS_INCLUDE_DIR}")
  else()
    find_package(libobs REQUIRED)
    add_library(obs_for_plugin INTERFACE)
    target_link_libraries(obs_for_plugin INTERFACE OBS::libobs)
  endif()
endif()

if(NTJ_BUILD_PLUGIN)
  configure_file(src/version.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp @ONLY)

  add_library(ntj-obs-capture MODULE
    src/plugin-main.cpp
    src/mcam-source.cpp
    src/phone_client.cpp
    src/status_json.cpp)
  set_target_properties(ntj-obs-capture PROPERTIES PREFIX "")
  target_include_directories(ntj-obs-capture PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
  target_compile_options(ntj-obs-capture PRIVATE -Wall -Wextra)
  target_link_libraries(ntj-obs-capture PRIVATE ntj_capture_core obs_for_plugin)

  if(WIN32)
    target_link_options(ntj-obs-capture PRIVATE
      -static -static-libgcc -static-libstdc++
      ${CMAKE_CURRENT_SOURCE_DIR}/src/exports.def)
  else()
    target_compile_options(ntj-obs-capture PRIVATE -fvisibility=hidden)
  endif()

  # OBS 33 reads <name>/<name>.dll and <name>/data. It still accepts <name>/bin/64bit, the only layout
  # that older versions know, but calls it a legacy location.
  if(WIN32)
    set(NTJ_BINARY_DIR ntj-obs-capture)
  else()
    set(NTJ_BINARY_DIR ntj-obs-capture/bin/64bit)
  endif()
  install(TARGETS ntj-obs-capture
    LIBRARY DESTINATION ${NTJ_BINARY_DIR}
    RUNTIME DESTINATION ${NTJ_BINARY_DIR})
  install(DIRECTORY data/ DESTINATION ntj-obs-capture/data)
endif()

if(NTJ_BUILD_HEADLESS_TEST)
  add_executable(headless_test tests/headless_test.cpp)
  target_compile_options(headless_test PRIVATE -Wall -Wextra)
  find_library(X11_LIBRARY X11 REQUIRED)
  target_link_libraries(headless_test PRIVATE ntj_capture_core obs_for_plugin ${X11_LIBRARY})

  add_executable(srt_test tests/srt_test.cpp)
  target_compile_options(srt_test PRIVATE -Wall -Wextra)
  target_link_libraries(srt_test PRIVATE ntj_capture_core obs_for_plugin ${X11_LIBRARY})
endif()
