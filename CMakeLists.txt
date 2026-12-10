cmake_minimum_required(VERSION 3.15)

# Set CMake policies
cmake_policy(SET CMP0048 NEW)
cmake_policy(SET CMP0077 NEW)

# Get version from environment or git tag
if(DEFINED ENV{NVECD_VERSION})
  set(PROJECT_VERSION_FROM_ENV "$ENV{NVECD_VERSION}")
  message(STATUS "Version from environment: ${PROJECT_VERSION_FROM_ENV}")
  project(nvecd VERSION ${PROJECT_VERSION_FROM_ENV} LANGUAGES CXX C)
else()
  execute_process(
    COMMAND git describe --tags --abbrev=0
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE GIT_TAG
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )

  if(GIT_TAG)
    string(REGEX REPLACE "^v" "" PROJECT_VERSION_FROM_GIT "${GIT_TAG}")
    message(STATUS "Version from git tag: ${PROJECT_VERSION_FROM_GIT}")
  else()
    set(PROJECT_VERSION_FROM_GIT "0.9.0")
    message(STATUS "No git tag found, using default version: ${PROJECT_VERSION_FROM_GIT}")
  endif()

  project(nvecd VERSION ${PROJECT_VERSION_FROM_GIT} LANGUAGES CXX C)
endif()

# The client header carries its own version number; a tag newer than the header
# means the header was not bumped for the release.
file(STRINGS "${CMAKE_SOURCE_DIR}/src/client/export.h" NVECDCLIENT_VERSION_LINE
  REGEX "^#define NVECDCLIENT_VERSION_NUMBER 0x[0-9A-Fa-f]+")
if(NOT NVECDCLIENT_VERSION_LINE MATCHES "NVECDCLIENT_VERSION_NUMBER (0x[0-9A-Fa-f]+)")
  message(FATAL_ERROR "NVECDCLIENT_VERSION_NUMBER not found in src/client/export.h")
endif()
set(NVECDCLIENT_HEADER_HEX "${CMAKE_MATCH_1}")
math(EXPR NVECDCLIENT_HEADER_VERSION "${NVECDCLIENT_HEADER_HEX}")
set(NVECDCLIENT_PATCH "${PROJECT_VERSION_PATCH}")
if(NVECDCLIENT_PATCH STREQUAL "")
  set(NVECDCLIENT_PATCH 0)
endif()
math(EXPR NVECDCLIENT_PROJECT_VERSION
  "(${PROJECT_VERSION_MAJOR} << 16) | (${PROJECT_VERSION_MINOR} << 8) | ${NVECDCLIENT_PATCH}")
if(NVECDCLIENT_HEADER_VERSION LESS NVECDCLIENT_PROJECT_VERSION)
  message(FATAL_ERROR
    "src/client/export.h has NVECDCLIENT_VERSION_NUMBER ${NVECDCLIENT_HEADER_HEX}, older than project version ${PROJECT_VERSION}")
elseif(NVECDCLIENT_HEADER_VERSION GREATER NVECDCLIENT_PROJECT_VERSION)
  message(STATUS "Client header version is ahead of project version ${PROJECT_VERSION}")
endif()

# A configure given no build type builds Release, so `make` and a bare `cmake -B build` produce an optimised
# binary; a tree that should keep assertions (Debug, sanitizer, coverage) names its type.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# C++ Standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# macOS specific settings
if(APPLE)
  execute_process(
    COMMAND xcrun --show-sdk-path
    OUTPUT_VARIABLE MACOS_SDK_PATH
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )

  # -isysroot alone keeps the SDK headers on the implicit system path, behind
  # every dependency's -isystem; naming the SDK's include directories explicitly
  # reorders them whenever they are not the compiler's own defaults.
  if(MACOS_SDK_PATH)
    message(STATUS "Using macOS SDK path: ${MACOS_SDK_PATH}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -isysroot ${MACOS_SDK_PATH}")
  endif()

  # Homebrew installs outside the prefixes CMake searches by default, so name it
  # as a search prefix. Deliberately not include_directories(): a prefix on every
  # target's system include path also shadows the dependencies pinned in
  # third_party/, so a Homebrew copy of one of them silently replaces the pinned
  # version and the build mixes headers from two releases. Naming it here reaches
  # find_package() and find_library() and nothing else.
  foreach(brew_prefix "/opt/homebrew" "/usr/local")
    if(EXISTS "${brew_prefix}/include")
      list(APPEND CMAKE_PREFIX_PATH "${brew_prefix}")
    endif()
  endforeach()

  add_compile_options(-Wno-unused-command-line-argument -Qunused-arguments)
endif()

