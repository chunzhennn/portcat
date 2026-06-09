cmake_minimum_required(VERSION 3.25)

project(portcat VERSION 0.1.0 LANGUAGES CXX)

option(PORTCAT_ENABLE_URING    "Enable the Linux io_uring backend when liburing is available" ON)
option(PORTCAT_BUILD_TESTS     "Build portcat tests"      ON)
option(PORTCAT_BUILD_BENCHMARKS "Build portcat benchmarks" ON)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ── Compiler feature detection ────────────────────────────────────────────────

include(CheckCXXCompilerFlag)

# Collect available warning flags into a list.
set(_portcat_warn_flags "")
foreach(_flag -Wall -Wextra -Wpedantic)
  string(MAKE_C_IDENTIFIER "PORTCAT_HAS${_flag}" _var)
  check_cxx_compiler_flag("${_flag}" ${_var})
  if(${_var})
    list(APPEND _portcat_warn_flags "${_flag}")
  endif()
endforeach()

# Static reflection is required by include/portcat/utils.hpp (C++26 P2996).
# Propagate PUBLIC so portcat, portcat_tests, and portcat_bench all inherit it.
check_cxx_compiler_flag("-freflection" PORTCAT_HAS_REFLECTION)

# ── Core library ──────────────────────────────────────────────────────────────

add_library(portcat_core STATIC
  src/config.cpp
  src/endpoint.cpp
  src/epoll_forwarder.cpp
  src/forwarder.cpp
  src/logger.cpp
  src/socket_utils.cpp
)

target_include_directories(portcat_core
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_options(portcat_core PRIVATE ${_portcat_warn_flags})

if(PORTCAT_HAS_REFLECTION)
  target_compile_options(portcat_core PUBLIC -freflection)
endif()

# ── io_uring backend ──────────────────────────────────────────────────────────

set(_portcat_uring_enabled FALSE)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(portcat_core PUBLIC PORTCAT_PLATFORM_LINUX=1)

  if(PORTCAT_ENABLE_URING)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(LIBURING QUIET liburing)
    endif()
    if(LIBURING_FOUND)
      set(_portcat_uring_enabled TRUE)
    endif()
  endif()
endif()

if(_portcat_uring_enabled)
  target_sources(portcat_core PRIVATE src/uring_forwarder.cpp)
  target_include_directories(portcat_core PRIVATE ${LIBURING_INCLUDE_DIRS})
  target_link_libraries(portcat_core PUBLIC ${LIBURING_LIBRARIES})
  target_compile_options(portcat_core PRIVATE ${LIBURING_CFLAGS_OTHER})
  target_compile_definitions(portcat_core PUBLIC PORTCAT_HAS_URING=1)
  message(STATUS "portcat: liburing enabled (${LIBURING_VERSION})")
else()
  target_sources(portcat_core PRIVATE src/uring_forwarder_stub.cpp)
  target_compile_definitions(portcat_core PUBLIC PORTCAT_HAS_URING=0)
  if(PORTCAT_ENABLE_URING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(STATUS "portcat: liburing not found; io_uring backend disabled")
  endif()
endif()

# ── Main executable ───────────────────────────────────────────────────────────

add_executable(portcat src/main.cpp)
target_link_libraries(portcat PRIVATE portcat_core)

# ── Tests ─────────────────────────────────────────────────────────────────────

if(PORTCAT_BUILD_TESTS)
  enable_testing()
  add_executable(portcat_tests tests/portcat_tests.cpp)
  target_include_directories(portcat_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_link_libraries(portcat_tests PRIVATE portcat_core)
  add_test(NAME portcat_tests COMMAND portcat_tests)
endif()

# ── Benchmarks ────────────────────────────────────────────────────────────────

if(PORTCAT_BUILD_BENCHMARKS)
  add_executable(portcat_bench bench/portcat_bench.cpp)
  target_include_directories(portcat_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_link_libraries(portcat_bench PRIVATE portcat_core)
endif()
