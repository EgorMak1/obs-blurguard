cmake_minimum_required(VERSION 3.28)

project(BlurGuard VERSION 0.6.5 LANGUAGES CXX)

option(CENSOR_CORE_ONLY "Build the timeline checks without OBS" OFF)
option(BG_NV12_EXPERIMENT "Use the experimental NV12 delay buffer with BGRA fallback" ON)
option(OBS_CENSOR_TEST_BUILD "Build the separate deterministic diagnostic module" OFF)

function(censor_compile target)
  target_compile_features(${target} PRIVATE cxx_std_20)
  if(MSVC)
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4;/utf-8;/permissive->)
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()
endfunction()

include(CTest)
if(BUILD_TESTING)
  add_executable(timeline-check tests/timeline.cpp)
  target_include_directories(timeline-check PRIVATE src)
  censor_compile(timeline-check)
  add_test(NAME timeline COMMAND timeline-check)
endif()

if(CENSOR_CORE_ONLY)
  return()
endif()
if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "BlurGuard requires Windows x64 and the Microsoft C++ toolchain.")
endif()

# The Windows template links a MODULE against OBS::libobs. Resolve that target
# against the pinned OBS release so the DLL is linked to the exact runtime tested.
include(cmake/obs-release.cmake)
enable_language(RC)

