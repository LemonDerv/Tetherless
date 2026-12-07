cmake_minimum_required(VERSION 3.24)
project(open_coop VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(OPEN_COOP_BUILD_DLL "Build the Windows ersc.dll mod target" ON)
option(OPEN_COOP_BUILD_TESTS "Build GoogleTest unit test suite" ON)

include(FetchContent)

# Pin nlohmann/json for locale JSON parsing
FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

# Core library: platform-independent, fully unit-testable
add_library(open_coop_core STATIC
  src/core/config.cpp
  src/core/locale.cpp
  src/core/logging.cpp
  src/net/protocol.cpp
  src/net/peer_manager.cpp
  src/features/event_flag_sync.cpp
  src/game/scanner.cpp
)

target_include_directories(open_coop_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(open_coop_core PUBLIC
  nlohmann_json::nlohmann_json
)

if(MSVC)
  target_compile_options(open_coop_core PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
else()
  target_compile_options(open_coop_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# Windows Mod DLL target (drop-in replacement for SeamlessCoop/ersc.dll)
if(OPEN_COOP_BUILD_DLL AND WIN32)
  FetchContent_Declare(
    zydis
    GIT_REPOSITORY https://github.com/zyantific/zydis.git
    GIT_TAG v4.1.0
  )
  set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
  set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)

  FetchContent_Declare(
    safetyhook
    GIT_REPOSITORY https://github.com/cursey/safetyhook.git
    GIT_TAG v0.6.4
  )
  set(SAFETYHOOK_FETCH_ZYDIS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(zydis safetyhook)

  add_library(ersc SHARED
    src/core/dll_main.cpp
    src/game/hooks.cpp
    src/game/session_bridge.cpp
  )

  target_link_libraries(ersc PRIVATE
    open_coop_core
    safetyhook::safetyhook
  )

  target_compile_definitions(ersc PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
  )

  if(MSVC)
    target_compile_options(ersc PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
  else()
    target_compile_options(ersc PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  set_target_properties(ersc PROPERTIES
    OUTPUT_NAME "ersc"
    PREFIX ""
  )
endif()

# Unit tests (GoogleTest + CTest)
if(OPEN_COOP_BUILD_TESTS)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
  )
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  include(GoogleTest)

  add_executable(open_coop_tests
    tests/unit/config_test.cpp
    tests/unit/locale_test.cpp
    tests/unit/protocol_test.cpp
    tests/unit/peer_manager_test.cpp
    tests/unit/event_flag_sync_test.cpp
    tests/unit/scanner_test.cpp
    tests/unit/timer_test.cpp
  )

  target_link_libraries(open_coop_tests PRIVATE
    open_coop_core
    GTest::gtest
    GTest::gmock
    GTest::gtest_main
  )

  get_filename_component(OPEN_COOP_WORKSPACE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_config.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/test_config.hpp
    @ONLY
  )

  target_include_directories(open_coop_tests PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}/generated
  )

  if(MSVC)
    target_compile_options(open_coop_tests PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
  else()
    target_compile_options(open_coop_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  gtest_discover_tests(open_coop_tests)
endif()
