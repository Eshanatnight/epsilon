cmake_minimum_required(VERSION 3.24)
project(epsilon VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(FetchContent)

FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  doctest
  GIT_REPOSITORY https://github.com/doctest/doctest.git
  GIT_TAG v2.4.11
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
  GIT_TAG v5.0.0
  GIT_SHALLOW TRUE
)

FetchContent_Declare(
  cpp_mcp
  GIT_REPOSITORY https://github.com/hkr04/cpp-mcp.git
  GIT_TAG 4ab98975bd79c3ec86bd4f0b466b990b575a63f0
  GIT_SHALLOW TRUE
)

set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_MakeAvailable(nlohmann_json doctest ftxui cpp_mcp)

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

add_library(epsilon_core STATIC
  src/cli/cli.cpp
  src/core/truncate.cpp
  src/core/tools.cpp
  src/core/http.cpp
  src/core/image.cpp
  src/core/auth.cpp
  src/core/models.cpp
  src/core/providers.cpp
  src/core/session.cpp
  src/core/compaction.cpp
  src/core/mcp.cpp
  src/core/acp.cpp
  src/core/clipboard.cpp
  src/core/extensibility.cpp
  src/core/plugins.cpp
  src/core/settings.cpp
  src/core/trust.cpp
  src/core/agent.cpp
  src/modes/modes.cpp
  src/tui/render.cpp
  src/tui/tui.cpp
)

target_include_directories(epsilon_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${cpp_mcp_SOURCE_DIR}/include
  ${cpp_mcp_SOURCE_DIR}/common
)
target_link_libraries(epsilon_core
  PUBLIC
    nlohmann_json::nlohmann_json
    ftxui::screen
    ftxui::dom
    ftxui::component
    CURL::libcurl
    Threads::Threads
    mcp
)

if(APPLE)
  target_compile_definitions(epsilon_core PUBLIC EPSILON_MACOS=1)
elseif(UNIX)
  target_compile_definitions(epsilon_core PUBLIC EPSILON_LINUX=1)
endif()

target_compile_options(epsilon_core PRIVATE
  -Wall
  -Wextra
  -Wpedantic
  -Wno-unused-parameter
)

add_executable(epsilon src/main.cpp)
target_link_libraries(epsilon PRIVATE epsilon_core)
target_compile_options(epsilon PRIVATE -Wall -Wextra -Wpedantic -Wno-unused-parameter)

enable_testing()
add_executable(epsilon_tests tests/test_main.cpp)
target_link_libraries(epsilon_tests PRIVATE epsilon_core doctest::doctest)
target_compile_options(epsilon_tests PRIVATE -Wall -Wextra -Wpedantic -Wno-unused-parameter)

include(CTest)
add_test(NAME epsilon_unit_tests COMMAND epsilon_tests)
