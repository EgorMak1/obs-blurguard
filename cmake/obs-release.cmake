set(censor_obs_source "${CMAKE_CURRENT_SOURCE_DIR}/.deps/obs-source/obs-studio-33.0.3-sources" CACHE PATH "OBS 33.0.3 sources")
set(censor_obs_runtime "${CMAKE_CURRENT_SOURCE_DIR}/.deps/obs-portable" CACHE PATH "OBS 33.0.3 portable runtime")
set(obs_dll "${censor_obs_runtime}/bin/64bit/obs.dll")
if(NOT EXISTS "${obs_dll}" OR NOT EXISTS "${censor_obs_source}/libobs/obs-module.h")
  message(FATAL_ERROR "OBS headers/runtime are missing. Run tools/fetch-dependencies.ps1.")
endif()
set(OBS_RELEASE_CANDIDATE 0)
set(OBS_BETA 0)
configure_file("${censor_obs_source}/libobs/obsconfig.h.in" "${CMAKE_CURRENT_BINARY_DIR}/obsconfig.h" @ONLY)

# The portable OBS package contains obs.dll without an MSVC import library.
get_filename_component(msvc_bin "${CMAKE_LINKER}" DIRECTORY)
find_program(censor_dumpbin dumpbin HINTS "${msvc_bin}" REQUIRED)
execute_process(COMMAND "${censor_dumpbin}" /NOLOGO /EXPORTS "${obs_dll}"
  COMMAND_ERROR_IS_FATAL ANY OUTPUT_VARIABLE obs_exports)
string(REGEX MATCHALL "\n[ \t]+[0-9]+[ \t]+[0-9a-fA-F]+[ \t]+[0-9a-fA-F]+[ \t]+[^ \t\r\n]+" obs_exports "${obs_exports}")
set(obs_def "LIBRARY obs.dll\nEXPORTS\n")
foreach(line IN LISTS obs_exports)
  string(REGEX REPLACE "^.*[ \t]([^ \t]+)$" "\\1" symbol "${line}")
  string(APPEND obs_def "  ${symbol}\n")
endforeach()
if(NOT obs_def MATCHES "\n  obs_register_source_s\n")
  message(FATAL_ERROR "Unable to read obs.dll exports.")
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/obs.def" "${obs_def}")
set(obs_implib "${CMAKE_CURRENT_BINARY_DIR}/obs-release.lib")
execute_process(COMMAND "${CMAKE_AR}" /NOLOGO /MACHINE:X64
  "/DEF:${CMAKE_CURRENT_BINARY_DIR}/obs.def" "/OUT:${obs_implib}"
  COMMAND_ERROR_IS_FATAL ANY)

add_library(OBS::libobs SHARED IMPORTED)
set_target_properties(OBS::libobs PROPERTIES
  IMPORTED_LOCATION "${obs_dll}"
  IMPORTED_IMPLIB "${obs_implib}"
  INTERFACE_INCLUDE_DIRECTORIES "${censor_obs_source}/libobs;${CMAKE_CURRENT_BINARY_DIR}")
