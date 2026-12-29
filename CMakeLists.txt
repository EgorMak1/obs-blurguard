cmake_minimum_required(VERSION 3.28)

project(BlurGuard VERSION 0.4.5 LANGUAGES CXX)

option(CENSOR_CORE_ONLY "Build the timeline checks without OBS" OFF)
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
  target_sources(${module} PRIVATE src/detector.cpp)
  target_link_libraries(${module} PRIVATE Censor::DirectML bcrypt)
  install(FILES ${censor_runtime_files} DESTINATION "${module}")
  install(FILES "${censor_ort_dir}/LICENSE" DESTINATION "${module}/licenses" RENAME ONNX-Runtime-LICENSE.txt)
  install(FILES "${censor_ort_dir}/ThirdPartyNotices.txt" DESTINATION "${module}/licenses" RENAME ONNX-Runtime-Notices.txt)
  install(FILES "${censor_dml_dir}/LICENSE.txt" DESTINATION "${module}/licenses" RENAME DirectML-LICENSE.txt)
  install(FILES "${censor_dml_dir}/ThirdPartyNotices.txt" DESTINATION "${module}/licenses" RENAME DirectML-Notices.txt)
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
install(DIRECTORY data/ DESTINATION "${module}/data")
install(FILES LICENSE DESTINATION "${module}/licenses")
