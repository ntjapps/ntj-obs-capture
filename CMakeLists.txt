cmake_minimum_required(VERSION 3.16)
project(ntj-obs-capture VERSION 0.1.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(NTJ_BUILD_PLUGIN "Build the OBS plugin (needs libobs)" ON)
option(NTJ_BUILD_TESTS "Build the unit tests" ON)
option(NTJ_BUILD_HEADLESS_TEST "Build the headless libobs tests (Linux)" OFF)
# When libobs has no CMake package: its headers, the frontend API header, and what to link. Windows (cross build): import
# libraries made from obs.dll and obs-frontend-api.dll. macOS: the libraries of the OBS app itself.
set(NTJ_OBS_INCLUDE_DIR "" CACHE STRING "Directories with obs-module.h and obs-frontend-api.h")
set(NTJ_OBS_IMPORT_LIB "" CACHE FILEPATH "Import library for obs.dll")
set(NTJ_FRONTEND_IMPORT_LIB "" CACHE FILEPATH "Import library for obs-frontend-api.dll")

find_package(Threads REQUIRED)

# The NTJ Doctor (src/doctor, see docs/doctor.md). It is copied unchanged into the other NTJ plugins.
# doctor_core has no libobs calls; doctor_obs (below) is the part that talks to libobs.
# It knows Windows and Linux. What it asks macOS is in a file next to it, so that the copied files stay as they are.
if(APPLE)
  set(NTJ_DOCTOR_SYSINFO src/platform/doctor_sysinfo_mac.cpp)
else()
  set(NTJ_DOCTOR_SYSINFO src/doctor/sysinfo.cpp)
endif()
add_library(doctor_core STATIC
  src/doctor/json.cpp
  src/doctor/text.cpp
  src/doctor/section.cpp
  src/doctor/owner.cpp
  src/doctor/encoders.cpp
  src/doctor/estimate.cpp
  src/doctor/verdict.cpp
  src/doctor/measure_plan.cpp
  src/doctor/measure_store.cpp
  src/doctor/view.cpp
  ${NTJ_DOCTOR_SYSINFO})
target_include_directories(doctor_core PUBLIC src)
target_compile_options(doctor_core PRIVATE -Wall -Wextra)
if(NOT WIN32)
  # Each plugin has its own copy of the doctor; none may be taken for another one's.
  target_compile_options(doctor_core PRIVATE -fvisibility=hidden)
endif()
target_link_libraries(doctor_core PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(doctor_core PUBLIC advapi32)
endif()

add_library(ntj_capture_core STATIC src/logic.cpp src/pacing.cpp src/scale_kernels.cpp src/scale_packed.cpp src/doctor_section.cpp src/switch_log.cpp src/safe_file.cpp
  src/dock/panel_text.cpp)
target_include_directories(ntj_capture_core PUBLIC src)
target_compile_options(ntj_capture_core PRIVATE -Wall -Wextra)
target_link_libraries(ntj_capture_core PUBLIC Threads::Threads doctor_core)

if(NTJ_BUILD_TESTS)
  enable_testing()
  add_executable(unit_tests tests/unit_tests.cpp)
  target_compile_options(unit_tests PRIVATE -Wall -Wextra)
  target_link_libraries(unit_tests PRIVATE ntj_capture_core)
  add_test(NAME unit_tests COMMAND unit_tests)
  add_executable(platform_test tests/platform_test.cpp)
  target_compile_options(platform_test PRIVATE -Wall -Wextra)
  target_link_libraries(platform_test PRIVATE ntj_capture_core)
  add_test(NAME platform_test COMMAND platform_test)
  add_executable(packed_tests tests/packed_tests.cpp)
  target_compile_options(packed_tests PRIVATE -Wall -Wextra)
  target_link_libraries(packed_tests PRIVATE ntj_capture_core)
  add_test(NAME packed_tests COMMAND packed_tests)
  add_executable(panel_text_test src/dock/tests/panel_text_test.cpp)
  target_compile_options(panel_text_test PRIVATE -Wall -Wextra)
  target_link_libraries(panel_text_test PRIVATE ntj_capture_core)
  add_test(NAME panel_text_test COMMAND panel_text_test)
  add_executable(switch_log_test tests/switch_log_test.cpp)
  target_compile_options(switch_log_test PRIVATE -Wall -Wextra)
  target_link_libraries(switch_log_test PRIVATE ntj_capture_core)
  add_test(NAME switch_log_test COMMAND switch_log_test)
endif()

if(NTJ_BUILD_PLUGIN OR NTJ_BUILD_HEADLESS_TEST)
  if(NTJ_OBS_INCLUDE_DIR AND NTJ_OBS_IMPORT_LIB)
    add_library(obs_for_plugin SHARED IMPORTED)
    set_target_properties(obs_for_plugin PROPERTIES
      IMPORTED_LOCATION "${NTJ_OBS_IMPORT_LIB}"
      IMPORTED_IMPLIB "${NTJ_OBS_IMPORT_LIB}"
      INTERFACE_INCLUDE_DIRECTORIES "${NTJ_OBS_INCLUDE_DIR}")
    add_library(frontend_for_plugin SHARED IMPORTED)
    set_target_properties(frontend_for_plugin PROPERTIES
      IMPORTED_LOCATION "${NTJ_FRONTEND_IMPORT_LIB}"
      IMPORTED_IMPLIB "${NTJ_FRONTEND_IMPORT_LIB}"
      INTERFACE_INCLUDE_DIRECTORIES "${NTJ_OBS_INCLUDE_DIR}")
  else()
    find_package(libobs REQUIRED)
    find_package(obs-frontend-api REQUIRED)
    add_library(obs_for_plugin INTERFACE)
    target_link_libraries(obs_for_plugin INTERFACE OBS::libobs)
    add_library(frontend_for_plugin INTERFACE)
    target_link_libraries(frontend_for_plugin INTERFACE OBS::obs-frontend-api)
  endif()

  add_library(doctor_obs STATIC src/doctor/collect.cpp src/doctor/measure.cpp src/doctor/doctor.cpp)
  target_compile_options(doctor_obs PRIVATE -Wall -Wextra)
  if(NOT WIN32)
    target_compile_options(doctor_obs PRIVATE -fvisibility=hidden)
  endif()
  # The frontend is linked by whoever uses it: the plugin links OBS's, the tests link a stand-in.
  target_link_libraries(doctor_obs PUBLIC doctor_core obs_for_plugin frontend_for_plugin)
endif()

if(NTJ_BUILD_PLUGIN)
  configure_file(src/version.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/version.hpp @ONLY)

  add_library(ntj-obs-capture MODULE
    src/plugin-main.cpp
    src/session.cpp
    src/settings.cpp
    src/own_sound.cpp
    src/frame_tap.cpp
    src/switch_log_obs.cpp
    src/doctor_provider.cpp
    src/dock/dock_host.cpp)
  set_target_properties(ntj-obs-capture PROPERTIES PREFIX "")
  target_include_directories(ntj-obs-capture PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
  target_compile_options(ntj-obs-capture PRIVATE -Wall -Wextra)
  target_link_libraries(ntj-obs-capture PRIVATE ntj_capture_core doctor_obs obs_for_plugin frontend_for_plugin)

  if(WIN32)
    target_link_options(ntj-obs-capture PRIVATE
      -static -static-libgcc -static-libstdc++
      ${CMAKE_CURRENT_SOURCE_DIR}/src/exports.def)
    target_link_libraries(ntj-obs-capture PRIVATE user32)
  else()
    target_compile_options(ntj-obs-capture PRIVATE -fvisibility=hidden)
    if(APPLE)
      enable_language(OBJCXX)
      target_sources(ntj-obs-capture PRIVATE src/platform/activity_mac.mm)
      set_source_files_properties(src/platform/activity_mac.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
      # Foundation: activity_mac.mm; CoreFoundation: the message boxes
      target_link_libraries(ntj-obs-capture PRIVATE "-framework Foundation" "-framework CoreFoundation")
    endif()
  endif()

  if(APPLE)
    # A bundle, as OBS wants it: <name>.plugin/Contents/MacOS/<name>, without an ending. OBS's own libraries are found through
    # the OBS app that loads it. packaging/macos/build.sh adds the panel, signs it and makes the package.
    set_target_properties(ntj-obs-capture PROPERTIES SUFFIX "" BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "")
    set(NTJ_BUNDLE ntj-obs-capture.plugin/Contents)
    configure_file(packaging/macos/Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist @ONLY)
    install(TARGETS ntj-obs-capture LIBRARY DESTINATION ${NTJ_BUNDLE}/MacOS)
    install(DIRECTORY data/ DESTINATION ${NTJ_BUNDLE}/Resources)
    install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ${NTJ_BUNDLE}/Resources)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist DESTINATION ${NTJ_BUNDLE})
  else()
    # OBS 33 reads <name>/<name>.dll and <name>/data.
    if(WIN32)
      set(NTJ_BINARY_DIR ntj-obs-capture)
    else()
      set(NTJ_BINARY_DIR ntj-obs-capture/bin/64bit)
    endif()
    install(TARGETS ntj-obs-capture
      LIBRARY DESTINATION ${NTJ_BINARY_DIR}
      RUNTIME DESTINATION ${NTJ_BINARY_DIR})
    install(DIRECTORY data/ DESTINATION ntj-obs-capture/data)
    # The licences ask that these texts go with the program.
    install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ntj-obs-capture)
  endif()
endif()

if(NTJ_BUILD_HEADLESS_TEST)
  find_library(X11_LIBRARY X11 REQUIRED)

  # Stands in for libobs-frontend-api (same soname). Loaded first, through LD_LIBRARY_PATH.
  add_library(fake_frontend SHARED tests/fake_frontend.cpp)
  set_target_properties(fake_frontend PROPERTIES
    OUTPUT_NAME obs-frontend-api
    VERSION 30 SOVERSION 30
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fake)
  target_link_libraries(fake_frontend PRIVATE obs_for_plugin)
  target_compile_options(fake_frontend PRIVATE -Wall -Wextra)

  add_library(obs_bench STATIC tests/obs_bench.cpp)
  target_include_directories(obs_bench PUBLIC tests)
  target_compile_options(obs_bench PRIVATE -Wall -Wextra)
  target_link_libraries(obs_bench PUBLIC obs_for_plugin ${X11_LIBRARY} Threads::Threads)

  # the panel DLL without Qt, to try how the plugin loads it, calls it and lets it go
  add_library(stub_panel MODULE src/dock/tests/stub_panel.cpp)
  set_target_properties(stub_panel PROPERTIES PREFIX "")
  target_compile_options(stub_panel PRIVATE -Wall -Wextra -fvisibility=hidden)

  add_executable(headless_test tests/headless_test.cpp tests/scaler_stub.cpp)
  target_compile_options(headless_test PRIVATE -Wall -Wextra)
  target_link_libraries(headless_test PRIVATE ntj_capture_core obs_bench fake_frontend ${CMAKE_DL_LIBS})

  # The part of the switching log that listens to OBS, in a real libobs (no window; the frontend is the stand-in).
  add_executable(switch_log_obs_test tests/switch_log_obs_test.cpp src/switch_log_obs.cpp)
  target_include_directories(switch_log_obs_test PRIVATE src tests)
  target_compile_options(switch_log_obs_test PRIVATE -Wall -Wextra)
  target_link_libraries(switch_log_obs_test PRIVATE ntj_capture_core obs_bench fake_frontend)

  # The real plugin with the switching log, in a real libobs: cuts, Studio Mode, the pictures of the files, a crash, the cost.
  add_executable(switch_log_e2e_test tests/switch_log_e2e_test.cpp)
  target_compile_options(switch_log_e2e_test PRIVATE -Wall -Wextra)
  target_link_libraries(switch_log_e2e_test PRIVATE obs_bench fake_frontend)

  add_executable(tap_test tests/tap_test.cpp tests/scaler_stub.cpp src/frame_tap.cpp)
  target_include_directories(tap_test PRIVATE src)
  # GCC 15 at -O3 cannot see that Plane[4] is filled before it is read in tests/tap_test.cpp (make_base)
  target_compile_options(tap_test PRIVATE -Wall -Wextra -Wno-error=maybe-uninitialized)
  target_link_libraries(tap_test PRIVATE ntj_capture_core obs_bench ${CMAKE_DL_LIBS})
endif()
