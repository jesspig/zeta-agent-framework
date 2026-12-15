# Public-header product-word audit (NFR-01): installed headers must not
# carry downstream product concepts. Scans every header under include/
# for a fixed token list; any hit fails the audit.
#
# Invoked as: cmake -DSOURCE_DIR=<repo> -P scripts/audit-public-headers.cmake

if(NOT DEFINED SOURCE_DIR)
  message(FATAL_ERROR "SOURCE_DIR is required")
endif()
get_filename_component(SOURCE_DIR "${SOURCE_DIR}" ABSOLUTE)

set(forbidden_tokens
  profile
  local-safe
  local-full
  frontend
  front-end
  tui
  gui
)

file(GLOB_RECURSE headers
  ${SOURCE_DIR}/include/*.hpp
  ${SOURCE_DIR}/include/*.h
)
if(NOT headers)
  message(FATAL_ERROR "no public headers found under ${SOURCE_DIR}/include")
endif()

set(violations "")
foreach(header IN LISTS headers)
  file(READ ${header} content)
  string(TOLOWER ${content} content)
  foreach(token IN LISTS forbidden_tokens)
    string(FIND "${content}" "${token}" at)
    if(NOT at EQUAL -1)
      list(APPEND violations "${header}: forbidden token '${token}'")
    endif()
  endforeach()
endforeach()

if(violations)
  foreach(violation IN LISTS violations)
    message(SEND_ERROR ${violation})
  endforeach()
  message(FATAL_ERROR "public-header product-word audit failed")
endif()

list(LENGTH headers header_count)
message(STATUS "public-header audit passed over ${header_count} header(s)")