if(BUILD_TESTING)
  add_executable(audio-offset-probe EXCLUDE_FROM_ALL tests/audio-offset.cpp)
  target_include_directories(audio-offset-probe PRIVATE src)
  target_link_libraries(audio-offset-probe PRIVATE OBS::libobs)
  censor_compile(audio-offset-probe)
  add_executable(audio-sync-check tests/audio-sync.cpp)
  target_include_directories(audio-sync-check PRIVATE src)
  target_link_libraries(audio-sync-check PRIVATE OBS::libobs)
  censor_compile(audio-sync-check)
  add_test(NAME audio-sync COMMAND "${CMAKE_COMMAND}" -E env
    --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit" "$<TARGET_FILE:audio-sync-check>")
  set_tests_properties(audio-sync PROPERTIES TIMEOUT 10)
  add_executable(shared-options-check tests/shared-options.cpp)
  target_include_directories(shared-options-check PRIVATE src)
  target_link_libraries(shared-options-check PRIVATE OBS::libobs)
  censor_compile(shared-options-check)
  add_test(NAME shared-options COMMAND "${CMAKE_COMMAND}" -E env
    --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit" "$<TARGET_FILE:shared-options-check>")
  set_tests_properties(shared-options PROPERTIES TIMEOUT 10)
endif()

set(module obs-censor)
if(OBS_CENSOR_TEST_BUILD)
  set(module obs-censor-test)
endif()
set(PLUGIN_AUTHOR "BlurGuard")
string(TIMESTAMP CURRENT_YEAR "%Y")
configure_file(cmake/windows/resources/resource.rc.in "${module}.rc")
add_library(${module} MODULE src/plugin.cpp "${CMAKE_CURRENT_BINARY_DIR}/${module}.rc")
target_link_libraries(${module} PRIVATE OBS::libobs d3d11 dxgi)
target_include_directories(${module} PRIVATE "${censor_obs_source}/frontend/api")
censor_compile(${module})

if(BG_NV12_EXPERIMENT)
  add_compile_definitions(BG_NV12_BUFFER)
  if(BUILD_TESTING)
    add_executable(nv12-buffer-check tests/nv12-buffer.cpp)
    target_include_directories(nv12-buffer-check PRIVATE src)
    target_link_libraries(nv12-buffer-check PRIVATE OBS::libobs)
    censor_compile(nv12-buffer-check)
    add_test(NAME nv12-buffer COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
      "$<TARGET_FILE:nv12-buffer-check>" "${CMAKE_CURRENT_SOURCE_DIR}/data/nv12-buffer.effect")
    set_tests_properties(nv12-buffer PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77
      WORKING_DIRECTORY "${censor_obs_runtime}/bin/64bit")
  endif()
endif()

if(OBS_CENSOR_TEST_BUILD)
  target_compile_definitions(${module} PRIVATE OBS_CENSOR_TEST_BUILD=1)
  if(BUILD_TESTING)
    add_executable(obs-pixels tests/obs-pixels.cpp)
    target_link_libraries(obs-pixels PRIVATE OBS::libobs)
    censor_compile(obs-pixels)
    add_test(NAME obs-pixels COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
      "$<TARGET_FILE:obs-pixels>" "$<TARGET_FILE:${module}>" "${CMAKE_CURRENT_SOURCE_DIR}/data" monitor)
    set_tests_properties(obs-pixels PROPERTIES TIMEOUT 35
      WORKING_DIRECTORY "${censor_obs_runtime}/bin/64bit")
    add_test(NAME obs-pixels-no-effect COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
      "$<TARGET_FILE:obs-pixels>" "$<TARGET_FILE:${module}>" "${CMAKE_CURRENT_BINARY_DIR}/no-effect" fallback)
    set_tests_properties(obs-pixels-no-effect PROPERTIES TIMEOUT 35
      WORKING_DIRECTORY "${censor_obs_runtime}/bin/64bit")
    add_test(NAME obs-pixels-blackout COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
      "$<TARGET_FILE:obs-pixels>" "$<TARGET_FILE:${module}>" "${CMAKE_CURRENT_SOURCE_DIR}/data" blackout)
    set_tests_properties(obs-pixels-blackout PROPERTIES TIMEOUT 35
      WORKING_DIRECTORY "${censor_obs_runtime}/bin/64bit")
    add_test(NAME obs-pixels-independent COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
      "$<TARGET_FILE:obs-pixels>" "$<TARGET_FILE:${module}>" "${CMAKE_CURRENT_SOURCE_DIR}/data" independent)
    set_tests_properties(obs-pixels-independent PROPERTIES TIMEOUT 20
      WORKING_DIRECTORY "${censor_obs_runtime}/bin/64bit")
  endif()
else()
  include(cmake/directml.cmake)
  find_package(Qt6 6.11.1 EXACT REQUIRED COMPONENTS Widgets
    PATHS "${CMAKE_CURRENT_SOURCE_DIR}/.deps/obs-qt-2026-10-23-x64")
  target_sources(${module} PRIVATE src/status-dock.cpp src/release-check.cpp)
  target_link_libraries(${module} PRIVATE Qt6::Widgets winhttp wintrust version)
  set(BG_PUBLISHER_SHA256 "" CACHE STRING "SHA-256 of trusted Authenticode leaf certificate (DER)")
  string(LENGTH "${BG_PUBLISHER_SHA256}" pin_length)
  if(NOT pin_length EQUAL 0 AND (NOT pin_length EQUAL 64 OR NOT BG_PUBLISHER_SHA256 MATCHES "^[0-9a-fA-F]+$"))
    message(FATAL_ERROR "Invalid BlurGuard publisher certificate fingerprint")
  endif()
  add_compile_definitions(BG_PUBLISHER_SHA256="${BG_PUBLISHER_SHA256}")
  add_compile_definitions(BG_VERSION="${PROJECT_VERSION}-beta.2")
  target_sources(${module} PRIVATE src/detector.cpp src/diagnostics.cpp src/diagnostics-export.cpp)
  target_link_libraries(${module} PRIVATE Censor::DirectML bcrypt pdh psapi)
  install(FILES ${censor_runtime_files} DESTINATION "${module}")
  install(FILES "${censor_ort_dir}/LICENSE" DESTINATION "${module}/licenses" RENAME ONNX-Runtime-LICENSE.txt)
  install(FILES "${censor_ort_dir}/ThirdPartyNotices.txt" DESTINATION "${module}/licenses" RENAME ONNX-Runtime-Notices.txt)
  install(FILES "${censor_dml_dir}/LICENSE.txt" DESTINATION "${module}/licenses" RENAME DirectML-LICENSE.txt)
  install(FILES "${censor_dml_dir}/ThirdPartyNotices.txt" DESTINATION "${module}/licenses" RENAME DirectML-Notices.txt)
  if(BUILD_TESTING)
    add_library(obs-diagnostics-control MODULE EXCLUDE_FROM_ALL tests/obs-diagnostics-control.cpp)
    target_link_libraries(obs-diagnostics-control PRIVATE OBS::libobs)
    censor_compile(obs-diagnostics-control)
    add_executable(status-dock-check tests/status-dock.cpp)
    target_include_directories(status-dock-check PRIVATE src)
    censor_compile(status-dock-check)
    add_test(NAME status-dock COMMAND status-dock-check)
    add_executable(session-panel-check tests/session-panel.cpp src/status-dock.cpp src/release-check.cpp)
    target_include_directories(session-panel-check PRIVATE src "${censor_obs_source}/frontend/api")
    target_link_libraries(session-panel-check PRIVATE OBS::libobs Qt6::Widgets bcrypt winhttp wintrust version)
    censor_compile(session-panel-check)
    add_test(NAME session-panel COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
      "QT_QPA_PLATFORM=minimal" "QT_QPA_PLATFORM_PLUGIN_PATH=${censor_obs_runtime}/bin/64bit/platforms"
      "$<TARGET_FILE:session-panel-check>")
    set_tests_properties(session-panel PROPERTIES TIMEOUT 15)
    add_executable(diagnostics-check tests/diagnostics.cpp src/diagnostics.cpp src/diagnostics-export.cpp)
    target_include_directories(diagnostics-check PRIVATE src)
    target_link_libraries(diagnostics-check PRIVATE OBS::libobs pdh psapi dxgi)
    censor_compile(diagnostics-check)
    add_test(NAME diagnostics COMMAND "${CMAKE_COMMAND}" -E env
      --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit" "$<TARGET_FILE:diagnostics-check>")
    set_tests_properties(diagnostics PROPERTIES TIMEOUT 10)
    add_executable(obs-locales tests/obs-locales.cpp)
    target_include_directories(obs-locales PRIVATE src)
    target_link_libraries(obs-locales PRIVATE OBS::libobs)
    censor_compile(obs-locales)
    foreach(locale IN ITEMS ru-RU en-US de-DE)
      add_test(NAME "obs-locale-${locale}" COMMAND "${CMAKE_COMMAND}" -E env
        --modify "PATH=path_list_prepend:${censor_obs_runtime}/bin/64bit"
        --modify "PATH=path_list_prepend:${ort_native}"
        --modify "PATH=path_list_prepend:${censor_dml_dir}/bin/x64-win"
        "$<TARGET_FILE:obs-locales>" "$<TARGET_FILE:${module}>" "${CMAKE_CURRENT_SOURCE_DIR}/data" "${locale}")
      set_tests_properties("obs-locale-${locale}" PROPERTIES TIMEOUT 15
        WORKING_DIRECTORY "${censor_obs_runtime}/bin/64bit")
    endforeach()
  endif()
  if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/benchmark-detector.cpp")
    add_executable(benchmark-detector tools/benchmark-detector.cpp src/detector.cpp)
    target_include_directories(benchmark-detector PRIVATE src)
    target_link_libraries(benchmark-detector PRIVATE Censor::DirectML)
    censor_compile(benchmark-detector)
    add_custom_command(TARGET benchmark-detector POST_BUILD
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${censor_runtime_files} "$<TARGET_FILE_DIR:benchmark-detector>"
      VERBATIM)
  endif()
endif()

install(TARGETS ${module} RUNTIME DESTINATION "${module}" LIBRARY DESTINATION "${module}")
install(DIRECTORY data/ DESTINATION "${module}/data" PATTERN "nv12-buffer.effect" EXCLUDE)
if(BG_NV12_EXPERIMENT)
  install(FILES data/nv12-buffer.effect DESTINATION "${module}/data")
endif()
install(FILES LICENSE DESTINATION "${module}/licenses")
