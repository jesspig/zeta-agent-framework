string(RANDOM LENGTH 6 nonce)
set(stage "${build}/c${nonce}")
set(prefix "${stage}/install")
set(options -G "${generator}")
if(platform)
  list(APPEND options -A "${platform}")
endif()
if(toolset)
  list(APPEND options -T "${toolset}")
endif()
if(NOT generator MATCHES "Visual Studio")
  list(APPEND options "-DCMAKE_CXX_COMPILER=${compiler}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${build}" --config "${config}" --prefix "${prefix}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}" -B "${stage}/b"
  ${options} "-DCMAKE_BUILD_TYPE=${config}" "-DCMAKE_PREFIX_PATH=${prefix}"
  "-Dprefix=${prefix}" "-Dsanitizers=${sanitizers}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${stage}/b" --config "${config}"
  COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${stage}/b" -C "${config}"
  --output-on-failure --no-tests=error COMMAND_ERROR_IS_FATAL ANY)
