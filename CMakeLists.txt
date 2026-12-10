cmake_minimum_required(VERSION 3.24)
project(tetherless VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32 AND NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Tetherless requires a 64-bit (x64) Windows toolchain for eldenring.exe.")
endif()

option(TETHERLESS_BUILD_DLL "Build the Windows tetherless.dll mod target" ON)
option(TETHERLESS_BUILD_LAUNCHER "Build the Windows tetherless_launcher.exe target" ON)
option(TETHERLESS_BUILD_TESTS "Build GoogleTest unit test suite" ON)

include(FetchContent)

# Pin nlohmann/json for locale JSON parsing
FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
)
FetchContent_MakeAvailable(nlohmann_json)

# Core library: platform-independent, fully unit-testable
add_library(tetherless_core STATIC
  src/core/config.cpp
  src/core/locale.cpp
  src/core/logging.cpp
  src/net/protocol.cpp
  src/net/peer_manager.cpp
  src/net/steam_transport.cpp
  src/net/vanilla_relay.cpp
  src/features/event_flag_sync.cpp
  src/features/event_flag_memory.cpp
  src/features/save_isolation.cpp
  src/features/session_coordinator.cpp
  src/features/world_session_guard.cpp
  src/game/scanner.cpp
  src/game/rtti_resolver.cpp
  src/game/singleton_resolver.cpp
  src/game/game_functions.cpp
  src/game/main_thread_queue.cpp
)

target_include_directories(tetherless_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(tetherless_core PUBLIC
  nlohmann_json::nlohmann_json
)

if(MSVC)
  target_compile_options(tetherless_core PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
else()
  target_compile_options(tetherless_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# Windows Mod DLL target (drop-in replacement for SeamlessCoop/ersc.dll)
if(TETHERLESS_BUILD_DLL AND WIN32)
  FetchContent_Declare(
    safetyhook
    GIT_REPOSITORY https://github.com/cursey/safetyhook.git
    GIT_TAG v0.6.4
  )
  set(SAFETYHOOK_FETCH_ZYDIS ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(safetyhook)

  add_library(tetherless SHARED
    src/core/dll_main.cpp
    src/game/hooks.cpp
    src/game/session_bridge.cpp
    src/net/steam_api_bridge.cpp
  )

  target_link_libraries(tetherless PRIVATE
    tetherless_core
    safetyhook::safetyhook
  )

  target_compile_definitions(tetherless PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
  )

  if(MSVC)
    target_compile_options(tetherless PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
  else()
    target_compile_options(tetherless PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  set_target_properties(tetherless PROPERTIES
    OUTPUT_NAME "tetherless"
    PREFIX ""
  )
endif()

# Clean-room Windows Launcher (sets SteamAppId=1245620 and injects tetherless.dll)
if(TETHERLESS_BUILD_LAUNCHER AND WIN32)
  add_executable(tetherless_launcher WIN32
    launcher/main.cpp
  )

  target_compile_definitions(tetherless_launcher PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
  )

  if(MSVC)
    target_compile_options(tetherless_launcher PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
  else()
    target_compile_options(tetherless_launcher PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  if(TARGET tetherless)
    add_dependencies(tetherless_launcher tetherless)
  endif()
endif()

# Unit tests (GoogleTest + CTest — built automatically when local tests/ directory is present)
if(TETHERLESS_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_config.hpp.in")
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
  )
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  enable_testing()
  include(GoogleTest)

  add_executable(tetherless_tests
    tests/unit/config_test.cpp
    tests/unit/locale_test.cpp
    tests/unit/protocol_test.cpp
    tests/unit/peer_manager_test.cpp
    tests/unit/event_flag_sync_test.cpp
    tests/unit/scanner_test.cpp
    tests/unit/timer_test.cpp
    tests/unit/rtti_resolver_test.cpp
    tests/unit/save_isolation_test.cpp
    tests/unit/steam_transport_test.cpp
    tests/unit/singleton_resolver_test.cpp
    tests/unit/session_coordinator_test.cpp
    tests/unit/steam_exports_test.cpp
    tests/unit/milestone4_test.cpp
  )

  target_link_libraries(tetherless_tests PRIVATE
    tetherless_core
    GTest::gtest
    GTest::gmock
    GTest::gtest_main
  )

  get_filename_component(TETHERLESS_WORKSPACE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_config.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/test_config.hpp
    @ONLY
  )

  target_include_directories(tetherless_tests PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}/generated
  )

  if(MSVC)
    target_compile_options(tetherless_tests PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /EHsc)
  else()
    target_compile_options(tetherless_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()

  gtest_discover_tests(tetherless_tests)
endif()
