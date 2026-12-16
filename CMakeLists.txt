cmake_minimum_required(VERSION 3.24)
project(zeta-agent-framework VERSION 0.1.0 LANGUAGES C CXX)

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(ZETA_AGENT_FRAMEWORK_BUILD_TESTS "Build zeta-agent-framework tests" ON)
option(ZETA_AGENT_FRAMEWORK_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(ZETA_AGENT_FRAMEWORK_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

# Upstream framework: pinned Git submodule, consumed from source.
# Its own test suite is not built here; this repository's tests are the gate.
set(ZETA_FRAMEWORK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(libs/zeta-framework)

if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()

add_library(zeta_agent_framework
  src/agent.cpp
  src/session.cpp
  src/session_surface.cpp
  src/workspace.cpp
  src/compaction.cpp
  src/tool_batch.cpp
  src/tool_leases.cpp
  src/tool_pipeline.cpp
  src/loop.cpp
  src/decision.cpp
  src/events.cpp
  src/inbox.cpp
  src/isolated_plugin.cpp
  src/plugin_process.cpp
  src/plugins.cpp
  src/hooks.cpp
)
add_library(zeta_agent_framework::zeta_agent_framework ALIAS zeta_agent_framework)
target_include_directories(zeta_agent_framework PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_features(zeta_agent_framework PUBLIC cxx_std_20)
# Public framework headers contain UTF-8 literals, including in installed builds.
target_compile_options(zeta_agent_framework INTERFACE
  $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/utf-8>)
set_target_properties(zeta_agent_framework PROPERTIES
  CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON OUTPUT_NAME zeta_agent_framework)
target_link_libraries(zeta_agent_framework PUBLIC zeta_framework::zeta_framework)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(zeta_agent_framework PRIVATE -Wall -Wextra -Wpedantic)
elseif(MSVC)
  target_compile_options(zeta_agent_framework PRIVATE /W4)
endif()

install(TARGETS zeta_agent_framework
  EXPORT zeta-agent-framework-targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT zeta-agent-framework-targets FILE zeta-agent-framework-targets.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-agent-framework)
configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/zeta-agent-framework-config.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/zeta-agent-framework-config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-agent-framework)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/zeta-agent-framework-config.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/zeta-agent-framework)

add_test(NAME public_header_audit COMMAND ${CMAKE_COMMAND}
  -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
  -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/audit-public-headers.cmake)
set_tests_properties(public_header_audit PROPERTIES TIMEOUT 120)

if(ZETA_AGENT_FRAMEWORK_BUILD_TESTS AND BUILD_TESTING)
  add_subdirectory(tests)
endif()