# Compiler flags
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wpedantic")
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # Architecture flags: use a baseline for the actual target architecture in
  # portable/CI builds, and tune for the host only in local builds.
  if(NVECD_PORTABLE_BUILD)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
      set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=x86-64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
      set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=armv8-a")
    endif()
  else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native")
  endif()
  set(CMAKE_CXX_FLAGS_DEBUG "-g -O0 -fno-omit-frame-pointer")
  set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
endif()

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(NvecdSimd)

# Export compile commands for clang-tidy
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Output directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# Options
option(BUILD_TESTS "Build tests" ON)
option(ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(ENABLE_COVERAGE "Enable code coverage" OFF)

# AddressSanitizer
if(ENABLE_ASAN)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address -fno-omit-frame-pointer")
  set(CMAKE_LINKER_FLAGS "${CMAKE_LINKER_FLAGS} -fsanitize=address")
endif()

# ThreadSanitizer
if(ENABLE_TSAN)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=thread")
  set(CMAKE_LINKER_FLAGS "${CMAKE_LINKER_FLAGS} -fsanitize=thread")
endif()

# Code Coverage
if(ENABLE_COVERAGE)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(STATUS "Enabling code coverage")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} --coverage -O0 -g")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} --coverage -O0 -g")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} --coverage")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} --coverage")
  else()
    message(WARNING "Code coverage is only supported with GCC or Clang")
  endif()
endif()

# Find packages
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

# YAML-CPP detection - will be handled by FetchContent in third_party/CMakeLists.txt
# No need to find it on the system since we're using FetchContent

# Third-party dependencies
add_subdirectory(third_party)

# Suppress warnings from third-party libraries
if(TARGET spdlog)
  target_compile_options(spdlog PRIVATE -w)
endif()

# Source
add_subdirectory(src)

include(CMakePackageConfigHelpers)
configure_package_config_file(
  ${CMAKE_SOURCE_DIR}/cmake/nvecdConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/nvecdConfig.cmake
  INSTALL_DESTINATION lib/cmake/nvecd
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/nvecdConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMinorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/nvecdConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/nvecdConfigVersion.cmake
  DESTINATION lib/cmake/nvecd
)

configure_file(
  ${CMAKE_SOURCE_DIR}/cmake/nvecdclient.pc.in
  ${CMAKE_CURRENT_BINARY_DIR}/nvecdclient.pc
  @ONLY
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/nvecdclient.pc DESTINATION lib/pkgconfig)

# Tests
if(BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# Code Coverage Report
if(ENABLE_COVERAGE)
  find_program(LCOV_PATH lcov)
  find_program(GENHTML_PATH genhtml)

  if(LCOV_PATH AND GENHTML_PATH)
    include(ProcessorCount)
    ProcessorCount(N)
    if(NOT N EQUAL 0)
      set(CTEST_PARALLEL_ARGS --parallel ${N})
    endif()

    add_custom_target(coverage
      COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/coverage
      COMMAND ${LCOV_PATH} --directory . --zerocounters
      COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure ${CTEST_PARALLEL_ARGS}
      COMMAND ${LCOV_PATH} --directory . --capture --output-file ${CMAKE_BINARY_DIR}/coverage/coverage.info
      COMMAND ${LCOV_PATH} --extract ${CMAKE_BINARY_DIR}/coverage/coverage.info
        '${CMAKE_SOURCE_DIR}/src/*'
        --output-file ${CMAKE_BINARY_DIR}/coverage/coverage_filtered.info
      COMMAND ${GENHTML_PATH} ${CMAKE_BINARY_DIR}/coverage/coverage_filtered.info
        --output-directory ${CMAKE_BINARY_DIR}/coverage/html
      COMMAND ${CMAKE_COMMAND} -E echo "Coverage report: ${CMAKE_BINARY_DIR}/coverage/html/index.html"
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      COMMENT "Generating code coverage report"
    )

    add_custom_target(coverage-clean
      COMMAND ${LCOV_PATH} --directory . --zerocounters
      COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/coverage
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      COMMENT "Cleaning coverage data"
    )
  else()
    message(WARNING "lcov/genhtml not found. Coverage target unavailable.")
  endif()
endif()

# The example is installed as a sample so an install or uninstall never
# overwrites or removes an operator-edited etc/nvecd/config.yaml.
install(FILES examples/config.yaml
  DESTINATION etc/nvecd
  RENAME config.yaml.example
)
install(FILES src/config/config-schema.json DESTINATION etc/nvecd)
install(FILES README.md DESTINATION share/doc/nvecd)
install(DIRECTORY docs DESTINATION share/doc/nvecd)

configure_file(cmake/uninstall.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/uninstall.cmake @ONLY)
add_custom_target(nvecd-uninstall
  COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_BINARY_DIR}/uninstall.cmake
  COMMENT "Removing files listed in install_manifest.txt"
)
