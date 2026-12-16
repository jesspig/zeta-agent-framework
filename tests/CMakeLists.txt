set(ZETA_AGENT_FRAMEWORK_TESTS
  test_echo_loop
  test_session_bridge
  test_inbox_cancel
  test_session_restore
  test_session_surface
  test_compression
  test_tool_pipeline
  test_tool_stages
  test_contributions
  test_plugins
  test_plugin_process
  test_events_decisions
  test_runtime_loop
  test_runtime_decision
  test_runtime_events
  test_runtime_inbox
)

# Under the sanitizer preset the test executables need the compiler
# runtime directory on PATH (clang_rt.asan_dynamic on Windows).
if(ZETA_AGENT_FRAMEWORK_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-resource-dir
    OUTPUT_VARIABLE _zagent_resdir OUTPUT_STRIP_TRAILING_WHITESPACE)
endif()

foreach(test_name IN LISTS ZETA_AGENT_FRAMEWORK_TESTS)
  add_executable(${test_name} ${test_name}.cpp)
  target_link_libraries(${test_name} PRIVATE zeta_agent_framework)
  target_include_directories(${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME ${test_name} COMMAND ${test_name})
  set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
  if(ZETA_AGENT_FRAMEWORK_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"
     AND EXISTS "${_zagent_resdir}/lib/windows")
    set_tests_properties(${test_name} PROPERTIES
      ENVIRONMENT_MODIFICATION "PATH=path_list_append:${_zagent_resdir}/lib/windows")
  endif()
endforeach()

add_test(NAME installed_consumer COMMAND ${CMAKE_COMMAND}
  "-Dbuild=${CMAKE_BINARY_DIR}" "-Dconfig=$<CONFIG>"
  "-Dgenerator=${CMAKE_GENERATOR}" "-Dplatform=${CMAKE_GENERATOR_PLATFORM}"
  "-Dtoolset=${CMAKE_GENERATOR_TOOLSET}" "-Dcompiler=${CMAKE_CXX_COMPILER}"
  "-Dsanitizers=${ZETA_AGENT_FRAMEWORK_SANITIZERS}"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/consumer/verify.cmake")
set_tests_properties(installed_consumer PROPERTIES TIMEOUT 180)
if(EXISTS "${_zagent_resdir}/lib/windows")
  set_tests_properties(installed_consumer PROPERTIES
    ENVIRONMENT_MODIFICATION "PATH=path_list_append:${_zagent_resdir}/lib/windows")
endif()