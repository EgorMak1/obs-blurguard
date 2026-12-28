set(censor_ort_dir "${CMAKE_CURRENT_SOURCE_DIR}/.deps/detector/ort" CACHE PATH "ONNX Runtime DirectML 1.24.4 NuGet")
set(censor_dml_dir "${CMAKE_CURRENT_SOURCE_DIR}/.deps/detector/dml" CACHE PATH "DirectML 1.15.4 NuGet")
set(ort_native "${censor_ort_dir}/runtimes/win-x64/native")
set(censor_runtime_files "${ort_native}/onnxruntime.dll"
  "${ort_native}/onnxruntime_providers_shared.dll" "${censor_dml_dir}/bin/x64-win/DirectML.dll")
foreach(path IN LISTS censor_runtime_files)
  if(NOT EXISTS "${path}")
    message(FATAL_ERROR "Missing dependency ${path}. Run tools/fetch-dependencies.ps1.")
  endif()
endforeach()
add_library(Censor::DirectML SHARED IMPORTED)
set_target_properties(Censor::DirectML PROPERTIES
  IMPORTED_LOCATION "${ort_native}/onnxruntime.dll"
  IMPORTED_IMPLIB "${ort_native}/onnxruntime.lib"
  INTERFACE_INCLUDE_DIRECTORIES "${censor_ort_dir}/build/native/include;${censor_dml_dir}/include")
